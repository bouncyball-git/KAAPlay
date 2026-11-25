# KAAPlay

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

- **Zero-copy frames.** Decoded pictures go straight into uniapi stream slots (shared memory with
  the page). The page uploads them to textures and hands the slot back. A slot the page still
  holds stops the decoder, so how far C++ decodes ahead depends only on how many slots there are.
- **Planar YUV, not RGB.** 4:2:0 is 1.5 bytes per pixel, not 4. The shader converts with the
  picture's own matrix (BT.601, 709 or 2020) and range (limited or full). 10- and 12-bit video
  stays at full precision through 16-bit textures (`EXT_texture_norm16`).
- **Hardware decoding.** D3D11VA on Windows (DXVA2, then software, as fallbacks; VA-API or CUDA
  on Linux; VideoToolbox on macOS). Pictures come back from the GPU as NV12 or P010, which the
  page draws as they are.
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

## Building (Windows)

Requirements: Visual Studio 2022 or Build Tools with "Desktop development with C++", and the
WebView2 Runtime (preinstalled on Windows 11). uniapi is taken from `../uniapi` when it is
there, otherwise from GitHub.

```
.\build.ps1                 # configure + build into build\  (first time: downloads FFmpeg 8.1 LGPL, ~40 MB)
.\build.ps1 run -- C:\Videos\clip.mkv
.\build.ps1 clean build -Config Debug
```

FFmpeg comes from [BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds) (LGPL, shared).
To use another build, pass `-DFFMPEG_ROOT=<folder with include\, lib\, bin\>` to CMake. Its
DLLs are copied next to `KAAPlay.exe`.

Linux and macOS: FFmpeg's development packages are found through pkg-config
(`libavformat-dev libavcodec-dev libswscale-dev libswresample-dev`), then `cmake -S . -B build
&& cmake --build build`. These platforms haven't been tried yet.

## Using it

```
KAAPlay [file] [--hwdec=auto|no|d3d11va|dxva2|cuda|vaapi|...] [--devtools] [--remote-debugging-port=9222]
```

Files can also be dropped on the window or opened with **O**. The window remembers where it was.

| Key | |
|---|---|
| Space, K | play / pause (a click on the picture too) |
| ← / → | back / forward 5 s (Shift: 1 s) |
| J / L | back / forward 10 s |
| ↑ / ↓, mouse wheel | volume |
| M | mute |
| F, double click | full screen (Esc leaves it) |
| 0–9 | jump to 0 %–90 % |
| Home / End | start / end |
| I | info: codecs, decoder, frame rate, skipped pictures, clock |
| O, Ctrl+O | open |

Dragging the seek bar uses keyframe seeks while moving. When you let go, it seeks to the exact
picture.

`--devtools` enables F12. In the console, `kaaplay` holds the player's state.
`--remote-debugging-port` lets tools drive the page over the DevTools protocol.

## Layout

```
src/main.cpp        the app: window, what the page can call, command line
src/player.cpp      Player and its Session: demux, decode, hardware, conversion, seeking
src/slot_pool.cpp   hands uniapi stream slots (UI thread only) to the decoder threads
web/player.js       the page: streams, clock, picture loop, controls
web/renderer.js     WebGL2 YUV renderer
web/audio.js        AudioContext, worklet and the clock
web/audio-worklet.js  the sound output (audio thread)
```

## Not done yet

- Subtitles, and choosing among audio or video tracks (the best of each is played).
- HDR tone mapping (PQ and HLG play, but washed out), and rotation metadata.
- More than two channels: everything is mixed down to stereo.
- Cover art in audio files is not shown.
