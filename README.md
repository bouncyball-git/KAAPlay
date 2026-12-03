<img src="web/snake.svg" width="190" align="left" alt="">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="doc/title-dark.svg">
  <img src="doc/title-light.svg" width="300" alt="KAAPlay, dedicated to KAA">
</picture>

KAAPlay is a video player. It plays nearly any video or audio file (FFmpeg decodes it), on the
GPU where the GPU can, and draws the picture straight from the GPU under a light, modern
interface (a web page, through [uniapi](https://github.com/bouncyball-git/uniapi)).

<br clear="left">

![KAAPlay playing a video](doc/screenshot.jpg)

- **Plays nearly everything**: H.264, HEVC, AV1, VP9, MPEG-2, ProRes, DNxHD and more; 8 to 12 bits,
  4:2:0 to 4:4:4; with their sound and their subtitles, text and bitmap (DVD, Blu-ray).
- **On the GPU**: each file on the first of the GPU's decoders that can decode it (D3D11VA, CUDA,
  Vulkan), the picture drawn from the GPU as it is; the CPU only where no GPU can.
- **HDR** (PQ, HLG): HDR10 to a screen in HDR mode, tone mapped to an SDR one.
- **Frame by frame**: exact seeks, one frame back or on, a full timecode (HH:MM:SS:FF).
- **In and out points**: play round a range, or export it to a new file without re-encoding.
- **Speed** ¼× to 4×, the sound keeping its pitch.
- **Sound**: volume in dB up to +9 dB, with level meters that show it and its clipping.
- **Save a frame** as PNG; previous and next clip in the folder; the window takes each video's
  shape.

`?` in the player shows its keys; the gear's About, the version and what draws the picture.

## Installing

KAAPlay is built from its source: CMake downloads what it needs (uniapi, and on Windows FFmpeg).

### Windows

Windows 10 or 11, 64-bit. You need [Git](https://git-scm.com/) and
[Visual Studio 2022 or its Build Tools](https://visualstudio.microsoft.com/downloads/) with
"Desktop development with C++". The WebView2 Runtime it draws with comes with Windows 11 (and
with Windows 10's updates).

```powershell
git clone https://github.com/bouncyball-git/KAAPlay.git
cd KAAPlay
.\build.ps1                       # builds build\release\kaaplay.exe (the first time, downloads FFmpeg: ~40 MB)
.\build.ps1 run                   # and starts it
```

To hand it out, or take it to another PC, pack it into one zip:

```powershell
.\build.ps1 package               # -> build\KAAPlay-<version>-windows-x64.zip (~57 MB)
```

The zip holds one folder: `kaaplay.exe`, the FFmpeg libraries it uses, the Visual C++ runtime, and
the licenses (KAAPlay's GPL-3.0, FFmpeg's LGPL-3.0). Unzip it anywhere and run `kaaplay.exe`:
nothing to install. `kaaplay.exe` and the FFmpeg libraries are packed with
[UPX](https://upx.github.io/) (its latest release, downloaded once): the folder is 58 MB instead
of 157 MB.

Or install it into a folder of your choice (the same files, in its `bin`):

```powershell
cmake --install build\release --prefix "$env:LOCALAPPDATA\Programs\KAAPlay"   # -> ...\KAAPlay\bin\kaaplay.exe
```

### macOS and Linux

You need CMake, a C++17 compiler, pkg-config and FFmpeg's development files (FFmpeg 6.0 or
newer), and on Linux GTK and WebKitGTK:

```sh
brew install cmake ninja pkg-config ffmpeg                                  # macOS (Homebrew)
sudo pacman -S cmake ninja pkgconf ffmpeg gtk4 webkitgtk-6.0                # Arch, Manjaro
sudo apt install cmake ninja-build pkg-config libavformat-dev libavcodec-dev \
    libavfilter-dev libavutil-dev libswscale-dev libswresample-dev \
    libgtk-4-dev libwebkitgtk-6.0-dev                                       # Debian, Ubuntu
```

Where there is no GTK 4.10+ with WebKitGTK 6.0 (Ubuntu 22.04), GTK 3 with WebKitGTK 4.1 does:
`libgtk-3-dev libwebkit2gtk-4.1-dev` instead of the last two. `build.sh` looks for one of the
two before it configures, and says what to install.

FFmpeg 6.0 or newer is in Ubuntu 24.04's and Debian 13's packages. Ubuntu 22.04's (FFmpeg 4.4)
and Debian 12's (5.1) are too old: there KAAPlay builds with a newer FFmpeg from another source
of packages, or one built from its source (its `lib/pkgconfig` folder in `PKG_CONFIG_PATH`).
`build.sh` checks this too, before it configures.

Then:

```sh
git clone https://github.com/bouncyball-git/KAAPlay.git
cd KAAPlay
./build.sh                                        # builds build/release/kaaplay
./build.sh run                                    # and starts it
./build.sh package                                # macOS: build/KAAPlay-<version>-macos.dmg; Linux: a .tar.gz
./build.sh install                                # Linux: into ~/.local, with its desktop file (in the
                                                  # applications menu); macOS: ~/Applications/KAAPlay.app
./build.sh install --prefix=<folder>              # elsewhere
```

The macOS package is a disk image (~21 MB) holding KAAPlay.app for macOS 14 (Sonoma) or newer, on
Apple silicon and Intel alike, with FFmpeg inside it: the app runs on Macs without Homebrew. That
FFmpeg is built from source the first time (`cmake/ffmpeg-macos.sh`, a few minutes, into
`build/ffmpeg-macos`; it needs `brew install nasm meson`): LGPL, with dav1d for AV1, and only
what KAAPlay uses. The app is signed ad hoc, so a Mac that downloaded it asks before opening it
the first time (System Settings → Privacy & Security → Open Anyway). With an Apple Developer ID
it is signed and notarized instead, and opens like any other:

```sh
KAAPLAY_SIGN_IDENTITY="Developer ID Application: <name> (<team>)" \
KAAPLAY_NOTARY_PROFILE=<profile saved by xcrun notarytool store-credentials> ./build.sh package
```

On macOS and Linux the page draws the picture (the native drawing and HDR10 are Windows-only so
far), and KAAPlay hasn't been tried there yet.

## More

[How KAAPlay works](doc/how-it-works.md): how it decodes, draws and keeps time; its options;
building it in other ways (the debug build, another uniapi); its self-test.

KAAPlay uses [FFmpeg](https://ffmpeg.org/) (LGPL; on Windows the builds of
[BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds), as shared libraries; in the macOS
package its own build, with [dav1d](https://code.videolan.org/videolan/dav1d) (BSD)) and
[uniapi](https://github.com/bouncyball-git/uniapi) (Apache-2.0).

## License

Copyright © 2026 Bouncyball

KAAPlay is free software: you can redistribute it and/or modify it under the terms of the
[GNU General Public License](LICENSE), version 3 (GPL-3.0), as published by the Free Software
Foundation. It is distributed in the hope that it will be useful, but without any warranty;
see the license for the details.
