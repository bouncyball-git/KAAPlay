#include "tempo.hpp"

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
}

#include <cstring>

namespace kaa {

Tempo::~Tempo() { destroy(); }

void Tempo::destroy() {
    avfilter_graph_free(&graph_);
    source_ = nullptr;
    sink_ = nullptr;
    av_frame_free(&frame_);
}

bool Tempo::setUp(double rate, int sampleRate, std::string& error) {
    destroy();
    rate_ = rate;
    sampleRate_ = sampleRate;
    started_ = false;
    produced_ = 0;

    // atempo sounds best between 0.5 and 2: a chain of them for rates beyond.
    std::string chain;
    double rest = rate;
    while (rest > 2.0 + 1e-9) {
        chain += "atempo=2,";
        rest /= 2;
    }
    while (rest < 0.5 - 1e-9) {
        chain += "atempo=0.5,";
        rest /= 0.5;
    }
    chain += "atempo=" + std::to_string(rest) + ",aformat=sample_fmts=flt:channel_layouts=stereo";

    graph_ = avfilter_graph_alloc();
    frame_ = av_frame_alloc();
    if (!graph_ || !frame_) {
        error = "out of memory";
        return false;
    }
    const std::string sourceArgs = "sample_rate=" + std::to_string(sampleRate) +
                                   ":sample_fmt=flt:channel_layout=stereo:time_base=1/" + std::to_string(sampleRate);
    int result = avfilter_graph_create_filter(&source_, avfilter_get_by_name("abuffer"), "in", sourceArgs.c_str(),
                                              nullptr, graph_);
    if (result >= 0) {
        result = avfilter_graph_create_filter(&sink_, avfilter_get_by_name("abuffersink"), "out", nullptr, nullptr, graph_);
    }
    AVFilterInOut* outputs = avfilter_inout_alloc();
    AVFilterInOut* inputs = avfilter_inout_alloc();
    if (result >= 0 && outputs && inputs) {
        outputs->name = av_strdup("in");
        outputs->filter_ctx = source_;
        inputs->name = av_strdup("out");
        inputs->filter_ctx = sink_;
        result = avfilter_graph_parse_ptr(graph_, chain.c_str(), &inputs, &outputs, nullptr);
        if (result >= 0) result = avfilter_graph_config(graph_, nullptr);
    } else if (result >= 0) {
        result = AVERROR(ENOMEM);
    }
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    if (result < 0) {
        char text[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(result, text, sizeof text);
        error = std::string("can't change the tempo: ") + text;
        destroy();
        return false;
    }
    return true;
}

void Tempo::reset() {
    if (graph_) {
        std::string error;
        setUp(rate_, sampleRate_, error);  // atempo has no flush: a fresh filter
    }
    started_ = false;
    produced_ = 0;
}

double Tempo::process(const float* samples, int frames, double pts, std::vector<float>& out) {
    if (!started_) {
        started_ = true;
        basePts_ = pts;
        produced_ = 0;
    }
    const double firstPts = basePts_ + static_cast<double>(produced_) * rate_ / sampleRate_;
    if (!graph_ || frames <= 0) return firstPts;

    av_frame_unref(frame_);
    frame_->format = AV_SAMPLE_FMT_FLT;
    frame_->sample_rate = sampleRate_;
    frame_->nb_samples = frames;
    av_channel_layout_default(&frame_->ch_layout, 2);
    if (av_frame_get_buffer(frame_, 0) < 0) return firstPts;
    std::memcpy(frame_->data[0], samples, static_cast<size_t>(frames) * 2 * sizeof(float));
    if (av_buffersrc_add_frame_flags(source_, frame_, AV_BUFFERSRC_FLAG_KEEP_REF) < 0) return firstPts;

    while (av_buffersink_get_frame(sink_, frame_) >= 0) {
        const auto* data = reinterpret_cast<const float*>(frame_->data[0]);
        out.insert(out.end(), data, data + static_cast<size_t>(frame_->nb_samples) * 2);
        produced_ += frame_->nb_samples;
        av_frame_unref(frame_);
    }
    return firstPts;
}

}  // namespace kaa
