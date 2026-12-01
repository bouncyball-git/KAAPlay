// HdrRenderer: see native_hdr_windows.hpp.

#include "native_hdr_windows.hpp"

#include "hdr.hpp"

#include <d3dcompiler.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace kaa {
namespace {

const char* kShaders = R"(
cbuffer Params : register(b0) {
    float4 uvScale;   // xy: the picture's part of the copy (the decoder pads its textures)
    float4 rowR;      // R'G'B' = rows . (Y', Cb, Cr)
    float4 rowG;
    float4 rowB;
    float4 range;     // Y' = Ysampled * x + y; C = Csampled * z + w
    float4 params;    // x: transfer (1 PQ, 2 HLG); y: output (0 SDR, 1 HDR10); z: peak (nits); w: SDR white (nits)
};
Texture2D<float> planeY : register(t0);
Texture2D<float2> planeC : register(t1);
SamplerState linearClamp : register(s0);

struct Out { float4 position : SV_Position; float2 uv : TEXCOORD0; };

Out vs(uint id : SV_VertexID) {
    float2 p = float2((id << 1) & 2, id & 2);  // a triangle over the viewport
    Out o;
    o.position = float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1);
    o.uv = p * uvScale.xy;
    return o;
}

static const float M1 = 2610.0 / 16384.0;
static const float M2 = 2523.0 / 4096.0 * 128.0;
static const float C1 = 3424.0 / 4096.0;
static const float C2 = 2413.0 / 4096.0 * 32.0;
static const float C3 = 2392.0 / 4096.0 * 32.0;
static const float3 LUMA2020 = float3(0.2627, 0.6780, 0.0593);

float3 PqToLinear(float3 e) {  // 1 = 10000 nits
    float3 p = pow(saturate(e), 1.0 / M2);
    return pow(max(p - C1, 0.0) / (C2 - C3 * p), 1.0 / M1);
}
float PqToLinear1(float e) { return PqToLinear(e.xxx).x; }
float3 LinearToPq(float3 y) {
    float3 p = pow(saturate(y), M1);
    return pow((C1 + C2 * p) / (1.0 + C3 * p), M2);
}
float LinearToPq1(float y) { return LinearToPq(y.xxx).x; }

// HLG to display light in nits: the inverse OETF, then the OOTF (system gamma 1.2 at 1000 nits).
float3 HlgToNits(float3 e, float peak) {
    const float a = 0.17883277, b = 0.28466892, c = 0.55991073;
    float3 s = e <= 0.5 ? e * e / 3.0 : (exp((e - c) / a) + b) / 12.0;
    float ys = dot(s, LUMA2020);
    return peak * pow(max(ys, 1e-6), 0.2) * s;
}

// BT.2390's EETF on the brightness (in PQ), BT.2020 to 709, BT.1886.
float3 ToSdr(float3 nits, float peak, float white) {
    float l = dot(nits, LUMA2020);
    float srcPq = LinearToPq1(peak / 10000.0);
    float maxLum = LinearToPq1(white / 10000.0) / srcPq;
    if (l > 1e-4 && maxLum < 1.0) {
        float e1 = min(LinearToPq1(l / 10000.0) / srcPq, 1.0);
        float ks = 1.5 * maxLum - 0.5;
        float e2 = e1;
        if (e1 > ks) {
            float t = (e1 - ks) / (1.0 - ks);
            float t2 = t * t, t3 = t2 * t;
            e2 = (2 * t3 - 3 * t2 + 1) * ks + (t3 - 2 * t2 + t) * (1 - ks) + (-2 * t3 + 3 * t2) * maxLum;
        }
        nits *= PqToLinear1(e2 * srcPq) * 10000.0 / l;
    }
    float3 rel = nits / white;
    float3 rgb = float3(dot(float3(1.6605, -0.5876, -0.0728), rel),
                        dot(float3(-0.1246, 1.1329, -0.0083), rel),
                        dot(float3(-0.0182, -0.1006, 1.1187), rel));
    float y = dot(rgb, float3(0.2126, 0.7152, 0.0722));
    float lo = min(rgb.r, min(rgb.g, rgb.b));
    if (lo < 0.0 && y > 0.0) rgb = y + (rgb - y) * (y / (y - lo));
    return pow(saturate(rgb), 1.0 / 2.4);
}

float4 ps(Out i) : SV_Target {
    float3 yuv = float3(planeY.Sample(linearClamp, i.uv) * range.x + range.y,
                        planeC.Sample(linearClamp, i.uv) * range.z + range.w);
    float3 e = saturate(float3(dot(rowR.xyz, yuv), dot(rowG.xyz, yuv), dot(rowB.xyz, yuv)));
    bool hlg = params.x > 1.5;
    bool hdr10 = params.y > 0.5;
    if (hdr10 && !hlg) return float4(e, 1);  // PQ to a PQ screen: as it is
    float3 nits = hlg ? HlgToNits(e, params.z) : PqToLinear(e) * 10000.0;
    if (hdr10) return float4(LinearToPq(nits / 10000.0), 1);
    return float4(ToSdr(nits, params.z, params.w), 1);
}
)";

struct Constants {
    float uvScale[4];
    float rowR[4];
    float rowG[4];
    float rowB[4];
    float range[4];
    float params[4];
};

bool IsHlg(const AVFrame* frame) { return frame->color_trc == AVCOL_TRC_ARIB_STD_B67; }

void Coefficients(const AVFrame* frame, float& kr, float& kb) {
    switch (frame->colorspace) {
        case AVCOL_SPC_BT709:
            kr = 0.2126f, kb = 0.0722f;
            return;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
            kr = 0.299f, kb = 0.114f;
            return;
        default:  // HDR is BT.2020 (and unspecified HDR, too)
            kr = 0.2627f, kb = 0.0593f;
    }
}

uint16_t Chromaticity(AVRational value, double fallback) {
    const double v = value.den ? av_q2d(value) : fallback;
    return static_cast<uint16_t>(std::clamp(std::lround(v / 0.00002), 0L, 50000L));
}

}  // namespace

bool HdrRenderer::IsHdr(const AVFrame* frame) {
    return frame && (frame->color_trc == AVCOL_TRC_SMPTE2084 || frame->color_trc == AVCOL_TRC_ARIB_STD_B67);
}

float HdrRenderer::Peak(const AVFrame* frame) { return HdrPeak(frame); }

DXGI_HDR_METADATA_HDR10 HdrRenderer::Metadata(const AVFrame* frame) {
    DXGI_HDR_METADATA_HDR10 m{};
    const AVMasteringDisplayMetadata* master = nullptr;
    if (const AVFrameSideData* side = av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA)) {
        master = reinterpret_cast<const AVMasteringDisplayMetadata*>(side->data);
    }
    const bool primaries = master && master->has_primaries;
    // BT.2020's primaries and D65 where the picture doesn't say.
    const double fallback[4][2] = {{0.708, 0.292}, {0.170, 0.797}, {0.131, 0.046}, {0.3127, 0.3290}};
    for (int c = 0; c < 3; ++c) {
        const AVRational none{0, 0};
        UINT16* into = c == 0 ? m.RedPrimary : c == 1 ? m.GreenPrimary : m.BluePrimary;
        into[0] = Chromaticity(primaries ? master->display_primaries[c][0] : none, fallback[c][0]);
        into[1] = Chromaticity(primaries ? master->display_primaries[c][1] : none, fallback[c][1]);
    }
    m.WhitePoint[0] = Chromaticity(primaries ? master->white_point[0] : AVRational{0, 0}, fallback[3][0]);
    m.WhitePoint[1] = Chromaticity(primaries ? master->white_point[1] : AVRational{0, 0}, fallback[3][1]);
    const bool luminance = master && master->has_luminance;
    m.MaxMasteringLuminance = luminance && master->max_luminance.den ? static_cast<UINT>(av_q2d(master->max_luminance)) : 1000;
    m.MinMasteringLuminance = luminance && master->min_luminance.den
                                  ? static_cast<UINT>(av_q2d(master->min_luminance) * 10000)
                                  : 1;  // 0.0001 nits
    if (const AVFrameSideData* side = av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) {
        const auto* light = reinterpret_cast<const AVContentLightMetadata*>(side->data);
        m.MaxContentLightLevel = static_cast<UINT16>(std::min(light->MaxCLL, 65535u));
        m.MaxFrameAverageLightLevel = static_cast<UINT16>(std::min(light->MaxFALL, 65535u));
    }
    return m;
}

bool HdrRenderer::init(ID3D11Device* device, std::string& error) {
    device_ = device;
    auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& code) {
        ComPtr<ID3DBlob> messages;
        const HRESULT hr = D3DCompile(kShaders, std::strlen(kShaders), "hdr", nullptr, nullptr, entry, target,
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &messages);
        if (FAILED(hr)) {
            error = std::string("the HDR shader doesn't compile: ") +
                    (messages ? static_cast<const char*>(messages->GetBufferPointer()) : "?");
            return false;
        }
        return true;
    };
    ComPtr<ID3DBlob> vs, ps;
    if (!compile("vs", "vs_5_0", vs) || !compile("ps", "ps_5_0", ps)) return false;
    if (FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertexShader_)) ||
        FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixelShader_))) {
        error = "the HDR shaders can't be made";
        pixelShader_.Reset();
        return false;
    }
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(Constants);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(device->CreateSamplerState(&sampler, &sampler_)) || FAILED(device->CreateBuffer(&buffer, nullptr, &constants_))) {
        error = "no sampler or constant buffer for the HDR shader";
        pixelShader_.Reset();
        return false;
    }
    return true;
}

void HdrRenderer::release() {
    luma_.Reset();
    chroma_.Reset();
    copy_.Reset();
    copyDesc_ = {};
}

// The picture copied into a texture that can be sampled, and views of its two planes.
bool HdrRenderer::prepare(const AVFrame* frame) {
    auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    const auto slice = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_P010 && desc.Format != DXGI_FORMAT_NV12) return false;
    if (!copy_ || desc.Width != copyDesc_.Width || desc.Height != copyDesc_.Height || desc.Format != copyDesc_.Format) {
        release();
        D3D11_TEXTURE2D_DESC copy{};
        copy.Width = desc.Width;
        copy.Height = desc.Height;
        copy.MipLevels = 1;
        copy.ArraySize = 1;
        copy.Format = desc.Format;
        copy.SampleDesc.Count = 1;
        copy.Usage = D3D11_USAGE_DEFAULT;
        copy.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&copy, nullptr, &copy_))) return false;
        const bool ten = desc.Format == DXGI_FORMAT_P010;
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        view.Format = ten ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
        if (FAILED(device_->CreateShaderResourceView(copy_.Get(), &view, &luma_))) return false;
        view.Format = ten ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
        if (FAILED(device_->CreateShaderResourceView(copy_.Get(), &view, &chroma_))) return false;
        copyDesc_ = desc;
    }
    ComPtr<ID3D11DeviceContext> context;
    device_->GetImmediateContext(&context);
    context->CopySubresourceRegion(copy_.Get(), 0, 0, 0, 0, texture, slice, nullptr);
    return true;
}

bool HdrRenderer::draw(ID3D11DeviceContext* context, const AVFrame* frame, ID3D11RenderTargetView* target,
                       const RECT& rect, Output output) {
    if (!ready() || !prepare(frame)) return false;

    Constants c{};
    c.uvScale[0] = static_cast<float>(frame->width) / copyDesc_.Width;
    c.uvScale[1] = static_cast<float>(frame->height) / copyDesc_.Height;
    float kr = 0, kb = 0;
    Coefficients(frame, kr, kb);
    const float kg = 1 - kr - kb;
    const float r[4] = {1, 0, 2 * (1 - kr), 0};
    const float g[4] = {1, -2 * kb * (1 - kb) / kg, -2 * kr * (1 - kr) / kg, 0};
    const float b[4] = {1, 2 * (1 - kb), 0, 0};
    std::copy(r, r + 4, c.rowR);
    std::copy(g, g + 4, c.rowG);
    std::copy(b, b + 4, c.rowB);
    // The sampled value (0..1 of the texel) as the picture's code value: P010 keeps 10 bits in 16.
    const bool ten = copyDesc_.Format == DXGI_FORMAT_P010;
    const float depth = ten ? 10.0f : 8.0f;
    const float code = ten ? 65535.0f / 64.0f : 255.0f;
    const float unit = std::pow(2.0f, depth - 8);
    if (frame->color_range == AVCOL_RANGE_JPEG) {
        const float max = std::pow(2.0f, depth) - 1;
        c.range[0] = code / max;
        c.range[1] = 0;
        c.range[2] = code / max;
        c.range[3] = -std::pow(2.0f, depth - 1) / max;
    } else {
        c.range[0] = code / (219 * unit);
        c.range[1] = -16.0f / 219;
        c.range[2] = code / (224 * unit);
        c.range[3] = -128.0f / 224;
    }
    c.params[0] = IsHlg(frame) ? 2.0f : 1.0f;
    c.params[1] = output == Output::Hdr10 ? 1.0f : 0.0f;
    c.params[2] = Peak(frame);
    c.params[3] = kSdrWhite;
    context->UpdateSubresource(constants_.Get(), 0, nullptr, &c, 0, 0);

    const D3D11_VIEWPORT viewport{static_cast<float>(rect.left), static_cast<float>(rect.top),
                                  static_cast<float>(rect.right - rect.left), static_cast<float>(rect.bottom - rect.top), 0, 1};
    ID3D11ShaderResourceView* views[2] = {luma_.Get(), chroma_.Get()};
    ID3D11SamplerState* samplers[1] = {sampler_.Get()};
    ID3D11Buffer* buffers[1] = {constants_.Get()};
    context->OMSetRenderTargets(1, &target, nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    context->RSSetState(nullptr);
    context->RSSetViewports(1, &viewport);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, buffers);
    context->PSSetShader(pixelShader_.Get(), nullptr, 0);
    context->PSSetShaderResources(0, 2, views);
    context->PSSetSamplers(0, 1, samplers);
    context->PSSetConstantBuffers(0, 1, buffers);
    context->Draw(3, 0);
    ID3D11ShaderResourceView* none[2] = {nullptr, nullptr};
    context->PSSetShaderResources(0, 2, none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
}

}  // namespace kaa
