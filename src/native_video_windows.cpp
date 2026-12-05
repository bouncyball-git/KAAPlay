// NativeVideo on Windows: Direct3D 11, shared with FFmpeg's d3d11va decoder; the D3D11 video
// processor draws each picture into a swap chain for composition, uniapi's underlay (behind the
// WebView2, which shows the page over it).
//
// Threads: the video thread keeps pictures (keep()); the UI thread shows them (show(), the page's
// "present"), resizes and draws. The immediate context is shared with the decoder: everything
// that uses it takes the same lock FFmpeg takes (AVD3D11VADeviceContext::lock).

#include "native_video.hpp"

#include "native_hdr_windows.hpp"

#include <d3dcompiler.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace kaa {
namespace {

constexpr size_t kMaxKept = 10;  // pictures held at most (each holds one of the decoder's surfaces)

std::string Narrow(const wchar_t* text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}

// 601, 709 or 2020 (as the page's shader picks: unspecified is 709 from 720 lines up).
int Matrix(const AVFrame* frame) {
    switch (frame->colorspace) {
        case AVCOL_SPC_BT709:
            return 709;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:
            return 2020;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
        case AVCOL_SPC_SMPTE240M:
            return 601;
        default:
            return frame->height >= 720 ? 709 : 601;
    }
}

DXGI_COLOR_SPACE_TYPE InputColorSpace(const AVFrame* frame) {
    const bool full = frame->color_range == AVCOL_RANGE_JPEG;
    switch (Matrix(frame)) {
        case 2020:
            return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
        case 709:
            return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
        default:
            return full ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
    }
}

}  // namespace

struct NativeVideo::Impl {
    uniapi::App& app;
    std::string error;
    std::string adapter;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoContext1> videoContext1;  // colour spaces as DXGI names them (Windows 8.1+)
    ComPtr<IDXGISwapChain1> swapChain;
    AVBufferRef* hwDevice = nullptr;
    bool nv12 = false;  // the video processor takes these as input
    bool p010 = false;

    // The lock FFmpeg takes around the immediate context, and so does everything here.
    std::recursive_mutex gpu;
    int width = 0;  // the swap chain's, the page area in physical pixels
    int height = 0;
    RECT rect{};    // where the picture goes (the page's canvas)
    bool hasRect = false;
    // Zoomed past 1:1 (the page says so): the picture's own pixels as sharp squares, as the page
    // draws its own (image-rendering: pixelated). Drawn at its own size into `pixels` first (by
    // the video processor or the HDR shader, as when fitted), then enlarged by point sampling.
    // Fitted: drawn straight to the window, the video processor's (or shader's) smooth scaling.
    bool sharp = false;
    ComPtr<ID3D11Texture2D> pixels;
    ComPtr<ID3D11RenderTargetView> pixelsTarget;
    ComPtr<ID3D11ShaderResourceView> pixelsView;
    ComPtr<ID3D11VideoProcessorOutputView> pixelsOutput;  // (belongs to the enumerator)
    D3D11_TEXTURE2D_DESC pixelsDesc{};
    ComPtr<ID3D11VertexShader> enlargeVs;
    ComPtr<ID3D11PixelShader> enlargePs;
    ComPtr<ID3D11SamplerState> pointSampler;
    bool enlargeTried = false;
    std::atomic<bool> lastSharp{false};
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11VideoProcessorOutputView> output;
    int inputWidth = 0;
    int inputHeight = 0;
    struct Input {
        ComPtr<ID3D11Texture2D> texture;  // held, so its address isn't reused while its view is cached
        ComPtr<ID3D11VideoProcessorInputView> view;
    };
    std::map<std::pair<ID3D11Texture2D*, UINT>, Input> inputs;

    // HDR pictures (PQ, HLG): drawn by HdrRenderer; on an HDR screen into the swap chain made
    // 10-bit PQ BT.2020 (with the picture's HDR10 metadata), otherwise tone mapped.
    HdrRenderer hdr;
    bool hdrTried = false;
    std::string hdrError;
    bool chainHdr10 = false;  // the swap chain is R10G10B10A2 in G2084 P2020 now
    DXGI_HDR_METADATA_HDR10 chainMetadata{};
    bool screenHdr = false;   // the window's screen is in HDR mode (Windows' "Use HDR")
    float screenPeak = 0;     // its peak brightness, nits
    std::chrono::steady_clock::time_point screenChecked{};
    HWND window = nullptr;
    std::atomic<int> hdrMode{0};  // setHdrMode's
    std::atomic<int> lastOutput{0};  // 0 none, 1 SDR (video processor), 2 HDR10, 3 tone mapped

    struct Picture {
        AVFrame* frame = nullptr;
        int serial = 0;
    };
    mutable std::mutex picturesMutex;
    std::map<uint64_t, Picture> pictures;  // by id, in decoding order
    uint64_t nextId = 1;
    uint64_t shown = 0;

    std::atomic<uint64_t> presented{0};
    std::atomic<uint64_t> kept{0};
    std::atomic<uint64_t> errors{0};

    explicit Impl(uniapi::App& owner) : app(owner) {}

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(picturesMutex);
            for (auto& [id, p] : pictures) av_frame_free(&p.frame);
            pictures.clear();
        }
        {
            std::lock_guard<std::recursive_mutex> lock(gpu);
            inputs.clear();
        }
        av_buffer_unref(&hwDevice);
    }

    static void Lock(void* self) { static_cast<Impl*>(self)->gpu.lock(); }
    static void Unlock(void* self) { static_cast<Impl*>(self)->gpu.unlock(); }

    bool init() {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels,
                                       2, D3D11_SDK_VERSION, &device, nullptr, &context);
        if (FAILED(hr)) return fail("no Direct3D 11 device with video support");
        ComPtr<ID3D10Multithread> multithread;
        if (SUCCEEDED(device.As(&multithread))) multithread->SetMultithreadProtected(TRUE);
        if (FAILED(device.As(&videoDevice)) || FAILED(context.As(&videoContext))) return fail("no D3D11 video device");
        context.As(&videoContext1);

        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> dxgiAdapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(device.As(&dxgiDevice)) || FAILED(dxgiDevice->GetAdapter(&dxgiAdapter)) ||
            FAILED(dxgiAdapter->GetParent(IID_PPV_ARGS(&factory)))) {
            return fail("no DXGI factory");
        }
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(dxgiAdapter->GetDesc(&desc))) adapter = Narrow(desc.Description);

        // Which inputs the video processor takes (a probe at 1080p).
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputWidth = content.OutputWidth = 1920;
        content.InputHeight = content.OutputHeight = 1080;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        ComPtr<ID3D11VideoProcessorEnumerator> probe;
        if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&content, &probe))) return fail("no D3D11 video processor");
        UINT support = 0;
        nv12 = SUCCEEDED(probe->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &support)) &&
               (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT);
        support = 0;
        p010 = SUCCEEDED(probe->CheckVideoProcessorFormat(DXGI_FORMAT_P010, &support)) &&
               (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT);
        support = 0;
        if (!nv12 || FAILED(probe->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &support)) ||
            !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
            return fail("the D3D11 video processor takes no NV12 or gives no BGRA");
        }

        DXGI_SWAP_CHAIN_DESC1 chain{};
        chain.Width = 64;  // resized to the page area (onUnderlayResized) before anything is drawn
        chain.Height = 64;
        chain.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        chain.SampleDesc.Count = 1;
        chain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        chain.BufferCount = 2;
        chain.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        chain.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        if (FAILED(factory->CreateSwapChainForComposition(device.Get(), &chain, nullptr, &swapChain))) {
            return fail("CreateSwapChainForComposition failed");
        }

        // FFmpeg's d3d11va device on this very device, taking this lock.
        hwDevice = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!hwDevice) return fail("no FFmpeg d3d11va device");
        auto* hw = reinterpret_cast<AVHWDeviceContext*>(hwDevice->data);
        auto* d3d = static_cast<AVD3D11VADeviceContext*>(hw->hwctx);
        d3d->device = device.Get();
        d3d->device->AddRef();  // FFmpeg releases what it holds
        d3d->lock = Lock;
        d3d->unlock = Unlock;
        d3d->lock_ctx = this;
        if (av_hwdevice_ctx_init(hwDevice) < 0) {
            av_buffer_unref(&hwDevice);
            return fail("FFmpeg can't use the D3D11 device");
        }
        return true;
    }

    bool fail(const char* why) {
        error = why;
        return false;
    }

    bool accepts(const AVFrame* frame) const {
        if (!hwDevice || !frame || frame->format != AV_PIX_FMT_D3D11 || !frame->hw_frames_ctx) return false;
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
        if (frames->device_ref->data != hwDevice->data) return false;
        return frames->sw_format == AV_PIX_FMT_NV12 ? nv12 : frames->sw_format == AV_PIX_FMT_P010 ? p010 : false;
    }

    // --- Drawing (UI thread, under the lock) ---

    void releaseTargets() {
        output.Reset();
        target.Reset();
    }

    bool makeTargets(bool forProcessor = true) {
        if (target && (output || !forProcessor)) return true;
        ComPtr<ID3D11Texture2D> buffer;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&buffer)))) return false;
        if (!target && FAILED(device->CreateRenderTargetView(buffer.Get(), nullptr, &target))) return false;
        if (forProcessor && enumerator && !output) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc{};
            desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (FAILED(videoDevice->CreateVideoProcessorOutputView(buffer.Get(), enumerator.Get(), &desc, &output))) {
                return false;
            }
        }
        return true;
    }

    bool makeProcessor(int w, int h) {
        if (processor && w == inputWidth && h == inputHeight) return true;
        processor.Reset();
        enumerator.Reset();
        output.Reset();
        pixelsOutput.Reset();
        inputs.clear();  // views belong to an enumerator
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputWidth = w;
        content.InputHeight = h;
        content.OutputWidth = std::max(1, width);
        content.OutputHeight = std::max(1, height);
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&content, &enumerator)) ||
            FAILED(videoDevice->CreateVideoProcessor(enumerator.Get(), 0, &processor))) {
            enumerator.Reset();
            return false;
        }
        inputWidth = w;
        inputHeight = h;
        videoContext->VideoProcessorSetStreamFrameFormat(processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        videoContext->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        const D3D11_VIDEO_COLOR black{};  // RGBA 0, 0, 0, 0: A is ignored (an opaque target)
        videoContext->VideoProcessorSetOutputBackgroundColor(processor.Get(), FALSE, &black);
        if (videoContext1) {
            videoContext1->VideoProcessorSetOutputColorSpace1(processor.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE space{};
            space.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            videoContext->VideoProcessorSetOutputColorSpace(processor.Get(), &space);
        }
        return true;
    }

    ID3D11VideoProcessorInputView* inputView(const AVFrame* frame) {
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        const auto slice = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));
        const auto key = std::make_pair(texture, slice);
        auto found = inputs.find(key);
        if (found != inputs.end()) return found->second.view.Get();
        Input input;
        input.texture = texture;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
        desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        desc.Texture2D.ArraySlice = slice;
        if (FAILED(videoDevice->CreateVideoProcessorInputView(texture, enumerator.Get(), &desc, &input.view))) {
            return nullptr;
        }
        return inputs.emplace(key, std::move(input)).first->second.view.Get();
    }

    // --- Sharp: the picture's own pixels, enlarged ---

    static constexpr const char* kEnlarge = R"(
Texture2D picture : register(t0);
SamplerState nearest : register(s0);
struct Out { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Out vs(uint id : SV_VertexID) {
    float2 p = float2((id << 1) & 2, id & 2);  // a triangle over the viewport
    Out o;
    o.position = float4(p.x * 2 - 1, 1 - p.y * 2, 0, 1);
    o.uv = p;
    return o;
}
float4 ps(Out i) : SV_Target { return picture.Sample(nearest, i.uv); }
)";

    bool enlargeReady() {
        if (enlargeTried) return enlargePs != nullptr;
        enlargeTried = true;
        ComPtr<ID3DBlob> vs, ps, messages;
        if (FAILED(D3DCompile(kEnlarge, std::strlen(kEnlarge), "enlarge", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, &messages)) ||
            FAILED(D3DCompile(kEnlarge, std::strlen(kEnlarge), "enlarge", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, &messages)) ||
            FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &enlargeVs)) ||
            FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &enlargePs))) {
            std::fprintf(stderr, "KAAPlay: zoomed pictures stay smooth: no shader to enlarge them\n");
            enlargePs.Reset();
            return false;
        }
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&sampler, &pointSampler))) enlargePs.Reset();
        return enlargePs != nullptr;
    }

    // `pixels` at w x h in `format` (the swap chain's), made again when either changes.
    bool makePixels(int w, int h, DXGI_FORMAT format) {
        if (pixels && pixelsDesc.Width == static_cast<UINT>(w) && pixelsDesc.Height == static_cast<UINT>(h) &&
            pixelsDesc.Format == format) {
            return true;
        }
        pixels.Reset();
        pixelsTarget.Reset();
        pixelsView.Reset();
        pixelsOutput.Reset();
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &pixels)) ||
            FAILED(device->CreateRenderTargetView(pixels.Get(), nullptr, &pixelsTarget)) ||
            FAILED(device->CreateShaderResourceView(pixels.Get(), nullptr, &pixelsView))) {
            pixels.Reset();
            return false;
        }
        pixelsDesc = desc;
        return true;
    }

    // `pixels` enlarged into the window at `rect`, each of its pixels a sharp block (point
    // sampling); black around it.
    void enlarge() {
        const float black[4] = {0, 0, 0, 1};
        context->ClearRenderTargetView(target.Get(), black);
        const D3D11_VIEWPORT viewport{static_cast<float>(rect.left), static_cast<float>(rect.top),
                                      static_cast<float>(rect.right - rect.left), static_cast<float>(rect.bottom - rect.top), 0, 1};
        ID3D11RenderTargetView* targets[1] = {target.Get()};
        ID3D11ShaderResourceView* views[1] = {pixelsView.Get()};
        ID3D11SamplerState* samplers[1] = {pointSampler.Get()};
        context->OMSetRenderTargets(1, targets, nullptr);
        context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        context->RSSetState(nullptr);
        context->RSSetViewports(1, &viewport);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(enlargeVs.Get(), nullptr, 0);
        context->PSSetShader(enlargePs.Get(), nullptr, 0);
        context->PSSetShaderResources(0, 1, views);
        context->PSSetSamplers(0, 1, samplers);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* none[1] = {nullptr};
        context->PSSetShaderResources(0, 1, none);
        context->OMSetRenderTargets(0, nullptr, nullptr);
    }

    // Draws `frame` (null: black) where the page's canvas is, and presents. UI thread.
    void draw(const AVFrame* frame) {
        std::lock_guard<std::recursive_mutex> lock(gpu);
        if (!swapChain || width <= 0 || height <= 0) return;
        bool drawn = false;
        const bool visible = frame && hasRect && rect.right > rect.left && rect.bottom > rect.top;
        const bool enlarged = visible && sharp && enlargeReady();
        lastSharp = enlarged;
        if (visible && HdrRenderer::IsHdr(frame) && hdrReady()) {
            drawn = drawHdr(frame);
            if (!drawn) ++errors;
        } else if (visible) {
            if (!setChain(false)) return;
            drawn = blit(frame);
            if (drawn) lastOutput = 1;
            if (!drawn) ++errors;
        }
        if (!drawn) {
            if (!makeTargets(false)) return;
            const float black[4] = {0, 0, 0, 1};
            context->ClearRenderTargetView(target.Get(), black);
        }
        const HRESULT hr = swapChain->Present(0, 0);
        if (FAILED(hr)) {
            ++errors;
            if (errors < 5) std::fprintf(stderr, "KAAPlay: native video Present failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        }
        if (drawn) ++presented;
    }

    // --- HDR ---

    bool hdrReady() {
        if (!hdrTried) {
            hdrTried = true;
            if (!hdr.init(device.Get(), hdrError)) {
                std::fprintf(stderr, "KAAPlay: HDR pictures go through the video processor: %s\n", hdrError.c_str());
            }
        }
        return hdr.ready();
    }

    // The swap chain as 10-bit PQ BT.2020 (an HDR picture on an HDR screen) or 8-bit sRGB.
    bool setChain(bool hdr10) {
        if (hdr10 == chainHdr10) return true;
        releaseTargets();
        const DXGI_FORMAT format = hdr10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        if (FAILED(swapChain->ResizeBuffers(0, width, height, format, 0))) {
            ++errors;
            return false;
        }
        ComPtr<IDXGISwapChain3> chain3;
        if (SUCCEEDED(swapChain.As(&chain3))) {
            chain3->SetColorSpace1(hdr10 ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        }
        if (!hdr10) {
            ComPtr<IDXGISwapChain4> chain4;
            if (SUCCEEDED(swapChain.As(&chain4))) chain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
        }
        chainMetadata = {};
        chainHdr10 = hdr10;
        return true;
    }

    // The process's uniapi window (the one top-level window of class "uniapi.window").
    static BOOL CALLBACK FindWindowOfProcess(HWND hwnd, LPARAM found) {
        DWORD process = 0;
        GetWindowThreadProcessId(hwnd, &process);
        wchar_t name[32] = {};
        if (process == GetCurrentProcessId() && GetClassNameW(hwnd, name, 32) && std::wcscmp(name, L"uniapi.window") == 0) {
            *reinterpret_cast<HWND*>(found) = hwnd;
            return FALSE;
        }
        return TRUE;
    }

    // Whether the window's screen is in HDR mode, asked at most once a second (it changes when the
    // window moves to another screen, or HDR is switched on or off).
    void checkScreen() {
        const auto now = std::chrono::steady_clock::now();
        if (now - screenChecked < std::chrono::seconds(1)) return;
        screenChecked = now;
        if (!window || !IsWindow(window)) {
            window = nullptr;
            EnumWindows(FindWindowOfProcess, reinterpret_cast<LPARAM>(&window));
        }
        const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
        ComPtr<IDXGIAdapter1> adapter1;
        for (UINT a = 0; factory->EnumAdapters1(a, &adapter1) != DXGI_ERROR_NOT_FOUND; ++a, adapter1.Reset()) {
            ComPtr<IDXGIOutput> out;
            for (UINT o = 0; adapter1->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o, out.Reset()) {
                DXGI_OUTPUT_DESC desc{};
                if (FAILED(out->GetDesc(&desc)) || desc.Monitor != monitor) continue;
                ComPtr<IDXGIOutput6> out6;
                DXGI_OUTPUT_DESC1 desc1{};
                if (SUCCEEDED(out.As(&out6)) && SUCCEEDED(out6->GetDesc1(&desc1))) {
                    screenHdr = desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                    screenPeak = desc1.MaxLuminance;
                } else {
                    screenHdr = false;
                }
                return;
            }
        }
    }

    bool drawHdr(const AVFrame* frame) {
        checkScreen();
        const int mode = hdrMode;
        const bool hdr10 = mode == 1 || (mode == 0 && screenHdr);
        if (!setChain(hdr10) || !makeTargets(false)) return false;
        const auto hdrOutput = hdr10 ? HdrRenderer::Output::Hdr10 : HdrRenderer::Output::Sdr;
        if (lastSharp) {  // at its own size, then enlarged
            const DXGI_FORMAT format = hdr10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
            if (!makePixels(frame->width, frame->height, format) ||
                !hdr.draw(context.Get(), frame, pixelsTarget.Get(), RECT{0, 0, frame->width, frame->height}, hdrOutput)) {
                return false;
            }
            enlarge();
        } else {
            const float black[4] = {0, 0, 0, 1};  // (0 is black in PQ, too)
            context->ClearRenderTargetView(target.Get(), black);
            if (!hdr.draw(context.Get(), frame, target.Get(), rect, hdrOutput)) return false;
        }
        if (hdr10) {
            const DXGI_HDR_METADATA_HDR10 metadata = HdrRenderer::Metadata(frame);
            ComPtr<IDXGISwapChain4> chain4;
            if (std::memcmp(&metadata, &chainMetadata, sizeof metadata) != 0 && SUCCEEDED(swapChain.As(&chain4))) {
                chain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof metadata, const_cast<DXGI_HDR_METADATA_HDR10*>(&metadata));
                chainMetadata = metadata;
            }
        }
        lastOutput = hdr10 ? 2 : 3;
        return true;
    }

    bool blit(const AVFrame* frame) {
        if (!makeProcessor(frame->width, frame->height) || !makeTargets()) return false;
        if (!lastSharp) return process(frame, output.Get(), rect, RECT{0, 0, width, height});
        // At its own size (the video processor's colour conversion, no scaling), then enlarged.
        if (!makePixels(frame->width, frame->height, DXGI_FORMAT_B8G8R8A8_UNORM)) return false;
        if (!pixelsOutput) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc{};
            desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (FAILED(videoDevice->CreateVideoProcessorOutputView(pixels.Get(), enumerator.Get(), &desc, &pixelsOutput))) return false;
        }
        const RECT whole{0, 0, frame->width, frame->height};
        if (!process(frame, pixelsOutput.Get(), whole, whole)) return false;
        enlarge();
        return true;
    }

    // The video processor: `frame` into `destination` of `into` (whose whole is `whole`). A zoomed
    // picture reaches past the window: only what is inside it is drawn, from the part of the
    // picture that falls there (the processor is given rectangles inside both).
    bool process(const AVFrame* frame, ID3D11VideoProcessorOutputView* into, const RECT& destination, const RECT& whole) {
        ID3D11VideoProcessorInputView* input = inputView(frame);
        if (!input) return false;
        RECT inWindow{};
        const auto nothing = [&] {  // nothing of it in the window (a window of no size): black
            if (into == output.Get() && target) {
                const float black[4] = {0, 0, 0, 1};
                context->ClearRenderTargetView(target.Get(), black);
            }
            return true;
        };
        if (!IntersectRect(&inWindow, &destination, &whole)) return nothing();
        const double sx = static_cast<double>(frame->width) / (destination.right - destination.left);
        const double sy = static_cast<double>(frame->height) / (destination.bottom - destination.top);
        const auto at = [](double v, int most) { return std::clamp(static_cast<int>(std::lround(v)), 0, most); };
        RECT source{at((inWindow.left - destination.left) * sx, frame->width), at((inWindow.top - destination.top) * sy, frame->height),
                    at((inWindow.right - destination.left) * sx, frame->width), at((inWindow.bottom - destination.top) * sy, frame->height)};
        if (source.right <= source.left || source.bottom <= source.top) return nothing();  // less than a pixel of it
        ID3D11VideoProcessor* vp = processor.Get();
        videoContext->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &source);
        videoContext->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &inWindow);
        videoContext->VideoProcessorSetOutputTargetRect(vp, TRUE, &whole);
        if (videoContext1) {
            videoContext1->VideoProcessorSetStreamColorSpace1(vp, 0, InputColorSpace(frame));
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE space{};
            space.YCbCr_Matrix = Matrix(frame) == 601 ? 0 : 1;
            space.Nominal_Range = frame->color_range == AVCOL_RANGE_JPEG ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                                                         : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            videoContext->VideoProcessorSetStreamColorSpace(vp, 0, &space);
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = input;
        return SUCCEEDED(videoContext->VideoProcessorBlt(vp, into, 0, 1, &stream));
    }

    // `frame` as the screen shows it (the same video processor) at w × h: RGBA, rows top first.
    bool readBack(const AVFrame* frame, int w, int h, std::vector<uint8_t>& rgba) {
        std::lock_guard<std::recursive_mutex> lock(gpu);
        // An HDR picture as an SDR screen shows it (tone mapped): a PNG is SDR.
        const bool hdrPicture = HdrRenderer::IsHdr(frame) && hdrReady();
        if (!hdrPicture && !makeProcessor(frame->width, frame->height)) return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11Texture2D> staging;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        ComPtr<ID3D11RenderTargetView> renderTarget;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC viewDesc{};
        viewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture))) return false;
        if (hdrPicture ? FAILED(device->CreateRenderTargetView(texture.Get(), nullptr, &renderTarget))
                       : FAILED(videoDevice->CreateVideoProcessorOutputView(texture.Get(), enumerator.Get(), &viewDesc, &view))) {
            return false;
        }
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
        const RECT whole{0, 0, w, h};
        if (hdrPicture ? !hdr.draw(context.Get(), frame, renderTarget.Get(), whole, HdrRenderer::Output::Sdr)
                       : !process(frame, view.Get(), whole, whole)) {
            return false;
        }
        context->CopyResource(staging.Get(), texture.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        rgba.resize(static_cast<size_t>(w) * h * 4);
        for (int y = 0; y < h; ++y) {
            const uint8_t* s = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
            uint8_t* d = rgba.data() + static_cast<size_t>(y) * w * 4;
            for (int x = 0; x < w; ++x, s += 4, d += 4) {
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = 255;
            }
        }
        context->Unmap(staging.Get(), 0);
        return true;
    }

    // A reference to the picture on screen (null: none). The caller frees it.
    AVFrame* current() {
        std::lock_guard<std::mutex> lock(picturesMutex);
        auto found = pictures.find(shown);
        return found != pictures.end() ? av_frame_clone(found->second.frame) : nullptr;
    }

    void redraw() {
        AVFrame* frame = current();
        draw(frame);
        av_frame_free(&frame);
    }

    void resize(int w, int h) {
        if (w <= 0 || h <= 0) return;
        {
            std::lock_guard<std::recursive_mutex> lock(gpu);
            if (w == width && h == height) return;
            releaseTargets();
            if (FAILED(swapChain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) {
                ++errors;
                return;
            }
            width = w;
            height = h;
            processor.Reset();  // its output size is a hint: made again for the new one
            enumerator.Reset();
            inputs.clear();
        }
        redraw();
    }

    void freeWhere(const std::function<bool(uint64_t, const Picture&)>& drop) {
        std::vector<AVFrame*> gone;
        {
            std::lock_guard<std::mutex> lock(picturesMutex);
            for (auto it = pictures.begin(); it != pictures.end();) {
                if (drop(it->first, it->second)) {
                    gone.push_back(it->second.frame);
                    it = pictures.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (AVFrame*& f : gone) av_frame_free(&f);
    }
};

NativeVideo::NativeVideo(uniapi::App& app) : impl_(std::make_unique<Impl>(app)) {
    Impl& d = *impl_;
    if (!d.init()) {
        std::fprintf(stderr, "KAAPlay: no native video: %s\n", d.error.c_str());
        d.swapChain.Reset();
        return;
    }
    Impl* self = impl_.get();
    app.onUnderlayResized = [self](int w, int h) { self->resize(w, h); };
    if (!app.setUnderlay(d.swapChain.Get())) {
        d.error = "uniapi didn't take the swap chain as the window's underlay";
        std::fprintf(stderr, "KAAPlay: no native video: %s\n", d.error.c_str());
        app.onUnderlayResized = nullptr;
        av_buffer_unref(&d.hwDevice);
        d.swapChain.Reset();
    }
}

NativeVideo::~NativeVideo() {
    if (impl_->swapChain) {
        impl_->app.setUnderlay(nullptr);
        impl_->app.onUnderlayResized = nullptr;
    }
}

bool NativeVideo::available() const { return impl_->swapChain && impl_->hwDevice; }
const std::string& NativeVideo::error() const { return impl_->error; }

std::string NativeVideo::description() const {
    if (!available()) return {};
    return "Direct3D 11 video processor" + (impl_->adapter.empty() ? std::string() : " (" + impl_->adapter + ")");
}

AVBufferRef* NativeVideo::device() const { return available() ? impl_->hwDevice : nullptr; }
bool NativeVideo::accepts(const AVFrame* frame) const { return available() && impl_->accepts(frame); }

uint64_t NativeVideo::keep(const AVFrame* frame, int serial) {
    Impl& d = *impl_;
    if (!accepts(frame)) return 0;
    AVFrame* ref = av_frame_clone(frame);
    if (!ref) return 0;
    std::lock_guard<std::mutex> lock(d.picturesMutex);
    if (d.pictures.size() >= kMaxKept) {
        av_frame_free(&ref);
        return 0;  // the decoder would run out of surfaces: this one goes the copying way
    }
    const uint64_t id = d.nextId++;
    d.pictures.emplace(id, Impl::Picture{ref, serial});
    ++d.kept;
    return id;
}

void NativeVideo::show(uint64_t id) {
    Impl& d = *impl_;
    if (!available()) return;
    AVFrame* frame = nullptr;
    {
        std::lock_guard<std::mutex> lock(d.picturesMutex);
        if (id != 0) {
            auto found = d.pictures.find(id);
            if (found == d.pictures.end()) return;  // gone already (a seek): what is shown stays
            frame = av_frame_clone(found->second.frame);
        }
        d.shown = id;
    }
    d.freeWhere([id](uint64_t pictureId, const Impl::Picture&) { return id == 0 || pictureId < id; });
    d.draw(frame);
    av_frame_free(&frame);
}

void NativeVideo::setRect(int x, int y, int width, int height, bool sharp) {
    Impl& d = *impl_;
    if (!available()) return;
    {
        std::lock_guard<std::recursive_mutex> lock(d.gpu);
        const RECT next{x, y, x + std::max(0, width), y + std::max(0, height)};
        if (d.hasRect && EqualRect(&next, &d.rect) && d.sharp == sharp) return;
        d.rect = next;
        d.hasRect = true;
        d.sharp = sharp;
    }
    d.redraw();
}

void NativeVideo::dropBefore(int serial) {
    Impl& d = *impl_;
    // (the predicate runs under picturesMutex, which guards `shown`)
    d.freeWhere([&d, serial](uint64_t id, const Impl::Picture& p) { return id != d.shown && p.serial < serial; });
}

void NativeVideo::dropAll() {
    Impl& d = *impl_;
    if (!available()) return;
    {
        std::lock_guard<std::mutex> lock(d.picturesMutex);
        d.shown = 0;
    }
    d.freeWhere([](uint64_t, const Impl::Picture&) { return true; });
    {
        std::lock_guard<std::recursive_mutex> lock(d.gpu);
        d.inputs.clear();  // the decoder's textures go with its session
        d.hdr.release();
    }
    d.draw(nullptr);
}

void NativeVideo::setHdrMode(int mode) {
    impl_->hdrMode = mode;
    impl_->redraw();
}

bool NativeVideo::still(int width, int height, std::vector<uint8_t>& rgba) {
    if (!available() || width <= 0 || height <= 0) return false;
    AVFrame* frame = impl_->current();
    const bool ok = frame && impl_->readBack(frame, width, height, rgba);
    av_frame_free(&frame);
    return ok;
}

uniapi::json NativeVideo::stats() const {
    const Impl& d = *impl_;
    size_t held = 0;
    {
        std::lock_guard<std::mutex> lock(d.picturesMutex);
        held = d.pictures.size();
    }
    static const char* const outputs[] = {"none", "sdr", "hdr10", "tonemapped"};
    return {{"presented", d.presented.load()}, {"kept", d.kept.load()}, {"held", held}, {"errors", d.errors.load()},
            {"output", outputs[d.lastOutput.load() & 3]}, {"sharp", d.lastSharp.load()}, {"screenHdr", d.screenHdr}, {"screenPeak", d.screenPeak}};
}

}  // namespace kaa
