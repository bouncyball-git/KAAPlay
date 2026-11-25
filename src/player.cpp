#include "player.hpp"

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
#include <limits>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace kaa {
namespace {

using namespace std::chrono_literals;
using uniapi::json;

constexpr int kVideoSlots = 6;   // pictures in flight: decoded ahead, or waiting in the page for their time
constexpr int kAudioSlots = 32;  // sound chunks in flight (~0.7 s of 1024-sample chunks)
constexpr size_t kAudioSlotFrames = 8192;
constexpr size_t kAudioSlotSize = kAudioSlotFrames * 2 * sizeof(float);  // stereo float
constexpr size_t kMaxQueueBytes = 64 * 1024 * 1024;  // packets read ahead, all tracks together
constexpr int kMinQueuePackets = 25;                  // and per track: this many, a second's worth

std::string AvError(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return text;
}

std::string FileName(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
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
#if defined(_WIN32)
        return {AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_DXVA2};
#elif defined(__APPLE__)
        return {AV_HWDEVICE_TYPE_VIDEOTOOLBOX};
#else
        return {AV_HWDEVICE_TYPE_VAAPI, AV_HWDEVICE_TYPE_CUDA};
#endif
    }
    const AVHWDeviceType type = av_hwdevice_find_type_by_name(hwdec.c_str());
    if (type == AV_HWDEVICE_TYPE_NONE) {
        std::fprintf(stderr, "KAAPlay: unknown hardware decoder \"%s\"; decoding in software\n", hwdec.c_str());
        return {};
    }
    return {type};
}

}  // namespace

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
    // Where a serial's playback starts: decoders drop what comes before an exact seek's target.
    struct SeekPoint {
        int serial = 0;
        double target = 0;
        bool exact = false;
    };

    Player& player;
    const uint64_t id;
    const std::string path;
    const int sampleRate;
    const bool norm16;
    const std::string hwdec;

    std::atomic<bool> abort{false};
    std::atomic<int> serial;  // the latest one asked for; anything older is stale

    std::mutex controlMutex;  // seek requests, UI thread -> demux thread
    std::condition_variable control;
    bool seekPending = false;
    double seekTarget = 0;
    bool seekExact = false;
    int seekSerial = 0;

    std::mutex seekPointMutex;
    SeekPoint seekPoint;

    AVFormatContext* format = nullptr;
    double startTime = 0;
    double duration = 0;
    Track video;
    Track audio;

    // Video
    AVBufferRef* hwDevice = nullptr;
    AVPixelFormat hwFormat = AV_PIX_FMT_NONE;
    std::string hwName;
    VideoLayout layout;
    double frameDuration = 1.0 / 25;
    AVFrame* transferred = nullptr;  // a hardware picture copied to memory
    SwsContext* sws = nullptr;
    double lastVideoPts = 0;

    // Audio
    SwrContext* swr = nullptr;
    AVChannelLayout swrLayout{};
    int swrFormat = -1;
    int swrRate = 0;
    double nextAudioPts = NAN;

    std::mutex eofMutex;
    int videoEof = -1;
    int audioEof = -1;

    json info;
    std::thread demuxThread;

    Session(Player& owner, uint64_t sessionId, std::string file, int firstSerial)
        : player(owner),
          id(sessionId),
          path(std::move(file)),
          sampleRate(owner.sampleRate_),
          norm16(owner.norm16_),
          hwdec(owner.options_.hwdec),
          serial(firstSerial) {
        seekPoint = {firstSerial, 0, false};
    }

    ~Session() {
        stop();
        avcodec_free_context(&video.codec);
        avcodec_free_context(&audio.codec);
        avformat_close_input(&format);
        av_buffer_unref(&hwDevice);
        av_frame_free(&transferred);
        sws_freeContext(sws);
        swr_free(&swr);
        av_channel_layout_uninit(&swrLayout);
    }

    void start() {
        demuxThread = std::thread([this] { run(); });
    }

    void stop() {
        abort = true;
        video.queue.abort();
        audio.queue.abort();
        {
            std::lock_guard<std::mutex> lock(controlMutex);
            control.notify_all();
        }
        player.videoPool_.wake();
        player.audioPool_.wake();
        if (demuxThread.joinable()) demuxThread.join();
        if (video.thread.joinable()) video.thread.join();
        if (audio.thread.joinable()) audio.thread.join();
    }

    void requestSeek(double target, bool exact, int newSerial) {
        serial = newSerial;  // the decoders drop what they hold at once
        {
            std::lock_guard<std::mutex> lock(controlMutex);
            seekPending = true;
            seekTarget = std::max(0.0, target);
            seekExact = exact;
            seekSerial = newSerial;
            control.notify_all();
        }
        player.videoPool_.wake();
        player.audioPool_.wake();
    }

    bool cancelled(int frameSerial) const { return abort || serial != frameSerial; }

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

    void setUpHardware(AVCodecContext* codec, const AVCodec* decoder) {
        for (AVHWDeviceType type : HardwareTypes(hwdec)) {
            for (int i = 0;; ++i) {
                const AVCodecHWConfig* config = avcodec_get_hw_config(decoder, i);
                if (!config) break;
                if (!(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) || config->device_type != type) continue;
                if (av_hwdevice_ctx_create(&hwDevice, type, nullptr, nullptr, 0) < 0) break;
                hwFormat = config->pix_fmt;
                hwName = av_hwdevice_get_type_name(type);
                codec->hw_device_ctx = av_buffer_ref(hwDevice);
                codec->opaque = this;
                codec->get_format = GetFormat;
                return;
            }
        }
    }

    bool openTrack(Track& track, int index, std::string& error) {
        AVStream* stream = format->streams[index];
        const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!decoder) {
            error = std::string("no decoder for ") + avcodec_get_name(stream->codecpar->codec_id);
            return false;
        }
        AVCodecContext* codec = avcodec_alloc_context3(decoder);
        if (!codec || avcodec_parameters_to_context(codec, stream->codecpar) < 0) {
            avcodec_free_context(&codec);
            error = "out of memory";
            return false;
        }
        codec->pkt_timebase = stream->time_base;
        codec->thread_count = 0;  // as many as the machine has
        if (decoder->type == AVMEDIA_TYPE_VIDEO) setUpHardware(codec, decoder);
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

    bool open(std::string& error) {
        format = avformat_alloc_context();
        if (!format) {
            error = "out of memory";
            return false;
        }
        format->interrupt_callback.callback = &Session::Interrupt;
        format->interrupt_callback.opaque = this;
        int result = avformat_open_input(&format, path.c_str(), nullptr, nullptr);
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
        const int audioIndex = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, videoIndex, nullptr, 0);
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
        for (unsigned i = 0; i < format->nb_streams; ++i) {
            if (static_cast<int>(i) != video.index && static_cast<int>(i) != audio.index) {
                format->streams[i]->discard = AVDISCARD_ALL;
            }
        }

        info = {{"s", serial.load()},
                {"path", path},
                {"name", FileName(path)},
                {"duration", duration},
                {"seekable", format->pb ? (format->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 : false},
                {"container", format->iformat->long_name ? format->iformat->long_name : format->iformat->name},
                {"video", videoInfo},
                {"audio", audioInfo}};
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
        if (hwDevice) {
            output = depth > 8 && norm16 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12;  // what the GPU hands back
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
                const double target = seekTarget;
                const bool exact = seekExact;
                const int newSerial = seekSerial;
                lock.unlock();
                const auto ts = static_cast<int64_t>((target + startTime) * AV_TIME_BASE);
                // The keyframe at or before the target; failing that, any near it.
                int result = avformat_seek_file(format, -1, INT64_MIN, ts, ts, 0);
                if (result < 0) result = avformat_seek_file(format, -1, INT64_MIN, ts, INT64_MAX, 0);
                if (result < 0) std::fprintf(stderr, "KAAPlay: seek to %.3f failed: %s\n", target, AvError(result).c_str());
                video.queue.flush();
                audio.queue.flush();
                {
                    std::lock_guard<std::mutex> pointLock(seekPointMutex);
                    seekPoint = {newSerial, target, exact};
                }
                current = newSerial;
                atEnd = false;
                continue;
            }
            if (atEnd || queuesFull()) {
                control.wait_for(lock, 10ms, [&] { return abort || seekPending; });
                continue;
            }
            lock.unlock();

            const int result = av_read_frame(format, packet);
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
                if (point.serial != current) point = {current, 0, false};
                if (!isVideo) {
                    swr_free(&swr);
                    nextAudioPts = NAN;
                }
            }
            if (current == serial) {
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

    void onPicture(AVFrame* frame, int frameSerial, const SeekPoint& point) {
        const int64_t ts = frame->best_effort_timestamp;
        const double pts = ts != AV_NOPTS_VALUE ? ts * video.timeBase - startTime : lastVideoPts + frameDuration;
        const double length = frame->duration > 0 ? frame->duration * video.timeBase : frameDuration;
        lastVideoPts = pts;
        // Before an exact seek's target: dropped, without copying it from the GPU first.
        if (point.exact && pts + length <= point.target + 0.001) return;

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

        SlotPool& pool = player.videoPool_;
        SlotPool::Slot slot;
        uint64_t generation = 0;
        if (!pool.take(slot, generation, [&] { return cancelled(frameSerial); })) return;
        if (slot.capacity < layout.size) {
            pool.giveBack(slot, generation);
            return;
        }

        const int w = layout.width;
        const int h = layout.height;
        bool converted = false;
        if (picture->format == layout.format && picture->width == w && picture->height == h) {
            if (av_image_copy_to_buffer(slot.data, static_cast<int>(slot.capacity), picture->data, picture->linesize,
                                        layout.format, w, h, 1) < 0) {
                pool.giveBack(slot, generation);
                return;
            }
        } else {
            sws = sws_getCachedContext(sws, picture->width, picture->height, static_cast<AVPixelFormat>(picture->format),
                                       w, h, layout.format, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!sws) {
                pool.giveBack(slot, generation);
                return;
            }
            uint8_t* planes[4];
            int lines[4];
            av_image_fill_arrays(planes, lines, slot.data, layout.format, w, h, 1);
            sws_scale(sws, picture->data, picture->linesize, 0, picture->height, planes, lines);
            converted = true;
        }

        // Converted from RGB, swscale writes BT.601 at limited range; from YUV it keeps the matrix.
        const bool rgbSource = converted && IsRgbFormat(picture->format);
        const char* matrix = rgbSource ? "601" : MatrixName(picture->colorspace, h);
        const bool fullRange = converted ? IsFullRangeFormat(layout.format)
                                         : picture->color_range == AVCOL_RANGE_JPEG || IsFullRangeFormat(picture->format);
        AVRational sar = av_guess_sample_aspect_ratio(format, video.stream, frame);
        const double aspect = (sar.num > 0 && sar.den > 0 ? av_q2d(sar) : 1.0) * w / h;

        json meta = {{"s", frameSerial},
                     {"pts", pts},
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
                     {"hw", fromHardware}};
        publish(&pool, slot, generation, layout.size, std::move(meta), frameSerial);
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

        const uint8_t* const* input = frame->extended_data;
        int inputCount = frame->nb_samples;
        SlotPool& pool = player.audioPool_;
        for (;;) {
            SlotPool::Slot slot;
            uint64_t generation = 0;
            if (!pool.take(slot, generation, [&] { return cancelled(frameSerial); })) return;
            const int capacity = static_cast<int>(slot.capacity / (2 * sizeof(float)));
            uint8_t* output[1] = {slot.data};
            const int count = swr_convert(swr, output, capacity, input, inputCount);
            input = nullptr;  // the rest of this frame, if it didn't fit, comes from the resampler
            inputCount = 0;
            if (count <= 0) {
                pool.giveBack(slot, generation);
                return;
            }
            double chunkPts = pts;
            pts += static_cast<double>(count) / sampleRate;
            int frames = count;
            if (point.exact && chunkPts < point.target) {
                // Starts before the seek's target: keep only what comes after it.
                const int skip = std::clamp(static_cast<int>(std::lround((point.target - chunkPts) * sampleRate)), 0, count);
                frames = count - skip;
                if (frames > 0) std::memmove(slot.data, slot.data + skip * 2 * sizeof(float), frames * 2 * sizeof(float));
                chunkPts += static_cast<double>(skip) / sampleRate;
            }
            if (frames > 0) {
                publish(&pool, slot, generation, frames * 2 * sizeof(float),
                        {{"s", frameSerial}, {"pts", chunkPts}, {"n", frames}}, frameSerial);
            } else {
                pool.giveBack(slot, generation);
            }
            if (count < capacity) return;
        }
    }
};

// --- Player -----------------------------------------------------------------------------------

Player::Player(uniapi::App& app, PlayerOptions options) : app_(app), options_(std::move(options)) {
    av_log_set_level(AV_LOG_ERROR);
    avformat_network_init();
    // onSlotFreed brings slots back as the page releases them; this catches anything it misses
    // (a page that connected after a slot was refused, say).
    refillTimer_ = app_.every(100ms, [this] {
        videoPool_.refill();
        audioPool_.refill();
    });
}

Player::~Player() {
    if (refillTimer_) app_.cancel(refillTimer_);
    session_.reset();
    avformat_network_deinit();
}

void Player::configure(int sampleRate, bool norm16) {
    sampleRate_ = std::clamp(sampleRate, 8000, 384000);
    norm16_ = norm16;
    configured_ = true;
    uniapi::Stream& audio = app_.stream("audio", kAudioSlotSize, kAudioSlots);
    audio.onSlotFreed = [this] { audioPool_.refill(); };
    audioPool_.attach(&audio);
    audioPool_.refill();
    if (!pendingPath_.empty()) {
        const std::string path = std::move(pendingPath_);
        pendingPath_.clear();
        open(path);
    }
}

void Player::pageGone() {
    if (session_ && !path_.empty()) pendingPath_ = path_;  // reopened when the page is back (F5)
    if (session_) {
        session_->stop();
        session_.reset();
    }
    configured_ = false;
    videoPool_.attach(nullptr);
    audioPool_.attach(nullptr);
}

void Player::open(const std::string& path) {
    if (path.empty()) return;
    if (!configured_) {
        pendingPath_ = path;
        return;
    }
    if (session_) {
        session_->stop();
        session_.reset();
    }
    videoPool_.attach(nullptr);  // the next file's pictures may have another size
    path_ = path;
    session_ = std::make_unique<Session>(*this, ++lastSessionId_, path, ++serials_);
    session_->start();
}

void Player::close() {
    if (session_) {
        session_->stop();
        session_.reset();
    }
    videoPool_.attach(nullptr);
    path_.clear();
    pendingPath_.clear();
    app_.setTitle("KAAPlay");
    app_.emit("closed");
}

int Player::seek(double seconds, bool exact) {
    if (!session_) return 0;
    const int serial = ++serials_;
    session_->requestSeek(seconds, exact, serial);
    return serial;
}

void Player::sessionReady(uint64_t id) {
    if (!session_ || session_->id != id) return;
    Session& session = *session_;
    if (session.video.codec) {
        try {
            uniapi::Stream& video = app_.stream("video", session.layout.size, kVideoSlots);
            video.onSlotFreed = [this] { videoPool_.refill(); };
            videoPool_.attach(&video);
            videoPool_.refill();
        } catch (const std::exception& e) {
            sessionFailed(id, std::string("not enough memory for the pictures (") + e.what() + ")");
            return;
        }
    }
    app_.setTitle(FileName(path_) + " - KAAPlay");
    app_.emit("opened", session.info);
}

void Player::sessionFailed(uint64_t id, const std::string& message) {
    if (!session_ || session_->id != id) return;
    const std::string path = path_;
    session_->stop();
    session_.reset();
    videoPool_.attach(nullptr);
    path_.clear();
    app_.setTitle("KAAPlay");
    app_.emit("error", {{"message", message}, {"path", path}, {"name", FileName(path)}});
}

}  // namespace kaa
