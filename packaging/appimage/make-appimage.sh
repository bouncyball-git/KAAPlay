#!/usr/bin/env bash
# Builds KAAPlay's AppImage. Runs inside an image of packaging/appimage/Containerfile, started by
# ./build.sh appimage, with the sources at /src (read-only) and build/appimage at /out:
#
#   make-appimage.sh release|debug
#
# The image says which GTK (KAAPLAY_GTK): 3 (WebKitGTK API 4.1) or 4 (API 6.0). Writes
# /out/KAAPlay-<version>[-debug]-gtk<3|4>-x86_64.AppImage; the debug one has the self-test
# (KAAPlay-...AppImage --selftest=<folder>).
#
# What the AppImage carries, in usr/:
#   bin/KAAPlay, lib/KAAPlay/uniapi-webext/   as cmake --install puts them
#   lib/*.so*                    every library they need (FFmpeg, GTK, WebKitGTK, GStreamer,
#                                ICU...), found through RUNPATH ($ORIGIN), but for those the system
#                                must provide (see system_lib): glibc, libstdc++, the graphics
#                                drivers' (GL, EGL, DRM, GBM), X11's and Wayland's core,
#                                fontconfig, freetype, harfbuzz, zlib, expat, zstd, ALSA, p11-kit
#   lib/fallback/                libva and the Vulkan loader, used only where the system has
#                                none (AppRun): libva's drivers are built for the system's
#   lib/x86_64-linux-gnu/webkit2gtk-4.1/ or webkitgtk-6.0/   WebKitGTK's web and network
#                                processes: libwebkit*gtk is patched to look for them relative to
#                                the working folder (AppRun starts KAAPlay in usr/)
#   lib/gstreamer-1.0/           the GStreamer plugins Web Audio plays through
#   lib/gdk-pixbuf-2.0/          GTK's picture loaders (icons: PNG, SVG)
#   share/glib-2.0/schemas/      GTK's settings (the file dialog's)
set -euo pipefail
config="${1:-release}"
gtk="${KAAPLAY_GTK:?not in the AppImage build image}"
case "$config" in
    release) build_type=Release tests=OFF strip=(--strip) suffix= ;;
    debug) build_type=Debug tests=ON strip=() suffix=-debug ;;
    *) echo "usage: make-appimage.sh release|debug" >&2; exit 2 ;;
esac
case "$gtk" in
    3) webkit_dir=webkit2gtk-4.1 webkit_lib=libwebkit2gtk-4.1.so.0 webkit_api=4.1 ;;
    4) webkit_dir=webkitgtk-6.0 webkit_lib=libwebkitgtk-6.0.so.4 webkit_api=6.0 ;;
esac
src=/src
out=/out
build="$out/$config-gtk$gtk"
appdir="$out/$config-gtk$gtk-AppDir"
usr="$appdir/usr"
lib="$usr/lib"
triplet=x86_64-linux-gnu
syslib="/usr/lib/$triplet"
step() { echo "==> $*"; }

step "Build KAAPlay ($build_type, GTK $gtk + WebKitGTK API $webkit_api) in build/appimage/$(basename "$build")"
cmake -S "$src" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE="$build_type" -DKAAPLAY_TESTS="$tests" -DUNIAPI_GTK="$gtk"
cmake --build "$build" --parallel
version="$(sed -n 's/^CMAKE_PROJECT_VERSION:STATIC=//p' "$build/CMakeCache.txt")"

step "AppDir: build/appimage/$(basename "$appdir")"
rm -rf "$appdir"
DESTDIR="$appdir" cmake --install "$build" --prefix /usr ${strip[@]+"${strip[@]}"} >/dev/null

# WebKitGTK's processes, with its library (below) pointed at them.
mkdir -p "$lib/$triplet"
cp -a "$syslib/$webkit_dir" "$lib/$triplet/"

# GStreamer: Web Audio's chain (WebKit's source, conversion, resampling, mixing) and the sinks
# (PulseAudio, which PipeWire also answers, and ALSA), with the plugin scanner.
mkdir -p "$lib/gstreamer-1.0" "$lib/gstreamer1.0/gstreamer-1.0"
for plugin in coreelements app audioconvert audioresample audiorate audiomixer autodetect volume \
              interleave playback typefindfunctions audioparsers wavparse pulseaudio alsa; do
    cp "$syslib/gstreamer-1.0/libgst$plugin.so" "$lib/gstreamer-1.0/"
done
cp "$syslib/gstreamer1.0/gstreamer-1.0/gst-plugin-scanner" "$lib/gstreamer1.0/gstreamer-1.0/"

# GTK's picture loaders, listed with paths relative to usr/ (the working folder).
mkdir -p "$lib/gdk-pixbuf-2.0/loaders"
cp "$syslib"/gdk-pixbuf-2.0/2.10.0/loaders/*.so "$lib/gdk-pixbuf-2.0/loaders/"
"$syslib/gdk-pixbuf-2.0/gdk-pixbuf-query-loaders" "$lib"/gdk-pixbuf-2.0/loaders/*.so \
    | sed "s|\"$usr/|\"./|" > "$lib/gdk-pixbuf-2.0/loaders.cache"

# GTK's settings schemas; no GIO modules nor GTK modules (AppRun points GTK at these).
mkdir -p "$usr/share/glib-2.0/schemas" "$lib/gio/modules" "$lib/gtk"
schemas=(/usr/share/glib-2.0/schemas/org.gtk.Settings.*.gschema.xml)
[ "$gtk" = 4 ] && schemas=(/usr/share/glib-2.0/schemas/org.gtk.gtk4.Settings.*.gschema.xml)
cp "${schemas[@]}" "$usr/share/glib-2.0/schemas/"
glib-compile-schemas "$usr/share/glib-2.0/schemas"
: > "$lib/gtk/immodules.cache"

# The libraries: everything the programs and plugins above need, but what the system provides.
system_lib() {
    case "$1" in
        ld-linux*|libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|libresolv.so.*|libutil.so.*) return 0 ;;
        libanl.so.*|libnsl.so.*|libmvec.so.*|libBrokenLocale.so.*|libthread_db.so.*) return 0 ;;
        libstdc++.so.*|libgcc_s.so.*) return 0 ;;
        libGL.so.*|libGLX.so.*|libEGL.so.*|libGLdispatch.so.*|libOpenGL.so.*|libGLES*|libglapi.so.*) return 0 ;;
        libgbm.so.*|libdrm.so.*|libdrm_*) return 0 ;;
        libX11.so.*|libX11-xcb.so.*|libxcb.so.*|libxcb-*|libwayland-*) return 0 ;;
        libfontconfig.so.*|libfreetype.so.*|libharfbuzz.so.*|libz.so.*|libexpat.so.*|libzstd.so.*) return 0 ;;
        libasound.so.*|libjack.so.*|libp11-kit.so.*) return 0 ;;
    esac
    return 1
}
elves() { find "$usr" -type f \( -perm -u+x -o -name '*.so*' \) -exec sh -c 'file -b "$1" | grep -q ^ELF' _ {} \; -print; }
step "Libraries"
mkdir -p "$lib/fallback"
declare -A seen=()
while IFS= read -r elf; do
    while read -r name path; do
        [ -n "${seen[$name]:-}" ] && continue
        seen[$name]=1
        system_lib "$name" && continue
        case "$name" in
            libva.so.*|libva-*.so.*|libvulkan.so.*) cp -L "$path" "$lib/fallback/$name" ;;
            *) [ -e "$lib/$name" ] || cp -L "$path" "$lib/$name" ;;
        esac
    done < <(LD_LIBRARY_PATH=/opt/ffmpeg/lib ldd "$elf" | awk '$2 == "=>" && $3 ~ /^\// { print $1, $3 }')
done < <(elves)
if LD_LIBRARY_PATH="$lib:$lib/fallback" ldd "$usr/bin/KAAPlay" | grep 'not found'; then
    echo "libraries missing" >&2; exit 1
fi
strip --strip-unneeded "$lib"/libav*.so.* "$lib"/libsw*.so.*

# WebKitGTK's processes: from the folder compiled in, made relative to the working folder
# ("/usr" -> "././", the same length).
webkit="$lib/$webkit_lib"
grep -q -a "/usr/lib/$triplet/$webkit_dir" "$webkit" || { echo "no /usr/lib/$triplet/$webkit_dir in $webkit" >&2; exit 1; }
perl -0777 -pi -e "s{/usr(/lib/$triplet/\Q$webkit_dir\E)}{././\$1}g" "$webkit"
grep -q -a "/usr/lib/$triplet/$webkit_dir" "$webkit" && { echo "$webkit_lib not patched" >&2; exit 1; }

# Each program and library finds the AppImage's libraries next to itself: RUNPATH $ORIGIN/...
while IFS= read -r elf; do
    rel="$(realpath --relative-to="$(dirname "$elf")" "$lib")"
    [ "$rel" = . ] && runpath='$ORIGIN' || runpath="\$ORIGIN/$rel"
    patchelf --set-rpath "$runpath" "$elf"
done < <(elves)

# The AppImage's entry, icon and AppRun.
entry="$usr/share/applications/KAAPlay.desktop"
sed -e 's|^Exec=[^ ]*|Exec=KAAPlay|' -e 's|^TryExec=.*|TryExec=KAAPlay|' "$entry" > "$appdir/KAAPlay.desktop"
icon="$(sed -n 's/^Icon=//p' "$entry")"
cp "$(find "$usr/share/icons" -name "$icon.*" | head -1)" "$appdir/"
ln -s "$(basename "$(find "$appdir" -maxdepth 1 -name "$icon.*" | head -1)")" "$appdir/.DirIcon"
sed -e "s/@VERSION@/$version$suffix-gtk$gtk/" -e "s/@WEBKIT@/$webkit_dir/" "$src/packaging/appimage/AppRun" > "$appdir/AppRun"
chmod +x "$appdir/AppRun"

image="$out/KAAPlay-$version$suffix-gtk$gtk-x86_64.AppImage"
step "AppImage: build/appimage/$(basename "$image")"
ARCH=x86_64 /opt/appimagetool/AppRun --no-appstream --runtime-file /opt/appimage-runtime-x86_64 \
    "$appdir" "$image"
ls -lh "$image"
