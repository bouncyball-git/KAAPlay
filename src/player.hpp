#pragma once

// Player: opens a media file with FFmpeg and streams its decoded pictures and sound to the page.
//
//   demux thread      reads packets, hands them to the decoders' queues; seeks; decodes subtitles
//   video thread      decodes (hardware where it can), writes planar YUV into "video" stream slots,
//                     a bitmap subtitle that starts on a picture after it in the same slot; or,
//                     drawn natively under the page (NativeVideo), keeps the GPU's picture and
//                     sends only its id (meta.native) and the subtitle
//   audio thread      decodes, resamples to stereo float at the page's rate, changes the tempo at
//                     another speed, into "audio" slots
//
// The page owns presentation: its AudioWorklet plays the sound and is the clock, and it shows each
// picture at its time on the display's refresh. Everything published carries a serial: open(),
// seek(), step() and setSpeed() start a new one, so the page (and the threads here) drop what
// belongs to an older one. Text subtitles go to the page as events, ahead of their time.
//
// Every public method runs on the UI thread.

#include "native_video.hpp"
#include "slot_pool.hpp"

#include <uniapi/uniapi.hpp>

#include <atomic>
#include <map>
#include <mutex>
#include <thread>
#include <memory>
#include <string>
#include <vector>

namespace kaa {

struct PlayerOptions {
    // Hardware decoding: "auto" (each file on the first of the platform's GPU decoders that can
    // decode it, software if none can), "no", or one FFmpeg device type ("d3d11va", "dxva2",
    // "cuda", "vulkan", "vaapi", "videotoolbox"...).
    std::string hwdec = "auto";
    // Where pictures are drawn: "native" (under the page, straight from the GPU decoder, where the
    // platform has it: Windows) or "web" (copied into the page, drawn with WebGL).
    std::string video = "native";
    // HDR pictures drawn natively: "auto" (HDR10 to a screen in HDR mode, else tone mapped to
    // SDR), "on" (always HDR10), "off" (always tone mapped). The page always tone maps.
    std::string hdr = "auto";
};

// What to open, and where.
struct OpenRequest {
    std::string path;
    double start = 0;        // seconds; > 0 starts with an exact seek there
    int audioStream = -1;    // the file's stream index; -1: the best one; -2: none
    int subtitleStream = -1; // -1: the one marked default (or forced), if any; -2: none
};

class Player {
public:
    Player(uniapi::App& app, PlayerOptions options);
    ~Player();
    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;

    // The page is ready: the AudioContext's sample rate, and whether WebGL can sample 16-bit
    // textures (EXT_texture_norm16), which keeps 10- and 12-bit video at full precision.
    void configure(int sampleRate, bool norm16);
    // The page went away (closed or reloading): playback stops; the file reopens when a page
    // configures again.
    void pageGone();

    // Opens a file (or URL) and starts sending it; "opened" or "error" follows as an event.
    void open(const OpenRequest& request);
    void open(const std::string& path) { open(OpenRequest{path}); }
    // Opens the same file again with other tracks, at `at` seconds.
    void selectTracks(int audioStream, int subtitleStream, double at);
    // Stops playback and forgets the file.
    void close();
    // Moves to `seconds`; exact decodes up to that very picture, otherwise the keyframe before it
    // is shown (fast, for dragging the seek bar). Returns the new serial (0: nothing open).
    int seek(double seconds, bool exact);
    // One picture on (+1) or back (-1) from the picture at `from`: from the step cache when it
    // holds it (at once, no decoding), else by an exact seek that fills the cache with the
    // pictures before it (so stepping back again is instant). {s, pts, cached}.
    uniapi::json step(int direction, double from);
    // Plays at `rate` (0.25 to 4; the sound keeps its pitch) from `at`. Returns the new serial.
    int setSpeed(double rate, double at);
    double speed() const { return speed_; }
    // The page shows the native picture `id` (meta.native; 0: none).
    void present(uint64_t id);
    // Where the page's canvas is, in physical pixels (for the native picture).
    void setVideoRect(int x, int y, int width, int height, bool sharp = false);
    // The native output's description ("" when the page draws the pictures).
    std::string nativeVideo() const;
    // Whether files opened from now on use the native output (the self-test turns it off).
    void setNativeOutput(bool on) { useNative_ = on; }
    // Any thread: the native picture on screen as RGBA, rows top first. False when none.
    bool nativeStill(int width, int height, std::vector<uint8_t>& rgba);
    // Nothing is shown (the page hidden, the window minimised): pictures are decoded (reference
    // pictures only) to keep up with the clock, but not converted or sent.
    void setHidden(bool hidden);
    // The page's clock (media seconds, the speed it moves at, whether it moves, and the serial it
    // is for), for the decoders: while hidden, and to skip pictures that come too late.
    void setClock(double seconds, double rate, bool moving, int serial);

    const std::string& path() const { return request_.path; }
    // Pictures C++ didn't send this session: {late (came after their time), hidden}; and for
    // diagnosis its serial, the page's clock as C++ has it, the last picture decoded, pictures
    // decoded on the GPU and in software.
    uniapi::json stats() const;
    // The open video's size (0 when none), for the still sink.
    int videoWidth() const;
    int videoHeight() const;

private:
    struct Session;
    void sessionReady(uint64_t id);
    void sessionFailed(uint64_t id, const std::string& message);
    void stopSession();
    void publishPendingStep();
    // Any thread: the GPU decoding device of `type` (an AVHWDeviceContext), made the first time and
    // kept (D3D11VA: the native output's own, where there is one). Null where it can't be made
    // (no such GPU or driver): not tried again.
    struct AVBufferRef* hardwareDevice(int type);
    // Makes the CUDA and Vulkan devices on a thread of their own, once (configure).
    void warmUpHardware();

    uniapi::App& app_;
    PlayerOptions options_;
    std::unique_ptr<NativeVideo> native_;  // null, or not available(): the page draws
    std::mutex hardwareMutex_;
    std::map<int, struct AVBufferRef*> hardwareDevices_;  // by AVHWDeviceType; null: can't be made
    std::thread warmUp_;
    bool useNative_ = true;
    SlotPool videoPool_;
    SlotPool audioPool_;
    std::unique_ptr<Session> session_;
    uint64_t lastSessionId_ = 0;
    std::atomic<int> serials_{0};  // every serial ever handed out, so each is unique
    int sampleRate_ = 0;
    bool norm16_ = false;
    bool configured_ = false;
    double speed_ = 1;
    OpenRequest request_;       // the open file (path empty: none)
    OpenRequest pending_;       // opened once the page has configured
    int refillTimer_ = 0;
    // A picture from the step cache waiting for a free slot: {session, serial}, the picture's
    // bytes and meta (see step()).
    struct PendingStep;
    std::unique_ptr<PendingStep> pendingStep_;
};

}  // namespace kaa
