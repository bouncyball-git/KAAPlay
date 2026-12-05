#pragma once

// NativeVideo: pictures drawn natively under the page (uniapi's Window::setUnderlay), straight
// from the GPU decoder: no copy to memory, no upload to WebGL.
//
// Windows: a Direct3D 11 device shared with FFmpeg's d3d11va decoder; a decoded picture (a slice
// of the decoder's texture array) is drawn by the D3D11 video processor (YUV to RGB, scaling)
// into a swap chain for composition under the page. The page still decides which picture shows
// when (its sound is the clock): it tells C++ with a "present" event, and draws only the controls
// and bitmap subtitles over a transparent canvas.
//
// Elsewhere (and when Windows can't: no device, no video processor) it isn't available, and the
// pictures go to the page as before.

#include <uniapi/uniapi.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct AVBufferRef;
struct AVFrame;

namespace kaa {

class NativeVideo {
public:
    // Makes the device and the swap chain and sets it as the window's underlay. UI thread, before
    // or after run(). available() says whether it worked (error() why not).
    explicit NativeVideo(uniapi::App& app);
    ~NativeVideo();
    NativeVideo(const NativeVideo&) = delete;
    NativeVideo& operator=(const NativeVideo&) = delete;

    bool available() const;
    const std::string& error() const;
    // "Direct3D 11 video processor (<adapter>)", for the page's stats.
    std::string description() const;

    // FFmpeg's hardware device on the same GPU (an AVHWDeviceContext of type d3d11va), borrowed:
    // the decoder takes its own reference. Null when not available.
    AVBufferRef* device() const;
    // Whether a decoded picture can be drawn natively (a hardware picture of device()).
    bool accepts(const AVFrame* frame) const;

    // Any thread: keeps a reference to a hardware picture until it is shown and replaced, or
    // dropped. Returns its id (> 0), or 0 when it can't be kept.
    uint64_t keep(const AVFrame* frame, int serial);
    // UI thread: shows picture `id` (0: nothing, black). The pictures kept before it go.
    void show(uint64_t id);
    // UI thread: where the picture goes, in the page area's physical pixels (the page's canvas);
    // sharp: zoomed past 1:1, its own pixels enlarged as sharp squares (fitted: smoothly scaled).
    void setRect(int x, int y, int width, int height, bool sharp = false);
    // UI thread: the pictures of serials before `serial` that aren't on screen go (a seek).
    void dropBefore(int serial);
    // UI thread: every picture goes (the file closed); black.
    void dropAll();

    // Any thread: the picture on screen as RGBA, rows top first, at width × height, drawn as the
    // screen has it (the same video processor). False when none is shown.
    bool still(int width, int height, std::vector<uint8_t>& rgba);

    // HDR pictures: 0 as the screen is (HDR10 to a screen in HDR mode, else tone mapped), 1 always
    // HDR10 (Windows then maps it to an SDR screen itself), 2 always tone mapped.
    void setHdrMode(int mode);

    // {presented, kept, held, errors, output (none, sdr, hdr10, tonemapped), screenHdr, screenPeak}
    uniapi::json stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace kaa
