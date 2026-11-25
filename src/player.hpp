#pragma once

// Player: opens a media file with FFmpeg and streams its decoded pictures and sound to the page.
//
//   demux thread      reads packets, hands them to the decoders' queues; seeks
//   video thread      decodes (hardware where it can), writes planar YUV into "video" stream slots
//   audio thread      decodes, resamples to stereo float at the page's rate, into "audio" slots
//
// The page owns presentation: its AudioWorklet plays the sound and is the clock, and it shows each
// picture at its time on the display's refresh. Everything published carries a serial: open() and
// seek() start a new one, so the page (and the threads here) drop what belongs to an older one.
//
// Every public method runs on the UI thread.

#include "slot_pool.hpp"

#include <uniapi/uniapi.hpp>

#include <atomic>
#include <memory>
#include <string>

namespace kaa {

struct PlayerOptions {
    // Hardware decoding: "auto" (the platform's usual API, software if it can't), "no", or an
    // FFmpeg device type ("d3d11va", "dxva2", "cuda", "vaapi", "videotoolbox"...).
    std::string hwdec = "auto";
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
    void open(const std::string& path);
    // Stops playback and forgets the file.
    void close();
    // Moves to `seconds`; exact decodes up to that very picture, otherwise the keyframe before it
    // is shown (fast, for dragging the seek bar). Returns the new serial (0: nothing open).
    int seek(double seconds, bool exact);

    const std::string& path() const { return path_; }

private:
    struct Session;
    void sessionReady(uint64_t id);
    void sessionFailed(uint64_t id, const std::string& message);

    uniapi::App& app_;
    PlayerOptions options_;
    SlotPool videoPool_;
    SlotPool audioPool_;
    std::unique_ptr<Session> session_;
    uint64_t lastSessionId_ = 0;
    std::atomic<int> serials_{0};  // every serial ever handed out, so each is unique
    int sampleRate_ = 0;
    bool norm16_ = false;
    bool configured_ = false;
    std::string path_;
    std::string pendingPath_;  // opened once the page has configured
    int refillTimer_ = 0;
};

}  // namespace kaa
