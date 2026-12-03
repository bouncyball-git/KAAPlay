#include "testing.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <vector>

namespace kaa::testing {
namespace {

using uniapi::json;
namespace fs = std::filesystem;

std::string AvError(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return text;
}

void Check(int result, const std::string& what) {
    if (result < 0) throw std::runtime_error(what + ": " + AvError(result));
}

// --- The test picture ----------------------------------------------------------------------------

struct Yuv {
    double y, u, v;  // 8-bit limited-range values (16..235, 16..240)
};

Yuv FromRgb709(double r, double g, double b) {
    const double kr = 0.2126, kb = 0.0722, kg = 1 - kr - kb;
    const double y = kr * r + kg * g + kb * b;
    return {16 + 219 * y, 128 + 224 * (b - y) / (2 * (1 - kb)), 128 + 224 * (r - y) / (2 * (1 - kr))};
}

// The test picture's colour at (x, y) of frame `index` (w × h).
Yuv Pattern(int x, int y, int index, int w, int h) {
    const int cell = std::max(4, static_cast<int>(std::lround(32.0 * w / 1280)));
    if (y < h * 0.28) return {16 + 219.0 * x / std::max(1, w - 1), 128, 128};  // grey ramp
    if (y < h * 0.56) {                                                          // colour patches, 75 %
        static const double patches[6][3] = {{.75, 0, 0}, {0, .75, 0}, {0, 0, .75}, {0, .75, .75}, {.75, 0, .75}, {.75, .75, 0}};
        const double* c = patches[std::min(5, x * 6 / w)];
        return FromRgb709(c[0], c[1], c[2]);
    }
    if (y >= h * (420.0 / 720) && y < h * (452.0 / 720)) {  // the frame's number, bit 0 first
        const int bit = x / cell;
        if (bit < 12) return {((index >> bit) & 1) ? 235.0 : 16.0, 128, 128};
        return {60, 128, 128};
    }
    const int bar = (index * 8 * w / 1280) % w;  // a bar that moves
    return {x >= bar && x < bar + cell ? 235.0 : 60.0, 128, 128};
}

void FillPicture(AVFrame* frame, int index) {
    const auto* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    const int depth = desc->comp[0].depth;
    const double scale = static_cast<double>(1 << (depth - 8));
    const int w = frame->width, h = frame->height;
    const int sx = desc->log2_chroma_w, sy = desc->log2_chroma_h;
    auto put = [&](int plane, int x, int y, double value8) {
        const int v = static_cast<int>(std::lround(value8 * scale));
        uint8_t* row = frame->data[plane] + static_cast<size_t>(y) * frame->linesize[plane];
        if (depth > 8) {
            reinterpret_cast<uint16_t*>(row)[x] = static_cast<uint16_t>(v);
        } else {
            row[x] = static_cast<uint8_t>(v);
        }
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) put(0, x, y, Pattern(x, y, index, w, h).y);
    const int cw = AV_CEIL_RSHIFT(w, sx), ch = AV_CEIL_RSHIFT(h, sy);
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; ++x) {
            const Yuv c = Pattern(x << sx, y << sy, index, w, h);
            put(1, x, y, c.u);
            put(2, x, y, c.v);
        }
}

// --- Writing a clip ------------------------------------------------------------------------------

struct VideoSpec {
    const char* codec;
    AVPixelFormat format;
    int width, height, frames;
    int fps = 25;
    bool pq = false;  // tagged HDR: PQ, BT.2020 (the same code values, read as PQ)
};

struct AudioSpec {
    const char* codec;
    AVSampleFormat format;
    int rate, channels;
    double seconds;
};

struct SubtitleEvent {
    double start, end;
    std::string text;      // the text track's
    int x, y, w, h;        // the bitmap track's box (on the 1280×720 canvas)
};

const std::vector<SubtitleEvent> kSubtitles = {
    {1.0, 2.0, "First line", 100, 560, 400, 80},
    {3.0, 4.0, "Second\\Nline", 700, 580, 300, 60},
};

const char* kAssHeader =
    "[Script Info]\r\nScriptType: v4.00+\r\nPlayResX: 384\r\nPlayResY: 288\r\n\r\n"
    "[V4+ Styles]\r\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, "
    "Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
    "MarginL, MarginR, MarginV, Encoding\r\n"
    "Style: Default,Arial,16,&Hffffff,&Hffffff,&H0,&H0,0,0,0,0,100,100,0,0,1,1,0,2,10,10,10,0\r\n\r\n"
    "[Events]\r\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n";

class ClipWriter {
public:
    explicit ClipWriter(const std::string& path) : path_(path) {
        Check(avformat_alloc_output_context2(&output_, nullptr, nullptr, path.c_str()), "output " + path);
        packet_ = av_packet_alloc();
    }

    ~ClipWriter() {
        avcodec_free_context(&video_);
        avcodec_free_context(&audio_);
        avcodec_free_context(&bitmapSubs_);
        avcodec_free_context(&textSubs_);
        av_frame_free(&picture_);
        av_frame_free(&sound_);
        av_packet_free(&packet_);
        if (output_) {
            if (output_->pb) avio_closep(&output_->pb);
            avformat_free_context(output_);
        }
    }

    void addVideo(const VideoSpec& spec) {
        video_ = openEncoder(spec.codec, [&](AVCodecContext* c) {
            c->width = spec.width;
            c->height = spec.height;
            c->pix_fmt = spec.format;
            c->time_base = {1, spec.fps};
            c->framerate = {spec.fps, 1};
            c->gop_size = 12;
            c->color_primaries = spec.pq ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709;
            c->color_trc = spec.pq ? AVCOL_TRC_SMPTE2084 : AVCOL_TRC_BT709;
            c->colorspace = spec.pq ? AVCOL_SPC_BT2020_NCL : AVCOL_SPC_BT709;
            c->color_range = AVCOL_RANGE_MPEG;
            if (std::strcmp(spec.codec, "mpeg2video") == 0) {
                c->max_b_frames = 2;  // pictures out of order: the decoder reorders them
                c->flags |= AV_CODEC_FLAG_QSCALE;
                c->global_quality = FF_QP2LAMBDA * 2;
                c->bit_rate = 40'000'000;
                c->rc_max_rate = 40'000'000;
                c->rc_buffer_size = 20'000'000;
            }
        });
        videoStream_ = newStream(video_);
        videoSpec_ = spec;
        picture_ = av_frame_alloc();
        picture_->format = spec.format;
        picture_->width = spec.width;
        picture_->height = spec.height;
        Check(av_frame_get_buffer(picture_, 0), "picture buffer");
    }

    void addAudio(const AudioSpec& spec) {
        audio_ = openEncoder(spec.codec, [&](AVCodecContext* c) {
            c->sample_fmt = spec.format;
            c->sample_rate = spec.rate;
            av_channel_layout_default(&c->ch_layout, spec.channels);
            c->time_base = {1, spec.rate};
            c->bit_rate = 192000;
        });
        audioStream_ = newStream(audio_);
        audioSpec_ = spec;
        sound_ = av_frame_alloc();
    }

    void addSubtitles() {
        bitmapSubs_ = openEncoder("dvdsub", [&](AVCodecContext* c) {
            c->width = 1280;
            c->height = 720;
            c->time_base = {1, 1000};
        });
        bitmapStream_ = newStream(bitmapSubs_);
        bitmapStream_->disposition = AV_DISPOSITION_DEFAULT;
        av_dict_set(&bitmapStream_->metadata, "language", "eng", 0);
        av_dict_set(&bitmapStream_->metadata, "title", "Boxes", 0);
        textSubs_ = openEncoder("subrip", [&](AVCodecContext* c) {
            c->time_base = {1, 1000};
            c->subtitle_header = reinterpret_cast<uint8_t*>(av_strdup(kAssHeader));
            c->subtitle_header_size = static_cast<int>(std::strlen(kAssHeader));
        });
        textStream_ = newStream(textSubs_);
        textStream_->disposition = 0;
        av_dict_set(&textStream_->metadata, "language", "fin", 0);
        av_dict_set(&textStream_->metadata, "title", "Words", 0);
    }

    void write() {
        Check(avio_open(&output_->pb, path_.c_str(), AVIO_FLAG_WRITE), "open " + path_);
        Check(avformat_write_header(output_, nullptr), "header " + path_);
        const double seconds = video_ ? static_cast<double>(videoSpec_.frames) / videoSpec_.fps : audioSpec_.seconds;
        const int steps = video_ ? videoSpec_.frames : static_cast<int>(std::ceil(seconds * 25));
        size_t nextSubtitle = 0;
        for (int i = 0; i < steps; ++i) {
            const double t = i / 25.0;
            if (video_) {
                Check(av_frame_make_writable(picture_), "picture");  // (the encoder may still hold the last one)
                FillPicture(picture_, i);
                picture_->pts = i;
                Check(avcodec_send_frame(video_, picture_), "encode picture");
                drain(video_, videoStream_);
            }
            if (audio_) writeSoundUntil(std::min(seconds, t + 1 / 25.0));
            while (bitmapSubs_ && nextSubtitle < kSubtitles.size() && kSubtitles[nextSubtitle].start <= t) {
                writeSubtitle(kSubtitles[nextSubtitle++]);
            }
        }
        if (video_) {
            Check(avcodec_send_frame(video_, nullptr), "flush pictures");
            drain(video_, videoStream_);
        }
        if (audio_) {
            Check(avcodec_send_frame(audio_, nullptr), "flush sound");
            drain(audio_, audioStream_);
        }
        Check(av_write_trailer(output_), "trailer " + path_);
    }

private:
    template <typename Setup>
    AVCodecContext* openEncoder(const char* name, Setup setup) {
        const AVCodec* encoder = avcodec_find_encoder_by_name(name);
        if (!encoder) throw std::runtime_error(std::string("no encoder ") + name);
        AVCodecContext* codec = avcodec_alloc_context3(encoder);
        setup(codec);
        if (output_->oformat->flags & AVFMT_GLOBALHEADER) codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        Check(avcodec_open2(codec, encoder, nullptr), std::string("open encoder ") + name);
        return codec;
    }

    AVStream* newStream(AVCodecContext* codec) {
        AVStream* stream = avformat_new_stream(output_, nullptr);
        Check(avcodec_parameters_from_context(stream->codecpar, codec), "stream parameters");
        stream->time_base = codec->time_base;
        return stream;
    }

    void drain(AVCodecContext* codec, AVStream* stream) {
        while (avcodec_receive_packet(codec, packet_) == 0) {
            av_packet_rescale_ts(packet_, codec->time_base, stream->time_base);
            packet_->stream_index = stream->index;
            Check(av_interleaved_write_frame(output_, packet_), "write packet");
        }
    }

    // Sine tones (440 Hz on the left, 660 on the right), frame by frame up to `until` seconds.
    void writeSoundUntil(double until) {
        until = std::min(until, audioSpec_.seconds);  // a sound shorter than the picture ends there
        const int frameSize = audio_->frame_size > 0 ? audio_->frame_size : 1024;
        const int total = static_cast<int>(std::lround(until * audioSpec_.rate));
        while (samplesWritten_ < total) {
            const int count = std::min(frameSize, total - samplesWritten_);
            if (count < frameSize && audio_->frame_size > 0 && until < audioSpec_.seconds) {
                return;  // a whole frame next time (only the last may be shorter)
            }
            av_frame_unref(sound_);
            sound_->format = audioSpec_.format;
            sound_->sample_rate = audioSpec_.rate;
            sound_->nb_samples = count;
            av_channel_layout_default(&sound_->ch_layout, audioSpec_.channels);
            Check(av_frame_get_buffer(sound_, 0), "sound buffer");
            const bool planar = av_sample_fmt_is_planar(audioSpec_.format);
            for (int s = 0; s < count; ++s) {
                const double t = static_cast<double>(samplesWritten_ + s) / audioSpec_.rate;
                for (int c = 0; c < audioSpec_.channels; ++c) {
                    const double value = 0.3 * std::sin(2 * 3.14159265358979323846 * 440 * (1 + 0.5 * c) * t);
                    const int at = planar ? s : s * audioSpec_.channels + c;
                    uint8_t* base = sound_->data[planar ? c : 0];
                    if (audioSpec_.format == AV_SAMPLE_FMT_FLTP || audioSpec_.format == AV_SAMPLE_FMT_FLT) {
                        reinterpret_cast<float*>(base)[at] = static_cast<float>(value);
                    } else {
                        reinterpret_cast<int16_t*>(base)[at] = static_cast<int16_t>(std::lround(value * 32767));
                    }
                }
            }
            sound_->pts = samplesWritten_;
            samplesWritten_ += count;
            Check(avcodec_send_frame(audio_, sound_), "encode sound");
            drain(audio_, audioStream_);
        }
    }

    void writeSubtitle(const SubtitleEvent& event) {
        // A box of colour 1 with a border of colour 2 (DVD subtitles have four colours).
        std::vector<uint8_t> indices(static_cast<size_t>(event.w) * event.h, 1);
        for (int y = 0; y < event.h; ++y)
            for (int x = 0; x < event.w; ++x)
                if (x < 4 || y < 4 || x >= event.w - 4 || y >= event.h - 4) indices[static_cast<size_t>(y) * event.w + x] = 2;
        uint32_t palette[4] = {0x00000000, 0xFFFFD700, 0xFF000000, 0xFFFFFFFF};
        AVSubtitleRect rect{};
        rect.type = SUBTITLE_BITMAP;
        rect.x = event.x;
        rect.y = event.y;
        rect.w = event.w;
        rect.h = event.h;
        rect.nb_colors = 4;
        rect.data[0] = indices.data();
        rect.linesize[0] = event.w;
        rect.data[1] = reinterpret_cast<uint8_t*>(palette);
        AVSubtitleRect* rects[1] = {&rect};
        AVSubtitle sub{};
        sub.format = 0;
        sub.start_display_time = 0;
        sub.end_display_time = static_cast<uint32_t>(std::lround((event.end - event.start) * 1000));
        sub.num_rects = 1;
        sub.rects = rects;
        sub.pts = static_cast<int64_t>(std::llround(event.start * AV_TIME_BASE));
        writeSubtitlePacket(bitmapSubs_, bitmapStream_, sub, event);

        std::string line = "0,0,Default,,0,0,0,," + event.text;
        AVSubtitleRect textRect{};
        textRect.type = SUBTITLE_ASS;
        textRect.ass = line.data();
        AVSubtitleRect* textRects[1] = {&textRect};
        AVSubtitle text{};
        text.format = 1;
        text.end_display_time = sub.end_display_time;
        text.num_rects = 1;
        text.rects = textRects;
        text.pts = sub.pts;
        writeSubtitlePacket(textSubs_, textStream_, text, event);
    }

    void writeSubtitlePacket(AVCodecContext* codec, AVStream* stream, const AVSubtitle& sub, const SubtitleEvent& event) {
        std::vector<uint8_t> buffer(1 << 20);
        const int size = avcodec_encode_subtitle(codec, buffer.data(), static_cast<int>(buffer.size()), &sub);
        Check(size, "encode subtitle");
        av_packet_unref(packet_);
        Check(av_new_packet(packet_, size), "subtitle packet");
        std::memcpy(packet_->data, buffer.data(), size);
        packet_->pts = av_rescale_q(std::llround(event.start * 1000), {1, 1000}, stream->time_base);
        packet_->dts = packet_->pts;
        packet_->duration = av_rescale_q(std::llround((event.end - event.start) * 1000), {1, 1000}, stream->time_base);
        packet_->stream_index = stream->index;
        Check(av_interleaved_write_frame(output_, packet_), "write subtitle");
    }

    std::string path_;
    AVFormatContext* output_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVCodecContext* video_ = nullptr;
    AVCodecContext* audio_ = nullptr;
    AVCodecContext* bitmapSubs_ = nullptr;
    AVCodecContext* textSubs_ = nullptr;
    AVStream* videoStream_ = nullptr;
    AVStream* audioStream_ = nullptr;
    AVStream* bitmapStream_ = nullptr;
    AVStream* textStream_ = nullptr;
    VideoSpec videoSpec_{};
    AudioSpec audioSpec_{};
    AVFrame* picture_ = nullptr;
    AVFrame* sound_ = nullptr;
    int samplesWritten_ = 0;
};

const char* SwsMatrixName(AVColorSpace space, int height) {
    switch (space) {
        case AVCOL_SPC_BT709: return "709";
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL: return "2020";
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
        case AVCOL_SPC_SMPTE240M:
        case AVCOL_SPC_FCC: return "601";
        default: return height >= 720 ? "709" : "601";
    }
}

}  // namespace

json MakeClips(const std::string& folder) {
    fs::create_directories(fs::u8path(folder));
    auto at = [&](const char* name) { return (fs::u8path(folder) / name).u8string(); };
    json clips;

    {
        ClipWriter clip(at("main.mkv"));
        clip.addVideo({"mpeg2video", AV_PIX_FMT_YUV420P, 1280, 720, 200});
        clip.addAudio({"aac", AV_SAMPLE_FMT_FLTP, 48000, 2, 8.0});
        clip.addSubtitles();
        clip.write();
        clips["main"] = at("main.mkv");
    }
    {
        ClipWriter clip(at("ten.mkv"));
        clip.addVideo({"ffv1", AV_PIX_FMT_YUV420P10LE, 640, 360, 75});
        clip.write();
        clips["ten"] = at("ten.mkv");
    }
    {
        ClipWriter clip(at("prores.mov"));
        clip.addVideo({"prores_ks", AV_PIX_FMT_YUV422P10LE, 640, 360, 50});
        clip.addAudio({"pcm_s16le", AV_SAMPLE_FMT_S16, 48000, 2, 2.0});
        clip.write();
        clips["prores"] = at("prores.mov");
    }
    {
        ClipWriter clip(at("odd.mkv"));
        clip.addVideo({"ffv1", AV_PIX_FMT_YUV444P, 641, 361, 50});
        clip.write();
        clips["odd"] = at("odd.mkv");
    }
    {
        VideoSpec spec{"mpeg2video", AV_PIX_FMT_YUV420P, 1280, 720, 50};
        spec.pq = true;
        ClipWriter clip(at("pq.mkv"));
        clip.addVideo(spec);
        clip.write();
        clips["pq"] = at("pq.mkv");
    }
    if (avcodec_find_encoder_by_name("libsvtav1")) {  // AV1: on the GPU's decoder where there is one
        ClipWriter clip(at("av1.mkv"));
        clip.addVideo({"libsvtav1", AV_PIX_FMT_YUV420P, 1280, 720, 50});  // as main.mkv: the native output's colour edges weigh the same
        clip.write();
        clips["av1"] = at("av1.mkv");
    }
    {
        ClipWriter clip(at("four3.mkv"));  // another shape: the window fits it
        clip.addVideo({"ffv1", AV_PIX_FMT_YUV420P, 480, 360, 25});
        clip.write();
        clips["four3"] = at("four3.mkv");
    }
    {
        ClipWriter clip(at("shortsound.mkv"));  // the sound ends 0.5 s before the picture
        clip.addVideo({"ffv1", AV_PIX_FMT_YUV420P, 320, 180, 50});
        clip.addAudio({"aac", AV_SAMPLE_FMT_FLTP, 48000, 2, 1.5});
        clip.write();
        clips["shortsound"] = at("shortsound.mkv");
    }
    {
        ClipWriter clip(at("tone.flac"));
        clip.addAudio({"flac", AV_SAMPLE_FMT_S16, 44100, 1, 3.0});
        clip.write();
        clips["tone"] = at("tone.flac");
    }
    {
        std::mt19937 random(1234);
        std::vector<char> junk(65536);
        for (char& c : junk) c = static_cast<char>(random() & 0xff);
        FILE* f = nullptr;
#ifdef _WIN32
        _wfopen_s(&f, fs::u8path(at("broken.mkv")).wstring().c_str(), L"wb");
#else
        f = std::fopen(at("broken.mkv").c_str(), "wb");
#endif
        if (!f) throw std::runtime_error("can't write broken.mkv");
        std::fwrite(junk.data(), 1, junk.size(), f);
        std::fclose(f);
        clips["broken"] = at("broken.mkv");
    }
    return clips;
}

json ReferenceFrame(const std::string& path, double seconds) {
    AVFormatContext* input = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    SwsContext* sws = nullptr;
    json result = {{"error", "no picture"}};
    try {
        Check(avformat_open_input(&input, path.c_str(), nullptr, nullptr), "open");
        Check(avformat_find_stream_info(input, nullptr), "streams");
        const AVCodec* decoder = nullptr;
        const int index = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
        Check(index, "video");
        AVStream* stream = input->streams[index];
        codec = avcodec_alloc_context3(decoder);
        avcodec_parameters_to_context(codec, stream->codecpar);
        codec->pkt_timebase = stream->time_base;
        Check(avcodec_open2(codec, decoder, nullptr), "decoder");
        const double start = input->start_time != AV_NOPTS_VALUE ? input->start_time / static_cast<double>(AV_TIME_BASE) : 0;
        const auto ts = static_cast<int64_t>((seconds + start) * AV_TIME_BASE);
        avformat_seek_file(input, -1, INT64_MIN, ts, ts, 0);
        const double tb = av_q2d(stream->time_base);
        const AVRational rate = av_guess_frame_rate(input, stream, nullptr);
        const double frameDuration = rate.num > 0 ? av_q2d(av_inv_q(rate)) : 1 / 25.0;
        bool found = false;
        auto take = [&]() {
            while (!found && avcodec_receive_frame(codec, frame) == 0) {
                const double pts = frame->best_effort_timestamp * tb - start;
                const double length = frame->duration > 0 ? frame->duration * tb : frameDuration;
                if (pts + length <= seconds + 0.001) {  // the player's rule for an exact seek
                    av_frame_unref(frame);
                    continue;
                }
                found = true;
                const int w = frame->width, h = frame->height;
                const char* matrix = SwsMatrixName(frame->colorspace, h);
                const int cs = std::strcmp(matrix, "709") == 0    ? SWS_CS_ITU709
                               : std::strcmp(matrix, "2020") == 0 ? SWS_CS_BT2020
                                                                  : SWS_CS_ITU601;
                const auto fmt = static_cast<AVPixelFormat>(frame->format);
                const bool full = frame->color_range == AVCOL_RANGE_JPEG || fmt == AV_PIX_FMT_YUVJ420P ||
                                  fmt == AV_PIX_FMT_YUVJ422P || fmt == AV_PIX_FMT_YUVJ444P;
                sws = sws_getContext(w, h, fmt, w, h, AV_PIX_FMT_RGB24,
                                     SWS_BILINEAR | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, nullptr, nullptr, nullptr);
                if (!sws) throw std::runtime_error("swscale");
                sws_setColorspaceDetails(sws, sws_getCoefficients(cs), full ? 1 : 0, sws_getCoefficients(cs), 1, 0,
                                         1 << 16, 1 << 16);
                std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
                uint8_t* planes[4] = {rgb.data(), nullptr, nullptr, nullptr};
                int lines[4] = {w * 3, 0, 0, 0};
                sws_scale(sws, frame->data, frame->linesize, 0, h, planes, lines);
                result = {{"w", w}, {"h", h}, {"pts", pts}, {"rgb", uniapi::Bytes(std::move(rgb))}};
            }
        };
        while (!found && av_read_frame(input, packet) >= 0) {
            if (packet->stream_index == index) {
                avcodec_send_packet(codec, packet);
                take();
            }
            av_packet_unref(packet);
        }
        if (!found) {
            avcodec_send_packet(codec, nullptr);
            take();
        }
    } catch (const std::exception& e) {
        result = {{"error", e.what()}};
    }
    sws_freeContext(sws);
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&codec);
    avformat_close_input(&input);
    return result;
}

json Probe(const std::string& path) {
    AVFormatContext* input = nullptr;
    if (avformat_open_input(&input, path.c_str(), nullptr, nullptr) < 0) return {{"error", "can't open"}};
    json result;
    if (avformat_find_stream_info(input, nullptr) < 0) {
        result = {{"error", "can't read"}};
    } else {
        json streams = json::array();
        for (unsigned i = 0; i < input->nb_streams; ++i) {
            const AVCodecParameters* par = input->streams[i]->codecpar;
            streams.push_back({{"type", av_get_media_type_string(par->codec_type) ? av_get_media_type_string(par->codec_type) : "?"},
                               {"codec", avcodec_get_name(par->codec_id)}});
        }
        result = {{"duration", input->duration != AV_NOPTS_VALUE ? input->duration / static_cast<double>(AV_TIME_BASE) : 0.0},
                  {"streams", streams}};
    }
    avformat_close_input(&input);
    return result;
}

}  // namespace kaa::testing
