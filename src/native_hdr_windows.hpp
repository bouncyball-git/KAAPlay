#pragma once

// HdrRenderer: draws an HDR picture (PQ or HLG, a D3D11 hardware picture) with shaders of its own,
// for NativeVideo. The D3D11 video processor converts colour spaces but doesn't tone map, and what
// it does with PQ varies by driver, so HDR pictures take this way:
//
//   Hdr10  the PQ signal in BT.2020, for a 10-bit swap chain in DXGI_COLOR_SPACE_RGB_FULL_G2084_
//          NONE_P2020 (an HDR screen): PQ as it is; HLG through its OOTF (1000 nits) into PQ.
//   Sdr    tone mapped for an SDR screen: the brightness in PQ space through the BT.2390 EETF
//          (the source's peak down to SDR white, 203 nits), BT.2020 to 709 (out-of-gamut colours
//          desaturated towards their luminance), BT.1886 (gamma 2.4) as SDR video is.
//
// web/renderer.js does the same Sdr mapping for the pictures the page draws.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <string>

struct AVFrame;

namespace kaa {

class HdrRenderer {
public:
    enum class Output { Hdr10, Sdr };

    static constexpr float kSdrWhite = 203;  // nits: SDR's white in HDR (BT.2408)

    // Whether a picture is HDR (PQ or HLG transfer).
    static bool IsHdr(const AVFrame* frame);
    // The source's peak in nits: MaxCLL, else the mastering display's, else 1000.
    static float Peak(const AVFrame* frame);
    // HDR10 metadata for the swap chain (BT.2020 / D65 / 1000 nits where the picture says nothing).
    static DXGI_HDR_METADATA_HDR10 Metadata(const AVFrame* frame);

    // Compiles the shaders. False (with `error`) if it can't.
    bool init(ID3D11Device* device, std::string& error);
    bool ready() const { return pixelShader_ != nullptr; }

    // Draws `frame` into `target` at `rect` (pixels of the target). Under the device's lock.
    bool draw(ID3D11DeviceContext* context, const AVFrame* frame, ID3D11RenderTargetView* target, const RECT& rect,
              Output output);

    // Lets go of the copy of the picture (a session ended).
    void release();

private:
    bool prepare(const AVFrame* frame);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
    // The decoder's texture array can't be sampled: each picture is copied (on the GPU) into this.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> copy_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> luma_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> chroma_;
    D3D11_TEXTURE2D_DESC copyDesc_{};
};

}  // namespace kaa
