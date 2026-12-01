#include "export.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>

namespace kaa {
namespace {

std::string AvError(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return text;
}

}  // namespace

bool ExportRange(const std::string& source, const std::string& destination, double from, double to,
                 const std::function<void(double)>& progress, const std::atomic<bool>& cancel, std::string& error) {
    AVFormatContext* input = nullptr;
    AVFormatContext* output = nullptr;
    AVPacket* packet = av_packet_alloc();
    bool ok = false;
    bool opened = false;
    std::vector<int> map;          // input stream -> output stream, or -1
    std::vector<bool> done;        // per input stream: past `to`
    std::vector<int64_t> firstDts; // per input stream, to keep dts increasing
    int videoIndex = -1;
    int64_t offset = AV_NOPTS_VALUE;  // AV_TIME_BASE units: the first picture kept becomes 0
    double startTime = 0;

    auto fail = [&](const std::string& why) {
        error = why;
        return false;
    };

    int result = avformat_open_input(&input, source.c_str(), nullptr, nullptr);
    if (result < 0) {
        av_packet_free(&packet);
        return fail("can't open " + source + ": " + AvError(result));
    }
    do {
        if ((result = avformat_find_stream_info(input, nullptr)) < 0) {
            fail("can't read the streams: " + AvError(result));
            break;
        }
        startTime = input->start_time != AV_NOPTS_VALUE ? input->start_time / static_cast<double>(AV_TIME_BASE) : 0;
        if ((result = avformat_alloc_output_context2(&output, nullptr, nullptr, destination.c_str())) < 0 || !output) {
            fail("can't write that kind of file: " + AvError(result));
            break;
        }
        videoIndex = av_find_best_stream(input, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (videoIndex >= 0 && (input->streams[videoIndex]->disposition & AV_DISPOSITION_ATTACHED_PIC)) videoIndex = -1;
        map.assign(input->nb_streams, -1);
        done.assign(input->nb_streams, false);
        firstDts.assign(input->nb_streams, AV_NOPTS_VALUE);
        for (unsigned i = 0; i < input->nb_streams; ++i) {
            const AVStream* in = input->streams[i];
            const AVMediaType type = in->codecpar->codec_type;
            if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO && type != AVMEDIA_TYPE_SUBTITLE) continue;
            if (in->disposition & AV_DISPOSITION_ATTACHED_PIC) continue;
            // Only what the container can hold (an MP4 takes no ASS subtitles, say).
            if (avformat_query_codec(output->oformat, in->codecpar->codec_id, FF_COMPLIANCE_NORMAL) != 1) continue;
            AVStream* out = avformat_new_stream(output, nullptr);
            if (!out || avcodec_parameters_copy(out->codecpar, in->codecpar) < 0) {
                fail("out of memory");
                break;
            }
            out->codecpar->codec_tag = 0;
            out->time_base = in->time_base;
            out->disposition = in->disposition;
            av_dict_copy(&out->metadata, in->metadata, 0);
            map[i] = out->index;
        }
        if (!error.empty()) break;
        if (output->nb_streams == 0) {
            fail("none of the file's streams fits that kind of file");
            break;
        }
        av_dict_copy(&output->metadata, input->metadata, 0);
        if (!(output->oformat->flags & AVFMT_NOFILE)) {
            if ((result = avio_open(&output->pb, destination.c_str(), AVIO_FLAG_WRITE)) < 0) {
                fail("can't write " + destination + ": " + AvError(result));
                break;
            }
            opened = true;
        }
        AVDictionary* options = nullptr;
        av_dict_set(&options, "avoid_negative_ts", "make_zero", 0);
        result = avformat_write_header(output, &options);
        av_dict_free(&options);
        if (result < 0) {
            fail("can't start the file: " + AvError(result));
            break;
        }

        // From the keyframe at or before `from` (stream copy can't start between keyframes).
        const auto ts = static_cast<int64_t>((from + startTime) * AV_TIME_BASE);
        avformat_seek_file(input, -1, INT64_MIN, ts, ts, 0);
        bool keyframeSeen = videoIndex < 0;
        const double span = std::max(0.001, to - from);
        double lastReport = -1;
        for (;;) {
            if (cancel) {
                fail("cancelled");
                break;
            }
            result = av_read_frame(input, packet);
            if (result < 0) break;  // the end
            const int index = packet->stream_index;
            if (index < 0 || index >= static_cast<int>(map.size()) || map[index] < 0 || done[index]) {
                av_packet_unref(packet);
                continue;
            }
            const AVStream* in = input->streams[index];
            const int64_t when = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            const double seconds = when != AV_NOPTS_VALUE ? when * av_q2d(in->time_base) - startTime : from;
            if (index == videoIndex && !keyframeSeen) {
                if (!(packet->flags & AV_PKT_FLAG_KEY)) {
                    av_packet_unref(packet);
                    continue;
                }
                keyframeSeen = true;
            }
            if (seconds > to) {
                done[index] = true;
                av_packet_unref(packet);
                bool all = true;
                for (size_t i = 0; i < map.size(); ++i) all = all && (map[i] < 0 || done[i]);
                if (all) break;
                continue;
            }
            if (!keyframeSeen) {  // sound before the first picture: not kept
                av_packet_unref(packet);
                continue;
            }
            if (offset == AV_NOPTS_VALUE) {
                offset = static_cast<int64_t>(std::floor((std::min(seconds, from) + startTime) * AV_TIME_BASE));
            }
            if (seconds + startTime < offset / static_cast<double>(AV_TIME_BASE) - 1e-6 && index != videoIndex) {
                av_packet_unref(packet);
                continue;
            }
            // Everything moves so the range starts at 0.
            const int64_t shift = av_rescale_q(offset, AV_TIME_BASE_Q, in->time_base);
            if (packet->pts != AV_NOPTS_VALUE) packet->pts -= shift;
            if (packet->dts != AV_NOPTS_VALUE) packet->dts -= shift;
            AVStream* out = output->streams[map[index]];
            av_packet_rescale_ts(packet, in->time_base, out->time_base);
            packet->stream_index = out->index;
            packet->pos = -1;
            if ((result = av_interleaved_write_frame(output, packet)) < 0) {
                fail("can't write: " + AvError(result));
                break;
            }
            const double fraction = std::clamp((seconds - from) / span, 0.0, 1.0);
            if (progress && fraction - lastReport >= 0.01) {
                lastReport = fraction;
                progress(fraction);
            }
        }
        if (!error.empty()) break;
        if ((result = av_write_trailer(output)) < 0) {
            fail("can't finish the file: " + AvError(result));
            break;
        }
        ok = true;
    } while (false);

    av_packet_free(&packet);
    if (output) {
        if (opened) avio_closep(&output->pb);
        avformat_free_context(output);
    }
    avformat_close_input(&input);
    if (!ok) {
        std::error_code ec;
        std::filesystem::remove(std::filesystem::u8path(destination), ec);
    } else if (progress) {
        progress(1);
    }
    return ok;
}

std::vector<uint8_t> EncodePng(const uint8_t* rgba, int width, int height, int stride, bool bottomUp, std::string& error) {
    std::vector<uint8_t> bytes;
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_PNG);
    if (!encoder) {
        error = "no PNG encoder";
        return bytes;
    }
    AVCodecContext* codec = avcodec_alloc_context3(encoder);
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    if (!codec || !frame || !packet) {
        error = "out of memory";
    } else {
        codec->width = width;
        codec->height = height;
        codec->pix_fmt = AV_PIX_FMT_RGB24;
        codec->time_base = {1, 1};
        int result = avcodec_open2(codec, encoder, nullptr);
        if (result >= 0) {
            frame->format = AV_PIX_FMT_RGB24;
            frame->width = width;
            frame->height = height;
            result = av_frame_get_buffer(frame, 0);
        }
        if (result >= 0) {
            for (int y = 0; y < height; ++y) {  // RGBA to RGB, the top row first
                const uint8_t* from = rgba + static_cast<size_t>(bottomUp ? height - 1 - y : y) * stride;
                uint8_t* to = frame->data[0] + static_cast<size_t>(y) * frame->linesize[0];
                for (int x = 0; x < width; ++x) {
                    to[x * 3 + 0] = from[x * 4 + 0];
                    to[x * 3 + 1] = from[x * 4 + 1];
                    to[x * 3 + 2] = from[x * 4 + 2];
                }
            }
            result = avcodec_send_frame(codec, frame);
        }
        if (result >= 0) result = avcodec_send_frame(codec, nullptr);
        while (result >= 0) {
            result = avcodec_receive_packet(codec, packet);
            if (result < 0) break;
            bytes.insert(bytes.end(), packet->data, packet->data + packet->size);
            av_packet_unref(packet);
        }
        if (bytes.empty()) error = "can't encode the PNG: " + AvError(result);
    }
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&codec);
    return bytes;
}

}  // namespace kaa
