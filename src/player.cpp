#include "player.hpp"

#include "hdr.hpp"
#include "tempo.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace kaa {
namespace {

using namespace std::chrono_literals;
using uniapi::json;
using SteadyClock = std::chrono::steady_clock;

constexpr int kVideoSlots = 6;   // pictures in flight: decoded ahead, or waiting in the page for their time
constexpr int kAudioSlots = 32;  // sound chunks in flight (~0.7 s of 1024-sample chunks)
constexpr size_t kAudioSlotFrames = 8192;
constexpr size_t kAudioSlotSize = kAudioSlotFrames * 2 * sizeof(float);  // stereo float
// The page's clock reports (every 0.25 s) this late: the page was frozen; late pictures until
// kPageStallGrace after they come again are from that (Session::pageStalled).
constexpr auto kPageStallGap = std::chrono::milliseconds(500);
constexpr auto kPageStallGrace = std::chrono::milliseconds(500);
// Decoding only reference pictures to catch up ends once a picture is this far ahead of the
// page's clock (seconds at 1×; times the speed).
constexpr double kCaughtUp = 0.1;
constexpr size_t kMaxQueueBytes = 64 * 1024 * 1024;  // packets read ahead, all tracks together
constexpr int kMinQueuePackets = 25;                  // and per track: this many, a second's worth
constexpr size_t kStepCacheBytes = 384u << 20;        // pictures kept for stepping
constexpr size_t kStepCacheFrames = 120;
constexpr size_t kSubtitleBytes = 64u << 20;          // bitmap subtitles kept (decoded once per seek)
constexpr int kMaxSubtitleRects = 16;
constexpr double kUnknownEnd = std::numeric_limits<double>::infinity();

std::string AvError(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return text;
}

std::string FileName(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string Tag(const AVStream* stream, const char* key) {
    const AVDictionaryEntry* entry = av_dict_get(stream->metadata, key, nullptr, 0);
    return entry && entry->value ? entry->value : "";
}

// The text of an ASS event line as FFmpeg's subtitle decoders give it
// ("ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text"), without its override tags.
std::string AssText(const char* line) {
    const char* text = line;
    for (int commas = 0; commas < 8 && *text; ++text) {
        if (*text == ',') ++commas;
    }
    std::string out;
    for (const char* p = text; *p; ++p) {
        if (*p == '{') {  // {\i1}, {\pos(...)}: styling this overlay doesn't do
            const char* close = std::strchr(p, '}');
            if (close) {
                p = close;
                continue;
            }
        }
        if (*p == '\\' && (p[1] == 'N' || p[1] == 'n')) {
            out += '\n';
            ++p;
        } else if (*p == '\\' && p[1] == 'h') {
            out += ' ';
            ++p;
        } else {
            out += *p;
        }
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\r')) out.pop_back();
    return out;
}

// Packets for one decoder, each tagged with the serial it was read under.
class PacketQueue {
public:
    struct Item {
        AVPacket* packet = nullptr;  // owned; null for the end-of-file marker
        int serial = 0;
        bool eof = false;
    };

    ~PacketQueue() { flush(); }

    void put(AVPacket* packet, int serial, bool eof) {
        std::lock_guard<std::mutex> lock(mutex_);
        items_.push_back({packet, serial, eof});
        if (packet) {
            bytes_ += packet->size + sizeof(*packet);
            duration_ += packet->duration;
        }
        ready_.notify_one();
    }

    // Waits for the next item; false once aborted.
    bool get(Item& item) {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [&] { return aborted_ || !items_.empty(); });
        if (aborted_) return false;
        item = items_.front();
        items_.pop_front();
        if (item.packet) {
            bytes_ -= item.packet->size + sizeof(*item.packet);
            duration_ -= item.packet->duration;
        }
        return true;
    }

    void flush() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (Item& item : items_) av_packet_free(&item.packet);
        items_.clear();
        bytes_ = 0;
        duration_ = 0;
    }

    void abort() {
        std::lock_guard<std::mutex> lock(mutex_);
        aborted_ = true;
        ready_.notify_all();
    }

    size_t bytes() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return bytes_;
    }

    // Whether the queue holds enough to keep its decoder busy for a while.
    bool enough(double timeBase) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<int>(items_.size()) > kMinQueuePackets && (duration_ == 0 || duration_ * timeBase > 1.0);
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Item> items_;
    size_t bytes_ = 0;
    int64_t duration_ = 0;
    bool aborted_ = false;
};

// How one picture of the session's output format lies in a slot: the planes one after the
// other, rows without padding.
struct VideoLayout {
    AVPixelFormat format = AV_PIX_FMT_NONE;
    int width = 0;
    int height = 0;
    int chromaWidth = 0;
    int chromaHeight = 0;
    int planes = 0;          // 3: Y, U, V; 2: Y, then U and V interleaved
    int bytesPerSample = 1;  // 1 or 2
    int depth = 8;           // significant bits per sample
    double scale = 1;        // a 16-bit texture's 0..1 to 0..1 of `depth` bits
    size_t size = 0;
};

// Formats the page draws as they are; anything else is converted to one of them.
bool DrawsDirectly(AVPixelFormat format, bool norm16) {
    switch (format) {
        case AV_PIX_FMT_YUV420P:
        case AV_PIX_FMT_YUVJ420P:
        case AV_PIX_FMT_YUV422P:
        case AV_PIX_FMT_YUVJ422P:
        case AV_PIX_FMT_YUV444P:
        case AV_PIX_FMT_YUVJ444P:
        case AV_PIX_FMT_NV12:
            return true;
        case AV_PIX_FMT_YUV420P10LE:
        case AV_PIX_FMT_YUV420P12LE:
        case AV_PIX_FMT_YUV420P16LE:
        case AV_PIX_FMT_YUV422P10LE:
        case AV_PIX_FMT_YUV422P12LE:
        case AV_PIX_FMT_YUV444P10LE:
        case AV_PIX_FMT_YUV444P12LE:
        case AV_PIX_FMT_YUV444P16LE:
        case AV_PIX_FMT_P010LE:
        case AV_PIX_FMT_P016LE:
            return norm16;
        default:
            return false;
    }
}

bool IsFullRangeFormat(int format) {
    switch (format) {
        case AV_PIX_FMT_YUVJ420P:
        case AV_PIX_FMT_YUVJ422P:
        case AV_PIX_FMT_YUVJ444P:
        case AV_PIX_FMT_YUVJ440P:
        case AV_PIX_FMT_YUVJ411P:
            return true;
        default:
            return false;
    }
}

bool IsRgbFormat(int format) {
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(format));
    return desc && (desc->flags & AV_PIX_FMT_FLAG_RGB);
}

VideoLayout MakeLayout(AVPixelFormat format, int width, int height) {
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(format);
    VideoLayout layout;
    layout.format = format;
    layout.width = width;
    layout.height = height;
    layout.chromaWidth = AV_CEIL_RSHIFT(width, desc->log2_chroma_w);
    layout.chromaHeight = AV_CEIL_RSHIFT(height, desc->log2_chroma_h);
    layout.planes = av_pix_fmt_count_planes(format);
    layout.depth = desc->comp[0].depth;
    layout.bytesPerSample = layout.depth > 8 ? 2 : 1;
    if (layout.bytesPerSample == 2) {
        // A 16-bit texture samples as value / 65535. 10-bit video stored in the low bits
        // (yuv420p10) needs 65535 / 1023; stored in the high bits (P010: shift 6), about 1.
        layout.scale = 65535.0 / (static_cast<double>((1 << layout.depth) - 1) * (1 << desc->comp[0].shift));
    }
    layout.size = static_cast<size_t>(av_image_get_buffer_size(format, width, height, 1));
    return layout;
}

// The YUV matrix the picture was made with; unknown: as most players guess, by its height.
const char* MatrixName(AVColorSpace space, int height) {
    switch (space) {
        case AVCOL_SPC_BT709:
            return "709";
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:
            return "2020";
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
        case AVCOL_SPC_SMPTE240M:
        case AVCOL_SPC_FCC:
            return "601";
        default:
            return height >= 720 ? "709" : "601";
    }
}

std::vector<AVHWDeviceType> HardwareTypes(const std::string& hwdec) {
    if (hwdec.empty() || hwdec == "no" || hwdec == "off") return {};
    if (hwdec == "auto") {
        // In the order they are tried for each file. D3D11VA first: its pictures are drawn
        // natively, as they are. CUDA (NVIDIA's NVDEC) and Vulkan decode more (HEVC 12-bit and
        // 4:4:4, MPEG-4 Part 2, MJPEG; ProRes and FFV1 by Vulkan's compute decoders); their
        // pictures are copied from the GPU for the page.
#if defined(_WIN32)
        return {AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_VULKAN, AV_HWDEVICE_TYPE_DXVA2};
#elif defined(__APPLE__)
        return {AV_HWDEVICE_TYPE_VIDEOTOOLBOX};
#else
        return {AV_HWDEVICE_TYPE_VAAPI, AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_VULKAN};
#endif
    }
    const AVHWDeviceType type = av_hwdevice_find_type_by_name(hwdec.c_str());
    if (type == AV_HWDEVICE_TYPE_NONE) {
        std::fprintf(stderr, "KAAPlay: unknown hardware decoder \"%s\"; decoding in software\n", hwdec.c_str());
        return {};
    }
    return {type};
}

// One picture of a bitmap subtitle (PGS, DVB, DVD): its rectangles as palette indices, a palette
// each, on a canvas of the subtitle stream's size. No rectangles: it clears what was shown.
struct BitmapSubtitle {
    struct Rect {
        int x = 0, y = 0, w = 0, h = 0;
        std::vector<uint8_t> indices;  // w × h
        std::vector<uint8_t> palette;  // 256 × RGBA
    };
    uint64_t id = 0;
    double start = 0;
    double end = kUnknownEnd;
    int canvasWidth = 0;
    int canvasHeight = 0;
    std::vector<Rect> rects;
    size_t bytes() const {
        size_t n = sizeof(*this);
        for (const Rect& r : rects) n += r.indices.size() + r.palette.size();
        return n;
    }
};

// A converted picture kept for frame stepping: its slot bytes and meta (without serial or subtitle).
struct CachedPicture {
    double pts = 0;
    std::vector<uint8_t> bytes;
    json meta;
};

}  // namespace

struct Player::PendingStep {
    uint64_t session = 0;
    int serial = 0;
    CachedPicture picture;
};

// --- Session: one open file and its threads -------------------------------------------------

struct Player::Session {
    struct Track {
        int index = -1;
        AVStream* stream = nullptr;
        AVCodecContext* codec = nullptr;
        double timeBase = 0;
        PacketQueue queue;
        std::thread thread;
    };
    // Where a serial's playback starts: decoders drop what comes before an exact seek's target
    // (a step's seek keeps them, converted, in the step cache).
    struct SeekPoint {
        int serial = 0;
        double target = 0;
        bool exact = false;
        bool step = false;
    };

    Player& player;
    const uint64_t id;
    const OpenRequest request;
    const int sampleRate;
    const bool norm16;
    const std::string hwdec;
    NativeVideo* const native;  // drawing natively where the decoder hands GPU pictures (or null)

    std::atomic<bool> abort{false};
    std::atomic<int> serial;            // the latest one asked for; anything older is stale
    std::atomic<bool> parked{false};    // showing a picture from the step cache: nothing read or decoded
    std::atomic<double> speed{1};
    std::atomic<bool> hidden{false};

    std::mutex controlMutex;  // seek requests, UI thread -> demux thread
    std::condition_variable control;
    bool seekPending = false;
    double seekTarget = 0;
    bool seekExact = false;
    bool seekStep = false;
    int seekSerial = 0;

    std::mutex seekPointMutex;
    SeekPoint seekPoint;

    // The page's clock, for the video thread while hidden.
    std::mutex clockMutex;
    double clockPts = NAN;
    double clockRate = 1;
    bool clockMoving = false;
    SteadyClock::time_point clockAt;
    // When its reports came (any serial), and when they came again after a gap: the page frozen.
    SteadyClock::time_point reportAt{};
    SteadyClock::time_point stallEndedAt{};

    AVFormatContext* format = nullptr;
    double startTime = 0;
    double duration = 0;
    Track video;
    Track audio;
    Track subtitle;  // decoded on the demux thread
    bool bitmapSubtitles = false;
    int subtitleCanvasWidth = 0;
    int subtitleCanvasHeight = 0;
    size_t subtitleRoom = 0;  // bytes each video slot keeps after the picture for a bitmap subtitle

    // Video
    AVBufferRef* hwDevice = nullptr;
    AVPixelFormat hwFormat = AV_PIX_FMT_NONE;
    std::string hwName;
    // The packets read to try the GPU decoders on (choosing one), played again first.
    std::deque<AVPacket*> replay;
    VideoLayout layout;
    double frameDuration = 1.0 / 25;
    AVFrame* transferred = nullptr;  // a hardware picture copied to memory
    SwsContext* sws = nullptr;
    double lastVideoPts = 0;
    std::atomic<double> videoPosition{0};  // lastVideoPts, for the demux thread
    int subtitleSerial = -1;          // the serial the last subtitle went out with
    uint64_t sentSubtitle = 0;        // and its id (0: none shown)
    std::atomic<uint64_t> hiddenDropped{0};
    std::atomic<uint64_t> lateDropped{0};
    std::atomic<uint64_t> hwFrames{0};  // pictures decoded by the GPU, and in software
    std::atomic<uint64_t> swFrames{0};
    std::atomic<SteadyClock::rep> behindUntil{0};  // decoding only reference pictures until then

    // Audio
    SwrContext* swr = nullptr;
    AVChannelLayout swrLayout{};
    int swrFormat = -1;
    int swrRate = 0;
    double nextAudioPts = NAN;
    std::vector<float> resampled;
    std::vector<float> stretched;
    Tempo tempo;
    double audioRate = 1;

    // Subtitles
    std::mutex subtitleMutex;
    std::map<int64_t, BitmapSubtitle> bitmaps;  // by start, in ms
    size_t bitmapBytes = 0;
    std::set<std::pair<int64_t, size_t>> textsSent;
    uint64_t nextSubtitleId = 1;

    // Frame stepping
    std::mutex cacheMutex;
    std::deque<CachedPicture> stepCache;  // by pts
    size_t stepCacheBytes = 0;

    std::mutex eofMutex;
    int videoEof = -1;
    int audioEof = -1;

    json info;
    std::thread demuxThread;

    Session(Player& owner, uint64_t sessionId, OpenRequest what, int firstSerial)
        : player(owner),
          id(sessionId),
          request(std::move(what)),
          sampleRate(owner.sampleRate_),
          norm16(owner.norm16_),
          hwdec(owner.options_.hwdec),
          native(owner.useNative_ && owner.native_ && owner.native_->available() ? owner.native_.get() : nullptr),
          serial(firstSerial) {
        speed = owner.speed_;
        seekPoint = {firstSerial, 0, false, false};
        if (request.start > 0) {  // opened part-way (another track chosen): an exact seek first
            seekPending = true;
            seekTarget = request.start;
            seekExact = true;
            seekSerial = firstSerial;
            seekPoint = {firstSerial, request.start, true, false};
        }
    }

    ~Session() {
        stop();
        avcodec_free_context(&video.codec);
        avcodec_free_context(&audio.codec);
        avcodec_free_context(&subtitle.codec);
        avformat_close_input(&format);
        av_buffer_unref(&hwDevice);
        dropReplay();
        av_frame_free(&transferred);
        sws_freeContext(sws);
        swr_free(&swr);
        av_channel_layout_uninit(&swrLayout);
    }

    void start() {
        demuxThread = std::thread([this] { run(); });
    }

    void wakeAll() {
        {
            std::lock_guard<std::mutex> lock(controlMutex);
            control.notify_all();
        }
        player.videoPool_.wake();
        player.audioPool_.wake();
    }

    void stop() {
        abort = true;
        video.queue.abort();
        audio.queue.abort();
        wakeAll();
        if (demuxThread.joinable()) demuxThread.join();
        if (video.thread.joinable()) video.thread.join();
        if (audio.thread.joinable()) audio.thread.join();
    }

    void requestSeek(double target, bool exact, int newSerial, bool step = false) {
        serial = newSerial;  // the decoders drop what they hold at once
        forgetClock();
        {
            std::lock_guard<std::mutex> lock(controlMutex);
            parked = false;
            seekPending = true;
            seekTarget = std::max(0.0, target);
            seekExact = exact;
            seekStep = step;
            seekSerial = newSerial;
            control.notify_all();
        }
        player.videoPool_.wake();
        player.audioPool_.wake();
    }

    // A picture from the step cache is shown: reading and decoding wait for the next seek.
    void park(int newSerial) {
        serial = newSerial;
        forgetClock();
        parked = true;
        wakeAll();
    }

    bool cancelled(int frameSerial) const { return abort || serial != frameSerial; }

    // A new serial: the page's clock is unknown again until it reports for that serial, and being
    // behind (from another speed, say) is over: every picture is decoded again.
    void forgetClock() {
        std::lock_guard<std::mutex> lock(clockMutex);
        clockPts = NAN;
        behindUntil = 0;
    }

    void setClock(double pts, double rate, bool moving, int clockSerial) {
        std::lock_guard<std::mutex> lock(clockMutex);
        const auto now = SteadyClock::now();
        if (reportAt != SteadyClock::time_point{} && now - reportAt > kPageStallGap) stallEndedAt = now;
        reportAt = now;
        if (clockSerial != serial) return;  // a report from before the latest seek
        clockPts = pts;
        clockRate = rate;
        clockMoving = moving;
        clockAt = SteadyClock::now();
    }

    // The page is frozen (its reports, every 0.25 s, overdue) or was until a moment ago. macOS
    // suspends it while the window goes into or out of full screen (~0.6 s): it holds every video
    // slot meanwhile, so decoding waits, and what comes next is late. That is no sign of decoding
    // too slowly: those pictures are dropped, but nothing starts catching up.
    bool pageStalled() {
        std::lock_guard<std::mutex> lock(clockMutex);
        if (reportAt == SteadyClock::time_point{}) return false;
        const auto now = SteadyClock::now();
        return now - reportAt > kPageStallGap || now - stallEndedAt < kPageStallGrace;
    }

    double clockNow() {
        std::lock_guard<std::mutex> lock(clockMutex);
        if (std::isnan(clockPts) || !clockMoving) return clockPts;
        return clockPts + std::chrono::duration<double>(SteadyClock::now() - clockAt).count() * clockRate;
    }

    // Hands a filled slot to the UI thread, which publishes it if it is still wanted by then.
    void publish(SlotPool* pool, const SlotPool::Slot& slot, uint64_t generation, size_t size, json meta,
                 int frameSerial) {
        Player* owner = &player;
        const uint64_t sessionId = id;
        player.app_.post([owner, pool, slot, generation, size, meta = std::move(meta), sessionId, frameSerial] {
            const Session* current = owner->session_.get();
            if (!current || current->id != sessionId || current->serial != frameSerial) {
                pool->giveBack(slot, generation);
                return;
            }
            pool->publish(slot, generation, size, meta);  // false: uniapi freed the slot itself
        });
    }

    void emitIfCurrent(const char* event, json data) {
        Player* owner = &player;
        const uint64_t sessionId = id;
        player.app_.post([owner, sessionId, event, data = std::move(data)] {
            if (owner->session_ && owner->session_->id == sessionId) owner->app_.emit(event, data);
        });
    }

    // --- Opening (demux thread) ---

    static int Interrupt(void* opaque) { return static_cast<Session*>(opaque)->abort ? 1 : 0; }

    static AVPixelFormat GetFormat(AVCodecContext* codec, const AVPixelFormat* formats) {
        const auto* self = static_cast<const Session*>(codec->opaque);
        for (const AVPixelFormat* f = formats; *f != AV_PIX_FMT_NONE; ++f) {
            if (*f == self->hwFormat) return *f;
        }
        // The hardware can't do this stream (profile, size): the first software format.
        for (const AVPixelFormat* f = formats; *f != AV_PIX_FMT_NONE; ++f) {
            const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(*f);
            if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL)) return *f;
        }
        return AV_PIX_FMT_NONE;
    }

    // --- Choosing the GPU decoder (demux thread, opening) ---
    //
    // Which GPU path decodes a file depends on the GPU, its driver and the stream itself (codec,
    // profile, bit depth, chroma), and a decoder only says so when it decodes. So each candidate,
    // a decoder on one of HardwareTypes()'s devices in their order, is tried on the file's first
    // packets (from a keyframe), which are kept and played again; the first that gives GPU
    // pictures decodes the file. None: software. AV1's hardware decoder is FFmpeg's own "av1"
    // (the default, dav1d, is software only).

    struct HardwareChoice {
        const AVCodec* decoder = nullptr;
        AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;
        AVPixelFormat format = AV_PIX_FMT_NONE;
    };

    static AVPixelFormat HardwareConfig(const AVCodec* decoder, AVHWDeviceType type) {
        for (int i = 0;; ++i) {
            const AVCodecHWConfig* config = avcodec_get_hw_config(decoder, i);
            if (!config) return AV_PIX_FMT_NONE;
            if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && config->device_type == type) {
                return config->pix_fmt;
            }
        }
    }

    // GPU decoders slower than the CPU's: FFV1 on Vulkan (FFmpeg's compute decoder: 0.8x real time
    // at 1080p on an RTX 4070 Ti SUPER, where the CPU does 25x).
    static bool SlowerOnGpu(AVCodecID codec, AVHWDeviceType type) {
        return codec == AV_CODEC_ID_FFV1 && type == AV_HWDEVICE_TYPE_VULKAN;
    }

    // While trying: the GPU's format or nothing (no quiet fall back to software). Offered formats
    // without it, the GPU can't: the trial ends there (H.264's decoder would ask again at every
    // packet, ~100 ms in all).
    struct Trial {
        AVPixelFormat format = AV_PIX_FMT_NONE;
        bool refused = false;
    };
    static AVPixelFormat TrialFormat(AVCodecContext* codec, const AVPixelFormat* formats) {
        auto* trial = static_cast<Trial*>(codec->opaque);
        for (const AVPixelFormat* f = formats; *f != AV_PIX_FMT_NONE; ++f) {
            if (*f == trial->format) return *f;
        }
        trial->refused = true;
        return AV_PIX_FMT_NONE;
    }

    void dropReplay() {
        for (AVPacket*& p : replay) av_packet_free(&p);
        replay.clear();
    }

    // Reads the file's first packets into `replay`: up to 24 of the video's from its first
    // keyframe (enough for a decoder to give a picture), within 64 MB.
    void readTrialPackets(int videoIndex) {
        int videoPackets = 0;
        size_t bytes = 0;
        bool keyframe = false;
        while (!abort && videoPackets < 24 && bytes < (64u << 20) && replay.size() < 4000) {
            AVPacket* packet = av_packet_alloc();
            if (!packet || av_read_frame(format, packet) < 0) {
                av_packet_free(&packet);
                break;
            }
            if (packet->stream_index == videoIndex) {
                keyframe = keyframe || (packet->flags & AV_PKT_FLAG_KEY);
                if (keyframe) ++videoPackets;
            }
            bytes += packet->size;
            replay.push_back(packet);
        }
    }

    // Whether `choice` decodes a picture of the trial packets on the GPU.
    bool tryHardware(const AVStream* stream, const HardwareChoice& choice, AVBufferRef* device) {
        AVCodecContext* codec = avcodec_alloc_context3(choice.decoder);
        if (!codec || avcodec_parameters_to_context(codec, stream->codecpar) < 0) {
            avcodec_free_context(&codec);
            return false;
        }
        codec->pkt_timebase = stream->time_base;
        codec->thread_count = 1;
        codec->hw_device_ctx = av_buffer_ref(device);
        Trial trial{choice.format};
        codec->opaque = &trial;
        codec->get_format = TrialFormat;
        const int quiet = av_log_get_level();
        av_log_set_level(AV_LOG_QUIET);  // (a decoder that can't says so loudly)
        bool decoded = false;
        if (avcodec_open2(codec, choice.decoder, nullptr) >= 0) {
            AVFrame* frame = av_frame_alloc();
            bool keyframe = false;
            auto take = [&] {
                while (!decoded && avcodec_receive_frame(codec, frame) >= 0) {
                    decoded = frame->format == choice.format;
                    av_frame_unref(frame);
                }
            };
            for (AVPacket* packet : replay) {
                if (decoded || trial.refused || abort) break;
                if (packet->stream_index != stream->index) continue;
                keyframe = keyframe || (packet->flags & AV_PKT_FLAG_KEY);
                if (!keyframe) continue;
                if (avcodec_send_packet(codec, packet) < 0 && avcodec_send_packet(codec, packet) < 0) break;
                take();
            }
            if (!decoded && !trial.refused && avcodec_send_packet(codec, nullptr) >= 0) take();  // what it still holds
            av_frame_free(&frame);
        }
        av_log_set_level(quiet);
        avcodec_free_context(&codec);
        return decoded;
    }

    // The decoder and GPU device for the video (`decoder` its software decoder): sets hwDevice,
    // hwFormat, hwName. Returns the decoder to open.
    const AVCodec* chooseHardware(const AVStream* stream, const AVCodec* decoder) {
        const std::vector<AVHWDeviceType> types = HardwareTypes(hwdec);
        if (types.empty()) return decoder;
        const AVCodec* gpuDecoder = decoder;
        if (stream->codecpar->codec_id == AV_CODEC_ID_AV1) {
            if (const AVCodec* own = avcodec_find_decoder_by_name("av1")) gpuDecoder = own;
        }
        readTrialPackets(stream->index);
        for (AVHWDeviceType type : types) {
            const HardwareChoice choice{gpuDecoder, type, HardwareConfig(gpuDecoder, type)};
            if (choice.format == AV_PIX_FMT_NONE) continue;  // FFmpeg has no such decoder
            if (SlowerOnGpu(stream->codecpar->codec_id, type)) continue;
            // DXVA2 decodes what D3D11VA does (the same decoders): only where there is no D3D11VA.
            if (type == AV_HWDEVICE_TYPE_DXVA2 && player.hardwareDevice(AV_HWDEVICE_TYPE_D3D11VA)) continue;
            AVBufferRef* device = player.hardwareDevice(type);
            if (!device || !tryHardware(stream, choice, device)) continue;
            hwDevice = av_buffer_ref(device);
            hwFormat = choice.format;
            hwName = av_hwdevice_get_type_name(type);
            return gpuDecoder;
        }
        return decoder;  // in software
    }

    void setUpHardware(AVCodecContext* codec) {
        codec->hw_device_ctx = av_buffer_ref(hwDevice);
        codec->opaque = this;
        codec->get_format = GetFormat;
        // The native output's pictures: a few more surfaces, held until they are shown.
        if (native && native->device() && hwDevice->data == native->device()->data) codec->extra_hw_frames = 10;
    }

    bool openTrack(Track& track, int index, std::string& error) {
        AVStream* stream = format->streams[index];
        const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!decoder) {
            error = std::string("no decoder for ") + avcodec_get_name(stream->codecpar->codec_id);
            return false;
        }
        if (decoder->type == AVMEDIA_TYPE_VIDEO) decoder = chooseHardware(stream, decoder);
        AVCodecContext* codec = avcodec_alloc_context3(decoder);
        if (!codec || avcodec_parameters_to_context(codec, stream->codecpar) < 0) {
            avcodec_free_context(&codec);
            error = "out of memory";
            return false;
        }
        codec->pkt_timebase = stream->time_base;
        codec->thread_count = 0;  // as many as the machine has
        if (decoder->type == AVMEDIA_TYPE_VIDEO && hwDevice) setUpHardware(codec);
        const int result = avcodec_open2(codec, decoder, nullptr);
        if (result < 0) {
            avcodec_free_context(&codec);
            error = std::string("can't open the ") + decoder->name + " decoder: " + AvError(result);
            return false;
        }
        track.index = index;
        track.stream = stream;
        track.codec = codec;
        track.timeBase = av_q2d(stream->time_base);
        return true;
    }

    // The file's audio and subtitle tracks, for the page's menu.
    json describeTracks() const {
        json audioTracks = json::array();
        json subtitleTracks = json::array();
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            const AVStream* st = format->streams[i];
            const AVCodecParameters* par = st->codecpar;
            json track = {{"index", i},
                          {"codec", avcodec_get_name(par->codec_id)},
                          {"language", Tag(st, "language")},
                          {"title", Tag(st, "title")},
                          {"default", (st->disposition & AV_DISPOSITION_DEFAULT) != 0}};
            if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
                track["channels"] = par->ch_layout.nb_channels;
                audioTracks.push_back(track);
            } else if (par->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                const AVCodecDescriptor* desc = avcodec_descriptor_get(par->codec_id);
                track["bitmap"] = desc && (desc->props & AV_CODEC_PROP_BITMAP_SUB);
                track["forced"] = (st->disposition & AV_DISPOSITION_FORCED) != 0;
                subtitleTracks.push_back(track);
            }
        }
        return {{"audio", audioTracks}, {"subtitles", subtitleTracks}};
    }

    int chooseSubtitle() const {
        if (request.subtitleStream == -2) return -1;
        if (request.subtitleStream >= 0) {
            return request.subtitleStream < static_cast<int>(format->nb_streams) &&
                           format->streams[request.subtitleStream]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE
                       ? request.subtitleStream
                       : -1;
        }
        for (unsigned i = 0; i < format->nb_streams; ++i) {  // one the file marks default or forced
            const AVStream* st = format->streams[i];
            if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE &&
                (st->disposition & (AV_DISPOSITION_DEFAULT | AV_DISPOSITION_FORCED))) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool open(std::string& error) {
        format = avformat_alloc_context();
        if (!format) {
            error = "out of memory";
            return false;
        }
        format->interrupt_callback.callback = &Session::Interrupt;
        format->interrupt_callback.opaque = this;
        int result = avformat_open_input(&format, request.path.c_str(), nullptr, nullptr);
        if (result < 0) {  // avformat_open_input freed the context
            error = AvError(result);
            return false;
        }
        result = avformat_find_stream_info(format, nullptr);
        if (result < 0) {
            error = "can't read the file's streams: " + AvError(result);
            return false;
        }
        startTime = format->start_time != AV_NOPTS_VALUE ? format->start_time / static_cast<double>(AV_TIME_BASE) : 0;
        duration = format->duration != AV_NOPTS_VALUE ? format->duration / static_cast<double>(AV_TIME_BASE) : 0;

        int videoIndex = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (videoIndex >= 0 && (format->streams[videoIndex]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            videoIndex = -1;  // cover art, not video
        }
        int audioIndex = -1;
        if (request.audioStream >= 0 && request.audioStream < static_cast<int>(format->nb_streams) &&
            format->streams[request.audioStream]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audioIndex = request.audioStream;
        } else if (request.audioStream != -2) {
            audioIndex = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, videoIndex, nullptr, 0);
        }
        if (videoIndex < 0 && audioIndex < 0) {
            error = "the file has no video or audio";
            return false;
        }

        std::string trackError;
        json videoInfo = nullptr;
        json audioInfo = nullptr;
        if (videoIndex >= 0) {
            if (openTrack(video, videoIndex, trackError)) {
                videoInfo = describeVideo();
                if (!videoInfo.is_object()) {
                    avcodec_free_context(&video.codec);
                    trackError = "the video has no size";
                }
            }
            if (!video.codec) {
                if (audioIndex < 0) {
                    error = trackError;
                    return false;
                }
                std::fprintf(stderr, "KAAPlay: video skipped: %s\n", trackError.c_str());
            }
        }
        if (audioIndex >= 0) {
            if (openTrack(audio, audioIndex, trackError)) {
                audioInfo = {{"codec", audio.codec->codec->name},
                             {"sampleRate", audio.codec->sample_rate},
                             {"channels", audio.codec->ch_layout.nb_channels},
                             {"outputRate", sampleRate}};
            } else if (!video.codec) {
                error = trackError;
                return false;
            } else {
                std::fprintf(stderr, "KAAPlay: audio skipped: %s\n", trackError.c_str());
            }
        }
        json subtitleInfo = nullptr;
        const int subtitleIndex = chooseSubtitle();
        if (subtitleIndex >= 0) {
            if (openTrack(subtitle, subtitleIndex, trackError)) {
                const AVCodecDescriptor* desc = avcodec_descriptor_get(subtitle.codec->codec_id);
                bitmapSubtitles = desc && (desc->props & AV_CODEC_PROP_BITMAP_SUB);
                if (bitmapSubtitles && !video.codec) {
                    avcodec_free_context(&subtitle.codec);  // a bitmap subtitle travels with the pictures
                } else {
                    subtitleCanvasWidth = subtitle.codec->width > 0 ? subtitle.codec->width : layout.width;
                    subtitleCanvasHeight = subtitle.codec->height > 0 ? subtitle.codec->height : layout.height;
                    if (bitmapSubtitles) {
                        subtitleRoom = static_cast<size_t>(subtitleCanvasWidth) * subtitleCanvasHeight +
                                       kMaxSubtitleRects * 1024 + 16;
                    }
                    subtitleInfo = {{"codec", subtitle.codec->codec->name}, {"bitmap", bitmapSubtitles}};
                }
            } else {
                std::fprintf(stderr, "KAAPlay: subtitles skipped: %s\n", trackError.c_str());
            }
        }
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            const int index = static_cast<int>(i);
            if (index != video.index && index != audio.index && index != subtitle.index) {
                format->streams[i]->discard = AVDISCARD_ALL;
            }
        }

        info = {{"s", serial.load()},
                {"token", id},
                {"path", request.path},
                {"name", FileName(request.path)},
                {"start", request.start},
                {"duration", duration},
                {"frameDuration", video.codec ? frameDuration : 0.0},
                {"seekable", format->pb ? (format->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 : false},
                {"container", format->iformat->long_name ? format->iformat->long_name : format->iformat->name},
                {"video", videoInfo},
                {"audio", audioInfo},
                {"subtitle", subtitleInfo},
                {"tracks", describeTracks()},
                {"audioTrack", audio.codec ? audio.index : -1},
                {"subtitleTrack", subtitle.codec ? subtitle.index : -1}};
        return true;
    }

    // Picks the format the page gets the pictures in; null if the video has no size.
    json describeVideo() {
        const AVCodecParameters* par = video.stream->codecpar;
        if (par->width <= 0 || par->height <= 0) return nullptr;
        const auto source = static_cast<AVPixelFormat>(par->format);
        const AVPixFmtDescriptor* desc = source != AV_PIX_FMT_NONE ? av_pix_fmt_desc_get(source) : nullptr;
        const int depth = desc ? desc->comp[0].depth : 8;
        AVPixelFormat output;
        // 4:2:0 up to 10 bits from the GPU: as it hands it back (NV12, P010). Anything else (4:4:4,
        // 4:2:2, 12-bit, whatever the GPU gives) as the same stream decoded in software.
        const bool gpu420 = desc && desc->log2_chroma_w == 1 && desc->log2_chroma_h == 1 && depth <= 10;
        if (hwDevice && gpu420) {
            output = depth > 8 && norm16 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;
        } else if (source != AV_PIX_FMT_NONE && DrawsDirectly(source, norm16)) {
            output = source;
        } else {
            output = depth > 8 && norm16 ? AV_PIX_FMT_YUV420P16LE : AV_PIX_FMT_YUV420P;
        }
        layout = MakeLayout(output, par->width, par->height);
        const AVRational rate = av_guess_frame_rate(format, video.stream, nullptr);
        if (rate.num > 0 && rate.den > 0) frameDuration = av_q2d(av_inv_q(rate));
        return {{"codec", video.codec->codec->name},
                {"width", par->width},
                {"height", par->height},
                {"fps", 1.0 / frameDuration},
                {"pixelFormat", desc ? desc->name : "unknown"},
                {"outputFormat", av_get_pix_fmt_name(output)},
                {"hardware", hwName}};
    }

    // --- The demux thread ---

    bool queuesFull() const {
        if (video.queue.bytes() + audio.queue.bytes() > kMaxQueueBytes) return true;
        const bool videoEnough = !video.codec || video.queue.enough(video.timeBase);
        const bool audioEnough = !audio.codec || audio.queue.enough(audio.timeBase);
        return videoEnough && audioEnough;
    }

    void run() {
        std::string error;
        if (!open(error)) {
            if (!abort) {
                Player* owner = &player;
                const uint64_t sessionId = id;
                player.app_.post([owner, sessionId, error] { owner->sessionFailed(sessionId, error); });
            }
            return;
        }
        if (abort) return;
        if (video.codec) video.thread = std::thread([this] { decodeLoop(video, true); });
        if (audio.codec) audio.thread = std::thread([this] { decodeLoop(audio, false); });
        Player* owner = &player;
        const uint64_t sessionId = id;
        player.app_.post([owner, sessionId] { owner->sessionReady(sessionId); });
        demuxLoop();
    }

    void demuxLoop() {
        AVPacket* packet = av_packet_alloc();
        int current = serial;
        bool atEnd = false;
        while (!abort) {
            std::unique_lock<std::mutex> lock(controlMutex);
            if (seekPending) {
                seekPending = false;
                const SeekPoint point{seekSerial, seekTarget, seekExact, seekStep};
                lock.unlock();
                if (subtitle.codec && point.exact) prerollSubtitles(point.target, packet);
                const auto ts = static_cast<int64_t>((point.target + startTime) * AV_TIME_BASE);
                // The keyframe at or before the target; failing that, any near it.
                int result = avformat_seek_file(format, -1, INT64_MIN, ts, ts, 0);
                if (result < 0) result = avformat_seek_file(format, -1, INT64_MIN, ts, INT64_MAX, 0);
                if (result < 0) {
                    std::fprintf(stderr, "KAAPlay: seek to %.3f failed: %s\n", point.target, AvError(result).c_str());
                }
                video.queue.flush();
                audio.queue.flush();
                dropReplay();
                if (subtitle.codec) avcodec_flush_buffers(subtitle.codec);
                {
                    std::lock_guard<std::mutex> pointLock(seekPointMutex);
                    seekPoint = point;
                }
                current = point.serial;
                atEnd = false;
                continue;
            }
            if (atEnd || parked || queuesFull()) {
                control.wait_for(lock, 10ms, [&] { return abort || seekPending; });
                continue;
            }
            lock.unlock();

            int result = 0;
            if (!replay.empty()) {  // the packets read to choose the decoder, first
                av_packet_move_ref(packet, replay.front());
                av_packet_free(&replay.front());
                replay.pop_front();
            } else {
                result = av_read_frame(format, packet);
            }
            if (result < 0) {
                if (abort) break;
                if (result == AVERROR(EAGAIN)) {
                    std::this_thread::sleep_for(5ms);
                    continue;
                }
                // The end, or an error that won't go away: let the decoders finish what they have.
                if (result != AVERROR_EOF) std::fprintf(stderr, "KAAPlay: read error: %s\n", AvError(result).c_str());
                if (video.codec) video.queue.put(nullptr, current, true);
                if (audio.codec) audio.queue.put(nullptr, current, true);
                atEnd = true;
                continue;
            }
            if (packet->stream_index == subtitle.index && subtitle.codec) {
                decodeSubtitle(packet);
                av_packet_unref(packet);
                continue;
            }
            Track* track = packet->stream_index == video.index && video.codec   ? &video
                           : packet->stream_index == audio.index && audio.codec ? &audio
                                                                                : nullptr;
            if (!track) {
                av_packet_unref(packet);
                continue;
            }
            AVPacket* queued = av_packet_alloc();
            av_packet_move_ref(queued, packet);
            track->queue.put(queued, current, false);
        }
        av_packet_free(&packet);
    }

    // --- Subtitles (demux thread) ---

    // A seek lands on the keyframe before its target, and a subtitle that began earlier (and still
    // shows) is further back in the file: read the subtitles of up to kSubtitlePreroll seconds
    // before the target first, nothing else, then seek for real. Only for exact seeks: dragging
    // the seek bar stays fast (its exact seek, when let go, does it).
    static constexpr double kSubtitlePreroll = 10.0;

    void prerollSubtitles(double target, AVPacket* packet) {
        if (target <= 0) return;
        const double from = std::max(0.0, target - kSubtitlePreroll);
        const auto ts = static_cast<int64_t>((from + startTime) * AV_TIME_BASE);
        if (avformat_seek_file(format, -1, INT64_MIN, ts, ts, 0) < 0) return;
        avcodec_flush_buffers(subtitle.codec);
        while (!abort) {
            {
                std::lock_guard<std::mutex> lock(controlMutex);
                if (seekPending) return;  // another seek came: that one counts
            }
            if (av_read_frame(format, packet) < 0) return;
            const AVStream* st = format->streams[packet->stream_index];
            const int64_t when = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            const double seconds = when != AV_NOPTS_VALUE ? when * av_q2d(st->time_base) - startTime : from;
            if (packet->stream_index == subtitle.index) decodeSubtitle(packet);
            av_packet_unref(packet);
            if (seconds >= target) return;
        }
    }

    void decodeSubtitle(AVPacket* packet) {
        AVSubtitle sub{};
        int got = 0;
        if (avcodec_decode_subtitle2(subtitle.codec, &sub, &got, packet) < 0 || !got) return;
        double base = NAN;
        if (sub.pts != AV_NOPTS_VALUE) {
            base = sub.pts / static_cast<double>(AV_TIME_BASE) - startTime;
        } else if (packet->pts != AV_NOPTS_VALUE) {
            base = packet->pts * subtitle.timeBase - startTime;
        }
        if (!std::isnan(base)) {
            const double start = base + sub.start_display_time / 1000.0;
            double end = kUnknownEnd;
            if (sub.end_display_time > sub.start_display_time && sub.end_display_time < 0x7fffffffu) {
                end = base + sub.end_display_time / 1000.0;
            } else if (packet->duration > 0) {
                end = start + packet->duration * subtitle.timeBase;
            }
            if (bitmapSubtitles) {
                keepBitmap(sub, start, end);
            } else {
                sendText(sub, start, end);
            }
        }
        avsubtitle_free(&sub);
    }

    void keepBitmap(const AVSubtitle& sub, double start, double end) {
        const int64_t key = std::llround(start * 1000);
        std::lock_guard<std::mutex> lock(subtitleMutex);
        if (bitmaps.count(key)) return;  // read again after a seek
        BitmapSubtitle event;
        event.id = nextSubtitleId++;
        event.start = start;
        event.end = end;
        event.canvasWidth = subtitleCanvasWidth;
        event.canvasHeight = subtitleCanvasHeight;
        for (unsigned i = 0; i < sub.num_rects && static_cast<int>(event.rects.size()) < kMaxSubtitleRects; ++i) {
            const AVSubtitleRect* rect = sub.rects[i];
            if (rect->type != SUBTITLE_BITMAP || rect->w <= 0 || rect->h <= 0 || !rect->data[0] || !rect->data[1]) continue;
            BitmapSubtitle::Rect r;
            r.x = rect->x;
            r.y = rect->y;
            r.w = rect->w;
            r.h = rect->h;
            r.indices.resize(static_cast<size_t>(rect->w) * rect->h);
            for (int y = 0; y < rect->h; ++y) {
                std::memcpy(&r.indices[static_cast<size_t>(y) * rect->w], rect->data[0] + static_cast<size_t>(y) * rect->linesize[0], rect->w);
            }
            r.palette.assign(1024, 0);
            const auto* colors = reinterpret_cast<const uint32_t*>(rect->data[1]);
            for (int c = 0; c < std::min(rect->nb_colors, 256); ++c) {  // AARRGGBB to RGBA
                const uint32_t argb = colors[c];
                r.palette[c * 4 + 0] = static_cast<uint8_t>(argb >> 16);
                r.palette[c * 4 + 1] = static_cast<uint8_t>(argb >> 8);
                r.palette[c * 4 + 2] = static_cast<uint8_t>(argb);
                r.palette[c * 4 + 3] = static_cast<uint8_t>(argb >> 24);
            }
            event.rects.push_back(std::move(r));
        }
        bitmapBytes += event.bytes();
        bitmaps.emplace(key, std::move(event));
        // Too many kept: the ones furthest from where the pictures are go (read again if needed).
        while (bitmapBytes > kSubtitleBytes && bitmaps.size() > 1) {
            const double here = videoPosition;
            auto far = std::max_element(bitmaps.begin(), bitmaps.end(), [here](const auto& a, const auto& b) {
                return std::abs(a.second.start - here) < std::abs(b.second.start - here);
            });
            bitmapBytes -= far->second.bytes();
            bitmaps.erase(far);
        }
    }

    void sendText(const AVSubtitle& sub, double start, double end) {
        std::string text;
        for (unsigned i = 0; i < sub.num_rects; ++i) {
            const AVSubtitleRect* rect = sub.rects[i];
            std::string line = rect->ass ? AssText(rect->ass) : rect->text ? rect->text : "";
            if (line.empty()) continue;
            if (!text.empty()) text += '\n';
            text += line;
        }
        const int64_t key = std::llround(start * 1000);
        {
            std::lock_guard<std::mutex> lock(subtitleMutex);
            if (!textsSent.insert({key, std::hash<std::string>{}(text)}).second) return;  // sent before a seek
        }
        emitIfCurrent("subtitle", {{"token", id},
                                   {"key", std::to_string(key) + ":" + std::to_string(std::hash<std::string>{}(text) & 0xffffff)},
                                   {"start", start},
                                   {"end", std::isinf(end) ? json(nullptr) : json(end)},
                                   {"text", text}});
    }

    // The bitmap subtitle showing at `pts`, or none.
    const BitmapSubtitle* activeBitmap(double pts) const {
        auto it = bitmaps.upper_bound(std::llround(pts * 1000));
        if (it == bitmaps.begin()) return nullptr;
        --it;
        const BitmapSubtitle& event = it->second;
        if (event.rects.empty() || pts >= event.end) return nullptr;
        return &event;
    }

    // Writes the bitmap subtitle showing at `pts` after the picture in a slot (offset `used`),
    // and describes it in meta.sub (null: none). Returns the bytes the slot holds now.
    size_t packSubtitle(double pts, uint8_t* data, size_t capacity, size_t used, json& meta, uint64_t& shownId) {
        std::lock_guard<std::mutex> lock(subtitleMutex);
        const BitmapSubtitle* event = activeBitmap(pts);
        shownId = event ? event->id : 0;
        if (!event) {
            meta["sub"] = nullptr;
            return used;
        }
        size_t at = (used + 3) & ~size_t(3);
        json rects = json::array();
        for (const BitmapSubtitle::Rect& r : event->rects) {
            const size_t need = r.indices.size() + r.palette.size();
            if (at + need > capacity) break;
            std::memcpy(data + at, r.indices.data(), r.indices.size());
            std::memcpy(data + at + r.indices.size(), r.palette.data(), r.palette.size());
            rects.push_back({{"x", r.x}, {"y", r.y}, {"w", r.w}, {"h", r.h}, {"o", at}, {"p", at + r.indices.size()}});
            at += need;
        }
        meta["sub"] = {{"id", event->id}, {"cw", event->canvasWidth}, {"ch", event->canvasHeight}, {"rects", rects}};
        return at;
    }

    // --- The decoder threads ---

    void decodeLoop(Track& track, bool isVideo) {
        AVFrame* frame = av_frame_alloc();
        int current = -1;
        SeekPoint point;
        PacketQueue::Item item;
        while (track.queue.get(item)) {
            if (item.serial != current) {  // a seek: forget what the decoder holds
                avcodec_flush_buffers(track.codec);
                current = item.serial;
                {
                    std::lock_guard<std::mutex> lock(seekPointMutex);
                    point = seekPoint;
                }
                if (point.serial != current) point = {current, 0, false, false};
                if (!isVideo) resetAudio();
            }
            if (current == serial) {
                // Hidden, or falling behind (a picture came late within the last second): the
                // pictures nothing refers to aren't decoded at all.
                if (isVideo) {
                    const bool behind = SteadyClock::now().time_since_epoch().count() < behindUntil.load();
                    track.codec->skip_frame = hidden || behind ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;
                }
                for (int attempt = 0; attempt < 2; ++attempt) {
                    const int sent = avcodec_send_packet(track.codec, item.eof ? nullptr : item.packet);
                    if (receive(track, frame, current, point, isVideo)) {
                        reportEof(isVideo, current);
                        avcodec_flush_buffers(track.codec);  // ready to decode again after a seek
                        break;
                    }
                    if (sent != AVERROR(EAGAIN)) break;  // EAGAIN: the frames just taken made room
                }
            }
            av_packet_free(&item.packet);
        }
        av_frame_free(&frame);
    }

    // Takes every picture or sound the decoder has ready. True once it has given its last.
    bool receive(Track& track, AVFrame* frame, int frameSerial, const SeekPoint& point, bool isVideo) {
        for (;;) {
            const int result = avcodec_receive_frame(track.codec, frame);
            if (result == AVERROR_EOF) return true;
            if (result < 0) return false;  // EAGAIN: it needs more input; else a broken packet
            if (isVideo) {
                onPicture(frame, frameSerial, point);
            } else {
                onSound(frame, frameSerial, point);
            }
            av_frame_unref(frame);
            if (abort) return false;
        }
    }

    void reportEof(bool isVideo, int eofSerial) {
        std::lock_guard<std::mutex> lock(eofMutex);
        (isVideo ? videoEof : audioEof) = eofSerial;
        if ((video.codec && videoEof != eofSerial) || (audio.codec && audioEof != eofSerial)) return;
        Player* owner = &player;
        const uint64_t sessionId = id;
        // Posted after the last publish, so the page has every frame before it hears of the end.
        player.app_.post([owner, sessionId, eofSerial] {
            const Session* current = owner->session_.get();
            if (current && current->id == sessionId && current->serial == eofSerial) {
                owner->app_.emit("eof", {{"s", eofSerial}});
            }
        });
    }

    // --- Pictures (video thread) ---

    // While hidden, a decoded picture waits for its time (keeping the decoder level with the
    // sound) and is dropped: nothing is converted or sent.
    void waitForClock(double pts, int frameSerial) {
        while (hidden && !cancelled(frameSerial)) {
            const double now = clockNow();
            if (std::isnan(now) || now >= pts) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(static_cast<int>((pts - now) * 1000), 1, 20)));
        }
    }

    // Copies (or converts) a decoded picture into `data` in the session's layout. False on failure.
    bool convert(AVFrame* picture, uint8_t* data, size_t capacity, bool& converted) {
        const int w = layout.width;
        const int h = layout.height;
        converted = false;
        if (picture->format == layout.format && picture->width == w && picture->height == h) {
            return av_image_copy_to_buffer(data, static_cast<int>(capacity), picture->data, picture->linesize,
                                           layout.format, w, h, 1) >= 0;
        }
        sws = sws_getCachedContext(sws, picture->width, picture->height, static_cast<AVPixelFormat>(picture->format), w,
                                   h, layout.format, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) return false;
        uint8_t* planes[4];
        int lines[4];
        av_image_fill_arrays(planes, lines, data, layout.format, w, h, 1);
        sws_scale(sws, picture->data, picture->linesize, 0, picture->height, planes, lines);
        converted = true;
        return true;
    }

    json pictureMeta(const AVFrame* frame, const AVFrame* picture, double pts, bool converted, bool fromHardware) {
        const int w = layout.width;
        const int h = layout.height;
        // Converted from RGB, swscale writes BT.601 at limited range; from YUV it keeps the matrix.
        const bool rgbSource = converted && IsRgbFormat(picture->format);
        const char* matrix = rgbSource ? "601" : MatrixName(picture->colorspace, h);
        const bool fullRange = converted ? IsFullRangeFormat(layout.format)
                                         : picture->color_range == AVCOL_RANGE_JPEG || IsFullRangeFormat(picture->format);
        AVRational sar = av_guess_sample_aspect_ratio(format, video.stream, const_cast<AVFrame*>(frame));
        const double aspect = (sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.0) * w / h;
        return {{"pts", pts},
                {"w", w},
                {"h", h},
                {"cw", layout.chromaWidth},
                {"ch", layout.chromaHeight},
                {"planes", layout.planes},
                {"bps", layout.bytesPerSample},
                {"depth", layout.depth},
                {"scale", layout.scale},
                {"matrix", matrix},
                {"full", fullRange},
                {"aspect", aspect},
                {"hw", fromHardware},
                // HDR: the transfer ("pq", "hlg") and the peak in nits, for tone mapping
                {"trc", HdrTransfer(frame) ? json(HdrTransfer(frame)) : json(nullptr)},
                {"peak", HdrTransfer(frame) ? HdrPeak(frame) : 0.0f}};
    }

    void onPicture(AVFrame* frame, int frameSerial, const SeekPoint& point) {
        const int64_t ts = frame->best_effort_timestamp;
        const double pts = ts != AV_NOPTS_VALUE ? ts * video.timeBase - startTime : lastVideoPts + frameDuration;
        const double length = frame->duration > 0 ? frame->duration * video.timeBase : frameDuration;
        lastVideoPts = pts;
        videoPosition = pts;
        ++(hwFormat != AV_PIX_FMT_NONE && frame->format == hwFormat ? hwFrames : swFrames);
        const bool preRoll = point.exact && pts + length <= point.target + 0.001;
        // Before an exact seek's target: dropped, without copying it from the GPU first, unless
        // the seek is a step's, which keeps it for stepping back.
        if (preRoll && !point.step) return;
        if (hidden && !point.step) {
            waitForClock(pts, frameSerial);
            if (hidden) {
                ++hiddenDropped;
                return;
            }
        }
        // Behind (heavy video, a speed above 1×): a picture whose time has already passed by the
        // page's clock would only be skipped there; it isn't copied from the GPU or converted at
        // all, and only reference pictures are decoded for a second, so decoding catches up. Not
        // after the page froze (pageStalled): the decoder waited for it, it isn't slow. Caught up
        // (a picture kCaughtUp of the page's time ahead): every picture is decoded again at once.
        if (!point.step) {
            const double now = clockNow();
            if (!std::isnan(now) && pts + length < now - 0.02) {
                ++lateDropped;
                if (!pageStalled()) {
                    behindUntil = (SteadyClock::now() + std::chrono::seconds(1)).time_since_epoch().count();
                }
                return;
            }
            if (!std::isnan(now) && behindUntil.load() != 0 && pts - now > kCaughtUp * speed.load()) behindUntil = 0;
        }

        // Drawn natively: the GPU's picture is kept as it is, and the page gets only its id.
        if (native && !preRoll && !point.step && native->accepts(frame) && publishNative(frame, frameSerial, pts)) return;

        AVFrame* picture = frame;
        bool fromHardware = false;
        if (hwFormat != AV_PIX_FMT_NONE && frame->format == hwFormat) {
            if (!transferred) transferred = av_frame_alloc();
            av_frame_unref(transferred);
            const int result = av_hwframe_transfer_data(transferred, frame, 0);
            if (result < 0) {
                std::fprintf(stderr, "KAAPlay: can't copy a picture from the GPU: %s\n", AvError(result).c_str());
                return;
            }
            av_frame_copy_props(transferred, frame);
            picture = transferred;
            fromHardware = true;
        }

        if (preRoll) {  // a step's: into the step cache only
            CachedPicture cached;
            cached.pts = pts;
            cached.bytes.resize(layout.size);
            bool converted = false;
            if (!convert(picture, cached.bytes.data(), cached.bytes.size(), converted)) return;
            cached.meta = pictureMeta(frame, picture, pts, converted, fromHardware);
            keepForStepping(std::move(cached));
            return;
        }

        SlotPool& pool = player.videoPool_;
        SlotPool::Slot slot;
        uint64_t generation = 0;
        if (!pool.take(slot, generation, [&] { return cancelled(frameSerial); })) return;
        if (slot.capacity < layout.size) {
            pool.giveBack(slot, generation);
            return;
        }
        bool converted = false;
        if (!convert(picture, slot.data, slot.capacity, converted)) {
            pool.giveBack(slot, generation);
            return;
        }
        json meta = pictureMeta(frame, picture, pts, converted, fromHardware);
        if (point.step) {
            CachedPicture cached{pts, std::vector<uint8_t>(slot.data, slot.data + layout.size), meta};
            keepForStepping(std::move(cached));
        }
        meta["s"] = frameSerial;
        size_t size = layout.size;
        if (bitmapSubtitles) {
            // A subtitle goes out with the first picture it shows on (and again after each seek).
            uint64_t shown = 0;
            json subMeta;
            const size_t packed = packSubtitle(pts, slot.data, slot.capacity, size, subMeta, shown);
            if (frameSerial != subtitleSerial || shown != sentSubtitle) {
                meta["sub"] = subMeta["sub"];
                size = packed;
                subtitleSerial = frameSerial;
                sentSubtitle = shown;
            }
        }
        publish(&pool, slot, generation, size, std::move(meta), frameSerial);
    }

    // A picture for NativeVideo: a slot still goes to the page (its meta, the subtitle; holding it
    // is what keeps decoding from running ahead). False: it goes the copying way instead.
    bool publishNative(AVFrame* frame, int frameSerial, double pts) {
        SlotPool& pool = player.videoPool_;
        SlotPool::Slot slot;
        uint64_t generation = 0;
        if (!pool.take(slot, generation, [&] { return cancelled(frameSerial); })) return true;  // stale: dropped
        const uint64_t nativeId = native->keep(frame, frameSerial);
        if (!nativeId) {
            pool.giveBack(slot, generation);
            return false;
        }
        json meta = pictureMeta(frame, frame, pts, false, true);
        meta["native"] = nativeId;
        meta["s"] = frameSerial;
        size_t size = 0;
        if (bitmapSubtitles) {
            uint64_t shown = 0;
            json subMeta;
            const size_t packed = packSubtitle(pts, slot.data, slot.capacity, 0, subMeta, shown);
            if (frameSerial != subtitleSerial || shown != sentSubtitle) {
                meta["sub"] = subMeta["sub"];
                size = packed;
                subtitleSerial = frameSerial;
                sentSubtitle = shown;
            }
        }
        publish(&pool, slot, generation, size, std::move(meta), frameSerial);
        return true;
    }

    // --- The step cache ---

    void keepForStepping(CachedPicture picture) {
        std::lock_guard<std::mutex> lock(cacheMutex);
        auto at = std::lower_bound(stepCache.begin(), stepCache.end(), picture.pts,
                                   [](const CachedPicture& c, double pts) { return c.pts < pts - 1e-6; });
        if (at != stepCache.end() && std::abs(at->pts - picture.pts) < 1e-6) return;  // have it
        const double pts = picture.pts;
        stepCacheBytes += picture.bytes.size();
        stepCache.insert(at, std::move(picture));
        // Over budget: the pictures furthest from this one go.
        while ((stepCacheBytes > kStepCacheBytes || stepCache.size() > kStepCacheFrames) && stepCache.size() > 1) {
            auto& first = stepCache.front();
            auto& last = stepCache.back();
            if (std::abs(first.pts - pts) > std::abs(last.pts - pts)) {
                stepCacheBytes -= first.bytes.size();
                stepCache.pop_front();
            } else {
                stepCacheBytes -= last.bytes.size();
                stepCache.pop_back();
            }
        }
    }

    // The cached picture just after (+1) or before (-1) `from`, if the cache holds the pictures
    // on both sides of it with nothing between (so it is truly the next one).
    bool findCached(int direction, double from, CachedPicture& out) {
        std::lock_guard<std::mutex> lock(cacheMutex);
        auto here = std::find_if(stepCache.begin(), stepCache.end(),
                                 [from](const CachedPicture& c) { return std::abs(c.pts - from) < 0.002; });
        if (here == stepCache.end()) return false;
        if (direction < 0) {
            if (here == stepCache.begin()) return false;
            out = *std::prev(here);
        } else {
            auto next = std::next(here);
            if (next == stepCache.end()) return false;
            out = *next;
        }
        // Adjacent in the cache isn't enough: a gap (pictures never cached) means a seek.
        if (std::abs(out.pts - from) > frameDuration * 1.5) return false;
        return true;
    }

    // --- Sound (audio thread) ---

    void resetAudio() {
        swr_free(&swr);
        nextAudioPts = NAN;
        audioRate = speed;
        std::string error;
        if (std::abs(audioRate - 1) > 1e-6) {
            if (!tempo.setUp(audioRate, sampleRate, error)) {
                std::fprintf(stderr, "KAAPlay: %s\n", error.c_str());
                audioRate = 1;
            }
        }
    }

    // Writes stereo float samples into "audio" slots: chunks of at most a slot each.
    void emitSound(const float* samples, int frames, double pts, int frameSerial) {
        SlotPool& pool = player.audioPool_;
        while (frames > 0) {
            SlotPool::Slot slot;
            uint64_t generation = 0;
            if (!pool.take(slot, generation, [&] { return cancelled(frameSerial); })) return;
            const int capacity = static_cast<int>(slot.capacity / (2 * sizeof(float)));
            const int count = std::min(frames, capacity);
            std::memcpy(slot.data, samples, static_cast<size_t>(count) * 2 * sizeof(float));
            publish(&pool, slot, generation, static_cast<size_t>(count) * 2 * sizeof(float),
                    {{"s", frameSerial}, {"pts", pts}, {"n", count}, {"rate", audioRate}}, frameSerial);
            samples += static_cast<size_t>(count) * 2;
            frames -= count;
            pts += count * audioRate / sampleRate;
        }
    }

    void onSound(AVFrame* frame, int frameSerial, const SeekPoint& point) {
        if (!swr || frame->format != swrFormat || frame->sample_rate != swrRate ||
            av_channel_layout_compare(&frame->ch_layout, &swrLayout) != 0) {
            swr_free(&swr);
            AVChannelLayout stereo;
            av_channel_layout_default(&stereo, 2);
            int result = swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_FLT, sampleRate, &frame->ch_layout,
                                             static_cast<AVSampleFormat>(frame->format), frame->sample_rate, 0, nullptr);
            if (result >= 0) result = swr_init(swr);
            if (result < 0) {
                swr_free(&swr);
                std::fprintf(stderr, "KAAPlay: can't convert the sound: %s\n", AvError(result).c_str());
                return;
            }
            av_channel_layout_uninit(&swrLayout);
            av_channel_layout_copy(&swrLayout, &frame->ch_layout);
            swrFormat = frame->format;
            swrRate = frame->sample_rate;
        }

        const int64_t ts = frame->best_effort_timestamp;
        double framePts = ts != AV_NOPTS_VALUE ? ts * audio.timeBase - startTime : nextAudioPts;
        if (std::isnan(framePts)) framePts = point.target;
        nextAudioPts = framePts + static_cast<double>(frame->nb_samples) / frame->sample_rate;
        // The resampler still holds the end of the previous frame: that comes out first.
        double pts = framePts - static_cast<double>(swr_get_delay(swr, sampleRate)) / sampleRate;

        const int room = swr_get_out_samples(swr, frame->nb_samples);
        if (room <= 0) return;
        resampled.resize(static_cast<size_t>(room) * 2);
        uint8_t* output[1] = {reinterpret_cast<uint8_t*>(resampled.data())};
        // (the cast: FFmpeg 6's swr_convert takes const uint8_t**, 7's const uint8_t* const*)
        const int count = swr_convert(swr, output, room, const_cast<const uint8_t**>(frame->extended_data),
                                      frame->nb_samples);
        if (count <= 0) return;

        const float* samples = resampled.data();
        int frames = count;
        if (point.exact && pts < point.target) {
            // Starts before the seek's target: keep only what comes after it.
            const int skip = std::clamp(static_cast<int>(std::lround((point.target - pts) * sampleRate)), 0, frames);
            samples += static_cast<size_t>(skip) * 2;
            frames -= skip;
            pts += static_cast<double>(skip) / sampleRate;
        }
        if (frames <= 0) return;
        if (std::abs(audioRate - 1) > 1e-6) {
            stretched.clear();
            const double outPts = tempo.process(samples, frames, pts, stretched);
            emitSound(stretched.data(), static_cast<int>(stretched.size() / 2), outPts, frameSerial);
        } else {
            emitSound(samples, frames, pts, frameSerial);
        }
    }
};

// --- Player -----------------------------------------------------------------------------------

Player::Player(uniapi::App& app, PlayerOptions options) : app_(app), options_(std::move(options)) {
    av_log_set_level(AV_LOG_ERROR);
    avformat_network_init();
    if (options_.video == "native") {
        native_ = std::make_unique<NativeVideo>(app_);
        native_->setHdrMode(options_.hdr == "on" ? 1 : options_.hdr == "off" ? 2 : 0);
    }
    // onSlotFreed brings slots back as the page releases them; this catches anything it misses
    // (a page that connected after a slot was refused, say).
    refillTimer_ = app_.every(100ms, [this] {
        videoPool_.refill();
        audioPool_.refill();
        publishPendingStep();
    });
}

Player::~Player() {
    if (refillTimer_) app_.cancel(refillTimer_);
    session_.reset();
    if (warmUp_.joinable()) warmUp_.join();
    for (auto& [type, device] : hardwareDevices_) av_buffer_unref(&device);
    native_.reset();
    avformat_network_deinit();
}

AVBufferRef* Player::hardwareDevice(int type) {
    const auto deviceType = static_cast<AVHWDeviceType>(type);
    if (deviceType == AV_HWDEVICE_TYPE_D3D11VA && native_ && native_->device()) return native_->device();
    std::lock_guard<std::mutex> lock(hardwareMutex_);
    auto found = hardwareDevices_.find(type);
    if (found != hardwareDevices_.end()) return found->second;
    AVBufferRef* device = nullptr;
    const int quiet = av_log_get_level();
    av_log_set_level(AV_LOG_QUIET);  // (no such GPU or driver: said loudly)
    if (av_hwdevice_ctx_create(&device, deviceType, nullptr, nullptr, 0) < 0) device = nullptr;
    av_log_set_level(quiet);
    hardwareDevices_[type] = device;
    return device;
}

void Player::warmUpHardware() {
    // The devices besides the native output's, made while nothing waits for them (a CUDA or
    // Vulkan device takes a few hundred ms): the first file that needs one opens without that.
    if (warmUp_.joinable()) return;
    std::vector<int> types;
    for (AVHWDeviceType type : HardwareTypes(options_.hwdec)) {
        if (type == AV_HWDEVICE_TYPE_CUDA || type == AV_HWDEVICE_TYPE_VULKAN) types.push_back(type);
    }
    if (types.empty()) return;
    warmUp_ = std::thread([this, types] {
        for (int type : types) hardwareDevice(type);
    });
}

void Player::configure(int sampleRate, bool norm16) {
    sampleRate_ = std::clamp(sampleRate, 8000, 384000);
    warmUpHardware();
    norm16_ = norm16;
    configured_ = true;
    uniapi::Stream& audio = app_.stream("audio", kAudioSlotSize, kAudioSlots);
    audio.onSlotFreed = [this] { audioPool_.refill(); };
    audioPool_.attach(&audio);
    audioPool_.refill();
    if (!pending_.path.empty()) {
        const OpenRequest request = pending_;
        pending_ = {};
        open(request);
    }
}

void Player::pageGone() {
    if (session_ && !request_.path.empty()) pending_ = request_;  // reopened when the page is back (F5)
    stopSession();
    configured_ = false;
    audioPool_.attach(nullptr);
}

void Player::stopSession() {
    if (session_) {
        session_->stop();
        session_.reset();
    }
    pendingStep_.reset();
    videoPool_.attach(nullptr);  // the next file's pictures may have another size
    if (native_) native_->dropAll();
}

void Player::open(const OpenRequest& request) {
    if (request.path.empty()) return;
    if (!configured_) {
        pending_ = request;
        return;
    }
    stopSession();
    request_ = request;
    session_ = std::make_unique<Session>(*this, ++lastSessionId_, request, ++serials_);
    session_->start();
}

void Player::selectTracks(int audioStream, int subtitleStream, double at) {
    if (request_.path.empty()) return;
    OpenRequest request = request_;
    request.audioStream = audioStream;
    request.subtitleStream = subtitleStream;
    request.start = std::max(0.0, at);
    open(request);
}

void Player::close() {
    stopSession();
    request_ = {};
    pending_ = {};
    app_.setTitle("KAAPlay");
    app_.emit("closed");
}

int Player::seek(double seconds, bool exact) {
    if (!session_) return 0;
    pendingStep_.reset();
    const int serial = ++serials_;
    session_->requestSeek(seconds, exact, serial);
    if (native_) native_->dropBefore(serial);
    return serial;
}

uniapi::json Player::step(int direction, double from) {
    if (!session_ || !session_->video.codec) return {{"s", 0}};
    Session& session = *session_;
    CachedPicture picture;
    if (session.findCached(direction, from, picture)) {
        const int serial = ++serials_;
        session.park(serial);
        if (native_) native_->dropBefore(serial);
        const double pts = picture.pts;
        pendingStep_ = std::make_unique<PendingStep>(PendingStep{session.id, serial, std::move(picture)});
        publishPendingStep();
        return {{"s", serial}, {"pts", pts}, {"cached", true}};
    }
    pendingStep_.reset();
    const double target = direction < 0 ? from - session.frameDuration * 0.5 : from + session.frameDuration;
    const int serial = ++serials_;
    session.requestSeek(target, true, serial, true);
    if (native_) native_->dropBefore(serial);
    return {{"s", serial}, {"pts", target}, {"cached", false}};
}

// A picture from the step cache, sent once a slot is free (at once, usually).
void Player::publishPendingStep() {
    if (!pendingStep_) return;
    if (!session_ || session_->id != pendingStep_->session || session_->serial != pendingStep_->serial) {
        pendingStep_.reset();
        return;
    }
    SlotPool::Slot slot;
    uint64_t generation = 0;
    if (!videoPool_.tryTake(slot, generation)) return;  // the timer tries again
    CachedPicture& picture = pendingStep_->picture;
    if (slot.capacity < picture.bytes.size()) {
        videoPool_.giveBack(slot, generation);
        pendingStep_.reset();
        return;
    }
    std::memcpy(slot.data, picture.bytes.data(), picture.bytes.size());
    json meta = picture.meta;
    meta["s"] = pendingStep_->serial;
    size_t size = picture.bytes.size();
    if (session_->bitmapSubtitles) {
        uint64_t shown = 0;
        size = session_->packSubtitle(picture.pts, slot.data, slot.capacity, size, meta, shown);
    }
    videoPool_.publish(slot, generation, size, meta);
    pendingStep_.reset();
}

int Player::setSpeed(double rate, double at) {
    speed_ = std::clamp(rate, 0.25, 4.0);
    if (!session_) return 0;
    session_->speed = speed_;
    return seek(at, true);  // the sound queued at the old speed goes
}

void Player::setHidden(bool hidden) {
    if (session_) session_->hidden = hidden;
}

void Player::setClock(double seconds, double rate, bool moving, int serial) {
    if (session_) session_->setClock(seconds, rate, moving, serial);
}

uniapi::json Player::stats() const {
    if (!session_) return {{"late", 0}, {"hidden", 0}};
    Session& s = *session_;
    const double clock = s.clockNow();
    return {{"late", s.lateDropped.load()},
            {"hidden", s.hiddenDropped.load()},
            {"serial", s.serial.load()},
            {"clock", std::isnan(clock) ? json(nullptr) : json(clock)},
            {"decoded", s.videoPosition.load()},
            {"hwFrames", s.hwFrames.load()},
            {"swFrames", s.swFrames.load()},
            {"native", native_ ? native_->stats() : json(nullptr)},
            {"session", s.id}};
}

void Player::present(uint64_t id) {
    if (native_) native_->show(id);
}

void Player::setVideoRect(int x, int y, int width, int height, bool sharp) {
    if (native_) native_->setRect(x, y, width, height, sharp);
}

std::string Player::nativeVideo() const { return native_ ? native_->description() : std::string(); }

bool Player::nativeStill(int width, int height, std::vector<uint8_t>& rgba) {
    return native_ && native_->still(width, height, rgba);
}

int Player::videoWidth() const { return session_ && session_->video.codec ? session_->layout.width : 0; }
int Player::videoHeight() const { return session_ && session_->video.codec ? session_->layout.height : 0; }

void Player::sessionReady(uint64_t id) {
    if (!session_ || session_->id != id) return;
    Session& session = *session_;
    if (session.video.codec) {
        try {
            uniapi::Stream& video = app_.stream("video", session.layout.size + session.subtitleRoom, kVideoSlots);
            video.onSlotFreed = [this] {
                videoPool_.refill();
                publishPendingStep();
            };
            videoPool_.attach(&video);
            videoPool_.refill();
        } catch (const std::exception& e) {
            sessionFailed(id, std::string("not enough memory for the pictures (") + e.what() + ")");
            return;
        }
    }
    app_.setTitle(FileName(request_.path) + " - KAAPlay");
    app_.emit("opened", session.info);
}

void Player::sessionFailed(uint64_t id, const std::string& message) {
    if (!session_ || session_->id != id) return;
    const std::string path = request_.path;
    stopSession();
    request_ = {};
    app_.setTitle("KAAPlay");
    app_.emit("error", {{"message", message}, {"path", path}, {"name", FileName(path)}});
}

}  // namespace kaa
