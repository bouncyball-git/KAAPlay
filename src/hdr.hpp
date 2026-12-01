#pragma once

// What a picture says about HDR, for both outputs (NativeVideo's shaders, the page's WebGL one).

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>

namespace kaa {

// "pq", "hlg", or nullptr for SDR.
inline const char* HdrTransfer(const AVFrame* frame) {
    if (!frame) return nullptr;
    if (frame->color_trc == AVCOL_TRC_SMPTE2084) return "pq";
    if (frame->color_trc == AVCOL_TRC_ARIB_STD_B67) return "hlg";
    return nullptr;
}

// The source's peak in nits, what tone mapping brings down to SDR white: MaxCLL, else the
// mastering display's peak, else 1000 (HLG: 1000, its nominal display).
inline float HdrPeak(const AVFrame* frame) {
    if (frame->color_trc == AVCOL_TRC_ARIB_STD_B67) return 1000;
    if (const AVFrameSideData* side = av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) {
        const auto* light = reinterpret_cast<const AVContentLightMetadata*>(side->data);
        if (light->MaxCLL > 0) return std::clamp(static_cast<float>(light->MaxCLL), 100.0f, 10000.0f);
    }
    if (const AVFrameSideData* side = av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA)) {
        const auto* master = reinterpret_cast<const AVMasteringDisplayMetadata*>(side->data);
        if (master->has_luminance && master->max_luminance.den) {
            return std::clamp(static_cast<float>(av_q2d(master->max_luminance)), 100.0f, 10000.0f);
        }
    }
    return 1000;
}

}  // namespace kaa
