#!/usr/bin/env bash
# Builds KAAPlay on macOS or Linux. Actions run in order; with none, it builds.
#
#   ./build.sh [clean] [build] [test] [run] [package] [--clean] [--debug] [--gtk=auto|4|3] [--uniapi=<which>]
#              [-- <arguments for KAAPlay>]
#
#   clean   deletes this build's folder
#   build   configures (first time: downloads uniapi, nlohmann/json) and builds
#   test    builds, then runs the self-test (kaaplay --selftest, silent: its window works by itself
#           for a minute or two, leave it alone) into build/debug/selftest and prints its summary;
#           fails if a step did. Debug build only.
#   run     builds, then starts KAAPlay with the arguments after --
#   package builds the release and packs it with LICENSE.txt (GPL-3.0). Release only.
#           macOS: build/KAAPlay-<version>-macos.dmg, KAAPlay.app for macOS 14+ on Apple silicon
#           and Intel, FFmpeg in it (cmake/ffmpeg-macos.sh builds it once, LGPL, into
#           build/ffmpeg-macos: a few minutes). Built in a folder of its own, build/package (every
#           action of the same call uses it: ./build.sh package run starts that app). Signed
#           ad hoc, or with KAAPLAY_SIGN_IDENTITY (a Developer ID Application certificate's name in
#           the keychain); then notarized too with KAAPLAY_NOTARY_PROFILE (a profile
#           xcrun notarytool store-credentials saved).
#           Linux: build/KAAPlay-<version>-linux-<arch>.tar.gz (bin/, lib/, share/: unpacked into
#           ~/.local or /usr/local, KAAPlay is in the applications menu). FFmpeg, GTK and
#           WebKitGTK are the system's, not in it.
#
#   Without --debug: the release, in build/release. No self-test in it: none of its code, nor its
#           switches (--selftest, --remote-debugging-port), and web/ embedded without its
#           "// #if TESTS" regions.
#   --debug the debug build, in build/debug: compiled without optimisation, with the self-test.
#   --clean (or -clean) deletes this build's folder first, then does the actions (build when none
#           is given): ./build.sh --clean is a clean build.
#   --gtk   Linux: the GTK uniapi builds on (auto: 4 when its development files are there, else 3).
#   --uniapi=<which>  which uniapi to build with: a commit, tag or branch of its GitHub repository
#           (main: the newest, fetched again at each build), or a local checkout's folder
#           (../uniapi: its changes show at once). Without it: the commit CMakeLists.txt pins
#           (KAAPLAY_UNIAPI_PIN), also after a build that had it.
#
# Needs CMake 3.20+, a C++17 compiler, pkg-config and FFmpeg's development files (Ninja is used
# when it is there):
#   macOS (Homebrew)   brew install cmake ninja pkg-config ffmpeg   (package: and nasm meson)
#   Arch, Manjaro      sudo pacman -S cmake ninja pkgconf ffmpeg gtk4 webkitgtk-6.0
#   Debian, Ubuntu     sudo apt install cmake ninja-build pkg-config libavformat-dev libavcodec-dev
#                      libavfilter-dev libavutil-dev libswscale-dev libswresample-dev
#                      libgtk-4-dev libwebkitgtk-6.0-dev
# On Linux, uniapi's README (https://github.com/bouncyball-git/uniapi) has the rest. Pictures are
# drawn by the page here (WebGL): the native output under the page is Windows-only so far.
set -euo pipefail
root="$(cd "$(dirname "$0")" && pwd)"
debug=0
clean_first=0
gtk=auto
uniapi=""
actions=()
run_args=()
while [ $# -gt 0 ]; do
    case "$1" in
        --) shift; run_args=("$@"); break ;;
        --debug) debug=1 ;;
        --clean|-clean) clean_first=1 ;;
        --gtk=*) gtk="${1#*=}" ;;
        --uniapi=*) uniapi="${1#*=}" ;;
        clean|build|test|run|package) actions+=("$1") ;;
        *) echo "unknown argument: $1 (clean, build, test, run, package, --clean, --debug, --gtk=, --uniapi=; KAAPlay's own after --)" >&2; exit 2 ;;
    esac
    shift
done
[ ${#actions[@]} -eq 0 ] && actions=(build)
[ $clean_first -eq 1 ] && actions=(clean "${actions[@]}")
config=Release
[ $debug -eq 1 ] && config=Debug
build_dir="$root/build/$(echo "$config" | tr '[:upper:]' '[:lower:]')"
# macOS packages: their own folder, universal, with the FFmpeg they carry.
mac_package=0
if [ "$(uname)" = Darwin ] && [[ " ${actions[*]} " == *" package "* ]]; then
    mac_package=1
    build_dir="$root/build/package"
fi
ffmpeg_macos="$root/build/ffmpeg-macos"
for action in "${actions[@]}"; do
    if [ $debug -eq 0 ] && [ "$action" = test ]; then
        echo "The release has no self-test: ./build.sh --debug test" >&2; exit 2
    fi
    if [ $debug -eq 1 ] && [ "$action" = package ]; then
        echo "A package is of the release: ./build.sh package" >&2; exit 2
    fi
done
# A folder as its full path (CMake resolves a relative one from the build folder).
[ -n "$uniapi" ] && [ -d "$uniapi" ] && uniapi="$(cd "$uniapi" && pwd)"
generator=()
command -v ninja >/dev/null 2>&1 && generator=(-G Ninja)
step() { echo "==> $*"; }

# The uniapi the build folder was configured with (KAAPLAY_UNIAPI; "-" for none yet).
configured_uniapi() {
    local line
    line="$(grep -m1 '^KAAPLAY_UNIAPI:[A-Z]*=' "$build_dir/CMakeCache.txt" 2>/dev/null || true)"
    if [ -n "$line" ]; then echo "${line#*=}"; else echo "-"; fi
}

do_build() {
    # Configures until it has written the build files (a configure that failed leaves its cache
    # behind, without them); again when another uniapi is asked for than the folder has, and every
    # time for a branch or tag (fetched again: main's newest). A pinned commit or a folder needs
    # no more.
    local again=0 package_args=()
    if [ $mac_package -eq 1 ]; then
        "$root/cmake/ffmpeg-macos.sh" "$ffmpeg_macos"  # (once: nothing to do after)
        package_args=(-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" -DFFMPEG_ROOT="$ffmpeg_macos")
    fi
    [ "$(configured_uniapi)" != "$uniapi" ] && again=1
    if [ -n "$uniapi" ] && [ ! -d "$uniapi" ] && ! [[ "$uniapi" =~ ^[0-9a-fA-F]{40}$ ]]; then again=1; fi
    if { [ ! -f "$build_dir/build.ninja" ] && [ ! -f "$build_dir/Makefile" ]; } || [ $again -eq 1 ]; then
        local tests=OFF extra=()
        [ $debug -eq 1 ] && tests=ON
        [ "$(uname)" = Linux ] && extra=(-DUNIAPI_GTK="$gtk")
        step "Configure ($config, $([ $debug -eq 1 ] && echo 'with the self-test' || echo 'no self-test'); uniapi: ${uniapi:-the pinned commit}) in $build_dir"
        cmake -S "$root" -B "$build_dir" ${generator[@]+"${generator[@]}"} -DCMAKE_BUILD_TYPE="$config" \
            -DKAAPLAY_TESTS=$tests -DKAAPLAY_UNIAPI="$uniapi" ${extra[@]+"${extra[@]}"} \
            ${package_args[@]+"${package_args[@]}"}
    fi
    step "Build ($config)"
    cmake --build "$build_dir" --parallel
}

# The program: a bundle where CMake made one (macOS), else the plain executable.
program() {
    if [ -x "$build_dir/KAAPlay.app/Contents/MacOS/kaaplay" ]; then
        echo "$build_dir/KAAPlay.app/Contents/MacOS/kaaplay"
    else
        echo "$build_dir/kaaplay"
    fi
}

# Ends by itself (exit code 0: every step passed); a window that hangs is ended after ten minutes
# where there is a timeout command.
do_test() {
    do_build
    local folder="$build_dir/selftest" limit=() status=0
    rm -rf "$folder"
    if [ "$(uname)" = Linux ] && [ -z "${WAYLAND_DISPLAY:-}${DISPLAY:-}" ]; then
        echo "no display (WAYLAND_DISPLAY, DISPLAY): the self-test needs one" >&2; exit 1
    fi
    step "Self-test (silent) into $folder"
    command -v timeout >/dev/null 2>&1 && limit=(timeout 600)
    ${limit[@]+"${limit[@]}"} "$(program)" "--selftest=$folder" || status=$?
    if [ -f "$folder/summary.txt" ]; then cat "$folder/summary.txt"; else echo "No summary written." >&2; fi
    if [ $status -ne 0 ]; then
        echo "self-test failed (exit code $status); see $folder/report.json" >&2; exit 1
    fi
}

# The release installed (cmake --install) into one folder with the license, archived.
do_package() {
    do_build
    local version stage
    version="$(grep -m1 '^CMAKE_PROJECT_VERSION:' "$build_dir/CMakeCache.txt" | cut -d= -f2)"
    stage="$build_dir/package"
    rm -rf "$stage"
    if [ "$(uname)" = Darwin ]; then
        local name="KAAPlay-$version-macos" app identity="${KAAPLAY_SIGN_IDENTITY:--}"
        local dmg="$root/build/$name.dmg" sign=(codesign --force --sign "$identity")
        app="$stage/KAAPlay.app"
        step "Package $dmg"
        cmake --install "$build_dir" --prefix "$stage"
        # The dylibs first, then the app around them. A Developer ID: the hardened runtime and a
        # secure timestamp too, as notarization asks.
        [ "$identity" != - ] && sign+=(--options runtime --timestamp)
        step "Sign ($([ "$identity" = - ] && echo 'ad hoc' || echo "$identity"))"
        "${sign[@]}" "$app"/Contents/Frameworks/*.dylib
        "${sign[@]}" "$app"
        codesign --verify --strict --deep "$app"
        cp "$root/LICENSE" "$stage/LICENSE.txt"
        ln -s /Applications "$stage/Applications"  # (dragged onto: installed)
        rm -f "$dmg"
        hdiutil create -quiet -volname "KAAPlay $version" -srcfolder "$stage" -fs HFS+ -format UDZO "$dmg"
        if [ "$identity" != - ]; then
            codesign --sign "$identity" --timestamp "$dmg"
            if [ -n "${KAAPLAY_NOTARY_PROFILE:-}" ]; then
                step "Notarize (profile $KAAPLAY_NOTARY_PROFILE)"
                xcrun notarytool submit "$dmg" --keychain-profile "$KAAPLAY_NOTARY_PROFILE" --wait
                xcrun stapler staple "$dmg"
            fi
        fi
        echo "    -> $dmg"
    else
        local name="KAAPlay-$version-linux-$(uname -m)"
        step "Package $root/build/$name.tar.gz"
        cmake --install "$build_dir" --prefix "$stage/$name"
        mkdir -p "$stage/$name/share/doc/kaaplay"
        cp "$root/LICENSE" "$stage/$name/share/doc/kaaplay/LICENSE.txt"
        tar -C "$stage" -czf "$root/build/$name.tar.gz" "$name"
        echo "    -> $root/build/$name.tar.gz"
    fi
}

for action in "${actions[@]}"; do
    case "$action" in
        clean) step "Clean $build_dir"; rm -rf "$build_dir" ;;
        package) do_package ;;
        build) do_build ;;
        test) do_test ;;
        run)
            do_build
            step "Run KAAPlay ${run_args[*]-}"
            "$(program)" ${run_args[@]+"${run_args[@]}"}
            ;;
    esac
done
