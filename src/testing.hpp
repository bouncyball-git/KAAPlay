#pragma once

// The self-test's native part (development builds only: KAAPLAY_TESTS). The page runs the test
// (web/selftest.js); this makes its clips and answers what only C++ can tell.

#include <uniapi/uniapi.hpp>

#include <string>

namespace kaa::testing {

// Writes the test clips into `folder` (made if needed), with FFmpeg's own encoders, so every
// machine makes the same ones without a camera's files:
//   main.mkv    MPEG-2 1280×720 25 fps 4:2:0 (B-frames), BT.709 limited, 8 s; AAC stereo;
//               a DVD (bitmap) subtitle track, default, and a SubRip (text) track
//   ten.mkv     FFV1 640×360 4:2:0 10-bit, 3 s, no sound
//   prores.mov  ProRes 4:2:2 10-bit 640×360, 2 s; PCM stereo
//   odd.mkv     FFV1 641×361 4:4:4 8-bit, 2 s
//   tone.flac   FLAC 44.1 kHz mono, 3 s (sound only, resampled)
//   broken.mkv  not a media file
// Every picture: a grey ramp (top), six colour patches, a bar that moves, and the frame's number
// as 12 black or white blocks (bit 0 first) at y 420..451 of 720 (scaled for smaller sizes).
// Returns {name: path}; throws std::runtime_error saying why if one can't be made.
uniapi::json MakeClips(const std::string& folder);

// The picture shown at `seconds` in `path`, decoded in software and converted by swscale to RGB
// as the page should show it (the picture's matrix and range, full-range RGB): {w, h, rgb: Bytes}.
uniapi::json ReferenceFrame(const std::string& path, double seconds);

// What a file holds: {duration, streams: [{type, codec}]}; {error} if it can't be read.
uniapi::json Probe(const std::string& path);

}  // namespace kaa::testing
