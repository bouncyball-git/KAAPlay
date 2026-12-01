#pragma once

// Tempo: plays stereo float sound faster or slower without changing its pitch, through FFmpeg's
// atempo filter (chained for rates outside 0.5 to 2, where one instance sounds best).
//
// The media time of what comes out is counted from the first sample put in since reset():
// output sample k is at basePts + k × rate / sampleRate. The filter's own delay (a few tens of
// milliseconds of its window) is not taken off; at other speeds than 1 that is close enough.

#include <cstdint>
#include <string>
#include <vector>

struct AVFilterGraph;
struct AVFilterContext;
struct AVFrame;

namespace kaa {

class Tempo {
public:
    Tempo() = default;
    ~Tempo();
    Tempo(const Tempo&) = delete;
    Tempo& operator=(const Tempo&) = delete;

    // A filter for `rate` at `sampleRate`; false (and why) if FFmpeg can't make one.
    bool setUp(double rate, int sampleRate, std::string& error);
    // Forgets what it holds (a seek); the next input starts the media time again.
    void reset();
    // Feeds `frames` interleaved stereo samples whose first is at media time `pts`; appends what
    // comes out to `out` and returns the media time of its first sample appended (or of the next
    // one, if none came out).
    double process(const float* samples, int frames, double pts, std::vector<float>& out);

    double rate() const { return rate_; }

private:
    void destroy();

    AVFilterGraph* graph_ = nullptr;
    AVFilterContext* source_ = nullptr;
    AVFilterContext* sink_ = nullptr;
    AVFrame* frame_ = nullptr;
    double rate_ = 1;
    int sampleRate_ = 0;
    bool started_ = false;
    double basePts_ = 0;
    int64_t produced_ = 0;
};

}  // namespace kaa
