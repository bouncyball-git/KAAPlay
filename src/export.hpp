#pragma once

// Exports: a range of a file copied into a new one (no re-encoding), and a picture as PNG.

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace kaa {

// Copies `from` to `to` seconds of `source` into `destination` (its container from the extension),
// every stream the container can hold, packets as they are: lossless and fast, but it starts at
// the keyframe at or before `from`. `progress` gets 0..1 now and then. False and why on failure (the
// half-written file is removed).
bool ExportRange(const std::string& source, const std::string& destination, double from, double to,
                 const std::function<void(double)>& progress, const std::atomic<bool>& cancel, std::string& error);

// RGBA pixels (rows `stride` bytes apart, bottom row first when `bottomUp`) as a PNG file's bytes
// (RGB, no alpha). Empty and why on failure.
std::vector<uint8_t> EncodePng(const uint8_t* rgba, int width, int height, int stride, bool bottomUp, std::string& error);

}  // namespace kaa
