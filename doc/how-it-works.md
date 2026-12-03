# How KAAPlay works

The technical description: how it decodes, draws and keeps time, how it is built and tested.
The [README](../README.md) says what it is and how to install it.

Video player for KAA: FFmpeg decodes in C++, and a web page (WebView2, through
[uniapi](https://github.com/bouncyball-git/uniapi)) shows the pictures and plays the sound.

## How it works

```
 C++ (src/)                                          the page (web/)
 ┌───────────────────────────────┐                   ┌──────────────────────────────────┐
 │ demux thread   av_read_frame  │                   │                                  │
 │   ├─ video packets ─► video   │  "video" stream   │ renderer.js  WebGL2: Y/U/V (or   │
 │   │    thread: decode (D3D11VA│ ── YUV planes ──► │   NV12/P010) textures, YUV→RGB   │
 │   │    if possible) → slot    │  zero-copy shared │   in the shader                  │
 │   └─ audio packets ─► audio   │  memory, 6 slots  │                                  │
 │        thread: decode, resam- │  "audio" stream   │ audio.js + audio-worklet.js      │
 │        ple to stereo float    │ ── PCM chunks ──► │   plays the sound; its output is │
 │        at the page's rate     │  32 slots         │   the master clock               │
 └───────────────────────────────┘                   │ player.js  each display refresh: │
                                                     │   the latest picture that is due │
                                                     └──────────────────────────────────┘
```

- **Native video under the page (Windows, the default).** A picture the GPU decoded (D3D11VA)
  never leaves the GPU: C++ keeps the decoder's texture, the D3D11 video processor converts and
  scales it into a swap chain that uniapi puts under the page (`Window::setUnderlay`), and the
  page, transparent over it, draws only the controls and bitmap subtitles. The page still decides
  which picture shows when (its sound is the clock): the slot it gets carries the picture's id
  (`meta.native`), and showing it sends a "present" event. Software-decoded pictures (and steps
  from the step cache) go the page's way below; `--video=web` sends every picture that way.
  Saved frames come from the same video processor as the screen.
- **HDR (PQ and HLG).** Drawn natively by shaders of KAAPlay's own (`src/native_hdr_windows.cpp`):
  to a screen in HDR mode (Windows' "Use HDR") as HDR10, a 10-bit PQ BT.2020 swap chain with the
  picture's mastering metadata, PQ untouched, HLG through its OOTF (1000 nits); to an SDR screen
  tone mapped: BT.2390's EETF on the brightness in PQ from the source's peak (MaxCLL, else the
  mastering display's, else 1000 nits) down to SDR white (203 nits), BT.2020 to 709 with
  out-of-gamut colours desaturated, BT.1886. The page's WebGL shader tone maps the same way, so
  software-decoded HDR and stepped frames look alike. `--hdr=on|off` forces HDR10 or tone mapping.
- **Zero-copy frames.** Decoded pictures go straight into uniapi stream slots (shared memory with
  the page). The page uploads them to textures and hands the slot back. A slot the page still
  holds stops the decoder, so how far C++ decodes ahead depends only on how many slots there are.
- **Planar YUV, not RGB.** 4:2:0 is 1.5 bytes per pixel, not 4. The shader converts with the
  picture's own matrix (BT.601, 709 or 2020) and range (limited or full). 10- and 12-bit video
  stays at full precision through 16-bit textures (`EXT_texture_norm16`).
- **Hardware decoding, per file.** Each file is decoded on the first GPU path that can decode it:
  on Windows D3D11VA (drawn natively), then CUDA (NVIDIA's NVDEC), then Vulkan, then DXVA2 where
  there is no D3D11VA; VA-API, CUDA, Vulkan on Linux; VideoToolbox on macOS; software when none
  can. Which one can depends on the GPU and on the stream (codec, profile, bit depth, chroma), and
  a decoder only says so when it decodes: each is tried on the file's first packets (kept and
  played again), the trial ending as soon as the GPU is refused. AV1 goes to FFmpeg's own `av1`
  decoder for the GPU (the default, dav1d, is software only). FFV1 stays in software (Vulkan's
  compute decoder is slower than the CPU). The CUDA and Vulkan devices are made in the background
  at the start. Measured on an RTX 4070 Ti SUPER: H.264 8-bit, HEVC up to 10-bit, VP9, AV1 and
  MPEG-2 on D3D11VA; HEVC 12-bit and 4:4:4, MPEG-4 Part 2 and MJPEG on CUDA; ProRes on Vulkan;
  H.264 10-bit and 4:2:2, HEVC 4:2:2, DNxHD, Theora and FFV1 in software (no GPU path for them).
  Pictures from CUDA and Vulkan are copied from the GPU for the page; 4:2:2, 4:4:4 and 12-bit
  keep their chroma and depth.
- **A/V sync in the page.** The AudioWorklet reports which media time it is rendering at which
  context frame, and `getOutputTimestamp()` turns that into the time being heard now. Pictures
  are shown on `requestAnimationFrame` (vsync) against that clock. Files without sound use a
  wall clock.
- **Serials.** Opening a file or seeking starts a new serial. The decoder threads, the UI
  thread and the page all drop anything that carries an older one, so seeks take effect at once
  and nothing stale is ever shown.

Measured on this machine (RTX-class GPU, WebView2, 1080p/720p test clips): the audio clock and
the timestamp of the picture on screen agree to within ±3 ms. Exact seeks take 30–150 ms with
hardware decoding.

## Building

One `build` folder: `build/release` (the default) and `build/debug`. The release has no self-test:
none of its code, nor its switches (`--selftest`, `--remote-debugging-port`), and `web/` is
embedded without its `// #if TESTS` regions. The debug build (unoptimised) carries them all.
CMake downloads [uniapi](https://github.com/bouncyball-git/uniapi) at the commit `KAAPLAY_UNIAPI_PIN`
in `CMakeLists.txt` pins: change it to take a newer one, and every build folder follows at its next
build. `-Uniapi <which>` (`--uniapi=<which>` on macOS and Linux) builds with another: a commit,
tag or branch (`-Uniapi main`: the newest, fetched again at each build), or a local checkout's
folder (`-Uniapi D:\devel\uniapi`: its changes show at once). A build without it is back on the
pin.

### Windows

Requirements: Visual Studio 2022 or Build Tools with "Desktop development with C++", and the
WebView2 Runtime (preinstalled on Windows 11).

```
.\build.ps1                       # the release, into build\release (first time: downloads FFmpeg 8.1 LGPL, ~40 MB)
.\build.ps1 run -- C:\Videos\clip.mkv
.\build.ps1 -Debug                # the debug build, into build\debug
.\build.ps1 -Debug test           # the debug build, then the self-test (silent; see Testing)
.\build.ps1 -Debug clean build
.\build.ps1 -Uniapi main          # with uniapi's newest main (its pin otherwise)
.\build.ps1 -Uniapi D:\devel\uniapi   # with a local uniapi checkout
```

FFmpeg comes from [BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds) (LGPL, shared).
To use another build, pass `-DFFMPEG_ROOT=<folder with include\, lib\, bin\>` to CMake. Its
DLLs are copied next to `kaaplay.exe`.

### macOS and Linux

```
./build.sh                        # the release, into build/release
./build.sh run -- ~/Videos/clip.mkv
./build.sh --debug test           # the debug build, then the self-test
./build.sh --clean                # deletes build/release first: a clean build
./build.sh --gtk=3                # Linux: on GTK 3 (auto: GTK 4 when installed)
./build.sh --uniapi=main          # with uniapi's newest main (--uniapi=../uniapi: a local checkout)
```

FFmpeg's development files are found through pkg-config; `build.sh`'s head lists the packages
(Homebrew, Arch/Manjaro, Debian/Ubuntu). Pictures are drawn by the page there (WebGL): the native
output under the page and its HDR10 are Windows-only so far. Not tried on these platforms yet.

## Using it

```
kaaplay [file] [--hwdec=auto|no|d3d11va|dxva2|cuda|vulkan|vaapi|...] [--video=native|web] [--hdr=auto|on|off] [--mute]
        [--profile=<folder>] [--devtools]
kaaplay --selftest=<folder> | --remote-debugging-port=9222     (the debug build only)
```

Files can also be dropped on the window or opened with **O**. The window always opens at its
smallest size, 1280×720 (it does not remember its last size or place), and fits each video's shape: its picture area takes the video's aspect (as wide as it was, smaller
where that wouldn't fit the screen), so there are no bars. It is then resized freely, the picture
centred in it; a right click gives it the video's shape again. Not in full screen or maximised. It is never smaller
than 1280×720 (its controls' row needs 1059 px of the width): a video too tall for that gets bars
beside it, one too wide a wider window where the screen has room, else bars above and below.
The transport is |< [ < ▶ > ] >|, as in MLVRaw Lab: previous clip in the folder, set the in point,
one frame back, play, one frame on, set the out point, next clip (a point set lights its button
blue). The range works as MLVRaw Lab's: the whole file until a point is set, then painted solid in
the seek bar, in the progress's own blue: the in point alone, from it to the end; with the out
point, from in to out; outside it no blue, and the playhead's knob stays shown. A point never
passes the other (it stops at it). Alt+click on [ or ] puts that point back to the file's edge;
a double-click on either (or \) clears the range. After the transport: Repeat (pressed while on);
then the timecode, as MLVRaw Lab's: HH:MM:SS:FF of the picture shown, and of the whole
(HH:MM:SS.mmm for sound only). Centred between it and the mute
button, the playback speed, its value above a slim wheel as in MLVRaw Lab (¼× to 4×, the sound
keeps its pitch): drag the wheel (Ctrl: finer; it snaps to 1×), or scroll it (whole speeds
above 1×, quarters below; Ctrl: quarters and tenths); double-click it or click the value for 1×.
On the right, before the settings, the volume between its level meters: the left channel above
it, the right below. The settings button (gear) has the audio and subtitle tracks and saving; its HELP heading (or **?**) shows the keys (Esc or a click outside closes them), and ABOUT below it the about box (the version, the dedication to KAA, the video output, the page's drawing (WebGL2), FFmpeg's and the web engine's versions (on Linux also WebKitGTK's API and GTK: API 6.0, GTK 4 or API 4.1, GTK 3), the copyright; over the player, nothing dimmed; Esc or a click outside closes it):

| Key | |
|---|---|
| Space, K | play / pause (a click on the picture too) |
| ← / → | back / forward 5 s (Shift: 1 s) |
| J / L | back / forward 10 s |
| , / . | one frame back / on (pauses; stepping back again is instant, from the step cache) |
| P / N | previous / next clip in the folder (natural order: clip2 before clip10) |
| - / = / Backspace | slower / faster / normal speed (the speed wheel's steps) |
| [ / ] / \ | in point / out point (plays round between them) / clear (or double-click [ or ]) |
| R | repeat: at the end, play again from the start (or the in point) |
| A / C | next audio track / next subtitles (and off) |
| ↑ / ↓ | volume (the mouse wheel too, beside the picture) |
| mouse wheel on the picture | zoom in / out around the pointer (2^¼ a notch), stopping at the fit and at 1:1 on the way past; up to 800 % |
| right click on the picture | fit ↔ 1:1 (one video pixel per screen pixel), the clicked point staying under the pointer; and the window takes the video's shape again (also from a right click on the bars beside the picture) |
| drag the picture | moves a picture larger than the window (the hand cursor) |
| M | mute |
| F, double click | full screen (Esc leaves it) |
| 0–9 | jump to 0 %–90 % |
| Home / End | start / end |
| Ctrl+S | save the frame shown (with its subtitle) as PNG, at the video's size |
| Ctrl+E | export the in–out range into a new file: packets copied, no re-encoding |
| I | info: codecs, decoder, frame rate, skipped pictures, clock, renderer |
| O, Ctrl+O | open |

Dragging the seek bar uses keyframe seeks while moving. When you let go, it seeks to the exact
picture.

- **Subtitles.** Bitmap subtitles (PGS, DVB, DVD) travel in the video slot right after the
  picture they start on, and are drawn over it on the GPU. Text subtitles (SubRip, ASS, WebVTT,
  mov_text) come as events ahead of their time and show as text over the picture; ASS styling is
  dropped. A track marked default or forced is chosen at the start. An exact seek first reads
  the subtitles of the 10 s before its target, so one that began earlier still shows.
- **The volume and its meters** share one scale: 30 dots, 1.5 dB each from −36 dB, 0 dB after the
  24th (under the last six). The volume is in dB on it: its knob at 0 dB (the default) sits right
  under the meters' 0 dB, where a small mark is; to the left down to off, to the right up to about
  +9 dB of gain (↑ ↓ and the wheel beside the picture: 1.5 dB steps; a double-click on the knob: back to 0 dB). The meters show the level after the volume (and
  before the mute, so they move when muted too): green up to −9 dB, then two dots each yellow
  (−9 to −6), amber (−6 to −3) and orange (−3 to 0); over 0 dB, five hot dots as far as the level
  reaches, and the last, the clip dot, lit by any sample over full scale and held 1.5 s. The peak
  is held a moment as a white dot.
- **Hidden or minimised**: no pictures are converted or sent, and only reference pictures are
  decoded, kept level with the sound by the page's clock; the sound goes on.
- **Falling behind** (heavy video, a speed above 1×): pictures whose time has passed are dropped
  before they're copied from the GPU, and for a second after one, only reference pictures are
  decoded, so the pictures catch up and the sound never waits. After a seek or a speed change
  the sound waits for the first picture (and two more ready, at most a second), so they start
  together.
- **The GPU lost** (a driver crash or update): the picture comes back when the GPU does; lost
  three times in a minute, or not back within 3 s, drawing moves to the CPU (slower, same colours).
- **Exporting a range** starts at the keyframe at or before the in point (stream copy can't cut
  between keyframes) and keeps every stream the container can hold.

`--video=web` draws every picture in the page (WebGL), as before the native output; `native` (the
default) draws hardware-decoded pictures under the page where it can (Windows; elsewhere the page
draws them). `--hdr` (native HDR video): `auto` gives a screen in HDR mode HDR10 and tone maps for
an SDR one, `on` always HDR10 (Windows then maps it to an SDR screen itself, by clipping), `off`
always tone mapped. `--mute` plays nothing audible without touching the saved volume. `--profile=<folder>` gives the
web engine a profile of its own (settings, storage), so a second instance can run beside the first
(and, in the debug build, its own `--remote-debugging-port`). `--devtools` enables F12; in
the console, `kaaplay` holds the player's state and functions. `--remote-debugging-port` (debug
build) lets tools drive the page over the DevTools protocol.

## Testing

`.\build.ps1 -Debug test` (`./build.sh --debug test`) runs `kaaplay --selftest=build/debug/selftest`
in the debug build: the program writes its own test
clips with FFmpeg's encoders (`src/testing.cpp`: MPEG-2 with B-frames, AAC, a DVD and a SubRip
track; FFV1 10-bit; ProRes 4:2:2 10-bit; 641×361 4:4:4; FLAC; a broken file), then the page
(`web/selftest.js`) plays them through every feature, silently, with its own profile. Each
picture carries its frame number as blocks, so the test reads back from the GPU which picture is
shown. It checks:

- sync (the sound's clock minus the shown picture's time), at 1×, 2×, 4× and 0.5×; the speed
  wheel's steps (scroll, drag, click, double-click) and its limits;
- the pixels against FFmpeg's own conversion of the same picture, on the GPU, after the GPU was
  lost and restored, and on the CPU renderer; 8-bit, 10-bit, 4:2:2, 4:4:4, odd sizes;
- exact seeks and frame stepping, by key and by the buttons (the frame number shown), pause,
  in–out looping, repeat, the end; previous and next clip in the folder; the controls' layout;
- bitmap and text subtitles at their times, switching tracks;
- the saved PNG (read back by FFmpeg: the picture shown) and the exported range (its streams and
  length);
- hidden playback, an unreadable file, and scrubbing and switching files quickly.

It writes `report.json` (every step's measurements) and `summary.txt`; the exit code is 0 when
every step passed. The release (CMake `-DKAAPLAY_TESTS=OFF`, the default) has none of it: the C++
and its switches are left out, and `web/` is embedded without its `// #if TESTS` regions and `// #file TESTS`
files (`cmake/strip_tests.cmake`, from MLVRaw Lab).

Measured here (RTX-class GPU, WebView2 158): sync within ±8 ms (0.1 ms on average) at 25 fps;
pixels within 1 of FFmpeg's on 99 % of the picture (GPU), mean difference 0.03; exact seeks
45–60 ms; a step back that needs decoding 45 ms, from the cache 30–35 ms.

## Layout

```
web/snake.svg       the welcome screen's and About's snake (turquoise, scaled, embossed)
assets/kaaplay.svg  the icon (the snake from SVG Repo's "snake-tongue", white on the player's blue);
                    kaaplay.ico is it at 16 to 256 px (rendered from the SVG, for Windows)
src/main.cpp        the app: window, what the page can call, command line, saving and exporting
src/player.cpp      Player and its Session: demux, decode, hardware, conversion, seeking, subtitles,
                    the step cache, speed, hidden playback
src/tempo.cpp       speed without changing pitch (FFmpeg's atempo filter)
src/export.cpp      the in–out range copied into a new file; PNG encoding
src/folder.cpp      the clips beside the open one (previous, next), the media extensions
src/slot_pool.cpp   hands uniapi stream slots (UI thread only) to the decoder threads
src/native_hdr_windows.cpp  HDR pictures: HDR10 out, or tone mapped (BT.2390) to SDR
src/native_video_windows.cpp  pictures under the page: D3D11 device shared with the decoder,
                    the video processor, the swap chain set as uniapi's underlay (native_video_none.cpp
                    elsewhere)
src/testing.cpp     the self-test's clips and reference decoding (development builds)
web/player.js       the page: streams, clock, picture loop, controls, menu
web/renderer.js     WebGL2 YUV renderer, subtitle overlay, readback
web/renderer-cpu.js the CPU renderer; renderer-host.js picks one and handles a lost GPU
web/color.js        YUV to RGB matrices; bitmap subtitles out of a slot
web/subtitles.js    text subtitles by the clock
web/audio.js        AudioContext, worklet, the clock and the meters
web/audio-worklet.js  the sound output (audio thread)
web/selftest.js     the self-test (development builds)
```
