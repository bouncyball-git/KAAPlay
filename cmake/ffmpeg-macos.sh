#!/usr/bin/env bash
# The FFmpeg that macOS packages carry (build.sh package): built from source once, universal
# (arm64 and x86_64), for the oldest macOS KAAPlay runs on, LGPL (no GPL or nonfree parts), with
# dav1d (AV1 in software; BSD). Only what KAAPlay uses: every decoder, demuxer, muxer (export keeps
# the streams, in whatever kind of file is asked for), parser and bitstream filter; one encoder
# (PNG, for pictures); the filters src/tempo.cpp's graph takes (and those it inserts itself); no
# programs, devices or network; VideoToolbox and AudioToolbox, zlib, bzip2 and iconv of the system.
#
#   cmake/ffmpeg-macos.sh <folder> [<oldest macOS>]
#
# Into <folder>: include/, lib/ (one universal dylib per library, its install name
# @rpath/lib<name>.<major>.dylib, and lib<name>.dylib to link with), licenses/. Done once: again
# only when this script changes (or the folder is deleted). Needs nasm and meson
# (brew install nasm meson) and Xcode's command line tools.
set -euo pipefail

FFMPEG_VERSION=9.1
FFMPEG_SHA256=1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433
DAV1D_VERSION=1.5.5
DAV1D_SHA256=ca96b1d0ba3f01f55de7231d775892b64994ba061aaeeaaa4f662a390b3abf9e
ARCHS=(arm64 x86_64)

[ $# -ge 1 ] || { echo "usage: $0 <folder> [<oldest macOS>]" >&2; exit 2; }
mkdir -p "$1"
out="$(cd "$1" && pwd)"
minimum="${2:-14.0}"
script="$(cd "$(dirname "$0")" && pwd)/$(basename "$0")"
stamp="$out/.built"
# What was built: this script and the oldest macOS. The same: nothing to do.
want="$(shasum -a 256 "$script" | cut -d' ' -f1) $minimum"
if [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$want" ]; then
    exit 0
fi
for tool in nasm meson ninja pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || { echo "FFmpeg for macOS needs $tool: brew install nasm meson ninja pkg-config" >&2; exit 1; }
done
echo "==> FFmpeg $FFMPEG_VERSION with dav1d $DAV1D_VERSION (universal, macOS $minimum+, LGPL) into $out"
work="$out/work"
rm -rf "$work" "$out/include" "$out/lib" "$out/licenses" "$stamp"
mkdir -p "$work/downloads"
jobs="$(sysctl -n hw.ncpu)"

# A release's tarball, checked against its SHA-256, unpacked into $work/<name>.
fetch() {
    local url="$1" sha="$2" name="$3" file
    file="$work/downloads/$(basename "$url")"
    curl -sSfL -o "$file" "$url"
    if [ "$(shasum -a 256 "$file" | cut -d' ' -f1)" != "$sha" ]; then
        echo "$(basename "$url"): not the expected SHA-256 ($sha)" >&2; exit 1
    fi
    mkdir -p "$work/$name"
    tar -xf "$file" -C "$work/$name" --strip-components 1
}
fetch "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz" "$FFMPEG_SHA256" ffmpeg
fetch "https://downloads.videolan.org/pub/videolan/dav1d/$DAV1D_VERSION/dav1d-$DAV1D_VERSION.tar.xz" "$DAV1D_SHA256" dav1d

for arch in "${ARCHS[@]}"; do
    prefix="$work/$arch"
    flags="-arch $arch -mmacosx-version-min=$minimum"

    echo "==> dav1d ($arch)"
    # A cross file for both: meson then builds for $arch whatever this Mac is.
    cat > "$work/dav1d-$arch.ini" <<EOF
[binaries]
c = 'clang'
ar = 'ar'
strip = 'strip'
nasm = 'nasm'
[built-in options]
c_args = ['-arch', '$arch', '-mmacosx-version-min=$minimum']
c_link_args = ['-arch', '$arch', '-mmacosx-version-min=$minimum']
[host_machine]
system = 'darwin'
cpu_family = '$([ "$arch" = arm64 ] && echo aarch64 || echo x86_64)'
cpu = '$arch'
endian = 'little'
EOF
    meson setup "$work/dav1d-build-$arch" "$work/dav1d" --cross-file "$work/dav1d-$arch.ini" \
        --prefix "$prefix" --libdir lib --buildtype release --default-library shared \
        -Denable_tools=false -Denable_tests=false -Denable_examples=false >/dev/null
    ninja -C "$work/dav1d-build-$arch" install >/dev/null
    # meson names it by its full path in the prefix: by the rpath instead, like FFmpeg's (before
    # FFmpeg links it, which records that name).
    for dylib in "$prefix"/lib/libdav1d.*.dylib; do
        [ -L "$dylib" ] || install_name_tool -id "@rpath/$(basename "$dylib")" "$dylib" 2>/dev/null
    done

    echo "==> FFmpeg ($arch)"
    cross=()
    [ "$arch" != "$(uname -m)" ] && cross=(--enable-cross-compile)
    mkdir -p "$work/ffmpeg-build-$arch"
    (
        cd "$work/ffmpeg-build-$arch"
        # Only this dav1d for pkg-config: not Homebrew's.
        PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig" PKG_CONFIG_PATH="" \
        "$work/ffmpeg/configure" --prefix="$prefix" \
            --arch="$arch" --target-os=darwin ${cross[@]+"${cross[@]}"} \
            --cc="clang -arch $arch" --extra-cflags="$flags" --extra-ldflags="$flags" \
            --enable-shared --disable-static --install-name-dir=@rpath --disable-debug \
            --disable-programs --disable-doc --disable-network --disable-avdevice \
            --disable-encoders --enable-encoder=png \
            --disable-filters --enable-filter=abuffer,abuffersink,atempo,aformat,aresample,anull,buffer,buffersink,format,null,scale \
            --disable-autodetect --enable-pthreads --enable-videotoolbox --enable-audiotoolbox \
            --enable-zlib --enable-bzlib --enable-iconv --extra-libs=-liconv --enable-libdav1d \
            > configure.log 2>&1 || { tail -30 configure.log; tail -30 ffbuild/config.log; exit 1; }
        # (-liconv: macOS's iconv is a library of its own, which configure leaves out of avcodec's.)
        grep -q 'License: LGPL version 2.1 or later' configure.log || { echo "FFmpeg: not LGPL 2.1+" >&2; exit 1; }
        make -j"$jobs" > make.log 2>&1 || { grep -E 'error|Error' make.log | tail -30; exit 1; }
        make install >> make.log 2>&1
    )
done

echo "==> Universal libraries"
first="$work/${ARCHS[0]}"
mkdir -p "$out/lib" "$out/licenses"
# The headers are the same for each (checked), the arm64 ones are taken.
for arch in "${ARCHS[@]:1}"; do
    diff -r "$first/include" "$work/$arch/include" >/dev/null ||
        { echo "the headers differ between ${ARCHS[0]} and $arch" >&2; exit 1; }
done
cp -R "$first/include" "$out/include"
# One file per library, named as its install name (lib<name>.<major>.dylib): the others in the
# prefixes are symbolic links to the full version's.
for dylib in "$first"/lib/*.dylib; do
    name="$(basename "$dylib")"
    install_name="$(otool -D "$dylib" | tail -1)"
    [ "$install_name" = "@rpath/$name" ] || continue
    parts=()
    for arch in "${ARCHS[@]}"; do parts+=("$work/$arch/lib/$name"); done
    lipo -create "${parts[@]}" -output "$out/lib/$name"
    strip -x "$out/lib/$name"
    # Signed again (ad hoc; build.sh package signs the app's copies): install_name_tool, lipo and
    # strip broke the linker's signature, and Apple silicon loads no unsigned code.
    codesign --force --sign - "$out/lib/$name" 2>/dev/null
    ln -sf "$name" "$out/lib/${name%%.*}.dylib"
done
# Nothing may point into the work folder (deleted below): only @rpath and the system's.
for dylib in "$out"/lib/*.*.dylib; do
    if otool -L "$dylib" | grep -E '^[[:space:]]' | awk '{ print $1 }' | grep -v -E '^(@rpath/|/usr/lib/|/System/)' | grep -q .; then
        echo "$(basename "$dylib") loads a library outside @rpath and the system:" >&2
        otool -L "$dylib" >&2; exit 1
    fi
done
cp "$work/ffmpeg/COPYING.LGPLv2.1" "$out/licenses/FFmpeg-LGPL-2.1.txt"
cp "$work/dav1d/COPYING" "$out/licenses/dav1d-BSD-2-Clause.txt"
cat > "$out/licenses/README.txt" <<EOF
KAAPlay for macOS carries FFmpeg $FFMPEG_VERSION (https://ffmpeg.org), under the GNU Lesser
General Public License 2.1 or later (FFmpeg-LGPL-2.1.txt), and dav1d $DAV1D_VERSION
(https://code.videolan.org/videolan/dav1d), under the BSD 2-Clause license (dav1d-BSD-2-Clause.txt).
Both are unchanged: their source is
  https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz
  https://downloads.videolan.org/pub/videolan/dav1d/$DAV1D_VERSION/dav1d-$DAV1D_VERSION.tar.xz
and how they were built is in KAAPlay's source, cmake/ffmpeg-macos.sh. They are the dylibs in
KAAPlay.app/Contents/Frameworks, and may be replaced there by others built the same way.
EOF
rm -rf "$work"
echo "$want" > "$stamp"
for dylib in "$out"/lib/*.*.dylib; do
    echo "    $(basename "$dylib") $(( $(stat -f %z "$dylib") / 1024 )) KB ($(lipo -archs "$dylib"))"
done
