// NativeVideo where there is none yet (macOS, Linux): never available; the page draws the pictures.

#include "native_video.hpp"

namespace kaa {

struct NativeVideo::Impl {
    std::string error = "no native video output on this platform yet";
};

NativeVideo::NativeVideo(uniapi::App&) : impl_(std::make_unique<Impl>()) {}
NativeVideo::~NativeVideo() = default;
bool NativeVideo::available() const { return false; }
const std::string& NativeVideo::error() const { return impl_->error; }
std::string NativeVideo::description() const { return {}; }
AVBufferRef* NativeVideo::device() const { return nullptr; }
bool NativeVideo::accepts(const AVFrame*) const { return false; }
uint64_t NativeVideo::keep(const AVFrame*, int) { return 0; }
void NativeVideo::show(uint64_t) {}
void NativeVideo::setRect(int, int, int, int, bool) {}
void NativeVideo::dropBefore(int) {}
void NativeVideo::dropAll() {}
void NativeVideo::setHdrMode(int) {}
bool NativeVideo::still(int, int, std::vector<uint8_t>&) { return false; }
uniapi::json NativeVideo::stats() const { return {{"presented", 0}}; }

}  // namespace kaa
