#!/usr/bin/env bash
# Builds KAAPlay on macOS or Linux. Actions run in order; with none, it builds.
#
#   ./build.sh [clean] [build] [test] [run] [appimage] [--clean] [--debug] [--gtk=auto|4|3] [-- <arguments for KAAPlay>]
#
#   clean   deletes this build's folder
#   build   configures (first time: downloads uniapi, nlohmann/json) and builds
#   test    builds, then runs the self-test (KAAPlay --selftest, silent: its window works by itself
#           for a minute or two, leave it alone) into build/debug/selftest and prints its summary;
#           fails if a step did. Debug build only.
#   run     builds, then starts KAAPlay with the arguments after --
#   appimage  Linux: the AppImage, build/appimage/KAAPlay-<version>-gtk<3|4>-x86_64.AppImage (with
#           --debug: KAAPlay-<version>-debug-gtk<3|4>-x86_64.AppImage, which has the self-test),
#           with an LGPL FFmpeg 8.1 inside it, built in a container (podman or docker;
#           packaging/appimage/). --gtk chooses the WebKitGTK it carries:
#             3 or auto  GTK 3 + WebKitGTK API 4.1, built on Ubuntu 22.04: for distros with glibc
#                        2.35 or newer (2022 on)
#             4          GTK 4 + WebKitGTK API 6.0, built on Ubuntu 24.04: glibc 2.39 or newer
#                        (2024 on)
#           The first one of each takes a while (the container's image, FFmpeg).
#
#   Without --debug: the release, in build/release. No self-test in it: none of its code, nor its
#           switches (--selftest, --remote-debugging-port), and web/ embedded without its
#           "// #if TESTS" regions.
#   --debug the debug build, in build/debug: compiled without optimisation, with the self-test.
#   --clean (or -clean) deletes this build's folder first, then does the actions (build when none
#           is given): ./build.sh --clean is a clean build.
#   --gtk   Linux: the GTK uniapi builds on (auto: 4 when its development files are there, else 3).
#
# Needs CMake 3.20+, a C++17 compiler, pkg-config and FFmpeg's development files (Ninja is used
# when it is there):
#   macOS (Homebrew)   brew install cmake ninja pkg-config ffmpeg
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
actions=()
run_args=()
while [ $# -gt 0 ]; do
    case "$1" in
        --) shift; run_args=("$@"); break ;;
        --debug) debug=1 ;;
        --clean|-clean) clean_first=1 ;;
        --gtk=*) gtk="${1#*=}" ;;
        clean|build|test|run|appimage) actions+=("$1") ;;
        *) echo "unknown argument: $1 (clean, build, test, run, appimage, --clean, --debug, --gtk=; KAAPlay's own after --)" >&2; exit 2 ;;
    esac
    shift
done
[ ${#actions[@]} -eq 0 ] && actions=(build)
[ $clean_first -eq 1 ] && actions=(clean "${actions[@]}")
config=Release
[ $debug -eq 1 ] && config=Debug
build_dir="$root/build/$(echo "$config" | tr '[:upper:]' '[:lower:]')"
for action in "${actions[@]}"; do
    if [ $debug -eq 0 ] && [ "$action" = test ]; then
        echo "The release has no self-test: ./build.sh --debug test" >&2; exit 2
    fi
done
generator=()
command -v ninja >/dev/null 2>&1 && generator=(-G Ninja)
step() { echo "==> $*"; }

do_build() {
    # Configures until it has written the build files: a configure that failed leaves its cache
    # behind, without them.
    if [ ! -f "$build_dir/build.ninja" ] && [ ! -f "$build_dir/Makefile" ]; then
        local tests=OFF extra=()
        [ $debug -eq 1 ] && tests=ON
        [ "$(uname)" = Linux ] && extra=(-DUNIAPI_GTK="$gtk")
        step "Configure ($config, $([ $debug -eq 1 ] && echo 'with the self-test' || echo 'no self-test')) in $build_dir"
        cmake -S "$root" -B "$build_dir" ${generator[@]+"${generator[@]}"} -DCMAKE_BUILD_TYPE="$config" \
            -DKAAPLAY_TESTS=$tests ${extra[@]+"${extra[@]}"}
    fi
    step "Build ($config)"
    cmake --build "$build_dir" --parallel
}

# The program: a bundle where CMake made one (macOS), else the plain executable.
program() {
    if [ -x "$build_dir/KAAPlay.app/Contents/MacOS/KAAPlay" ]; then
        echo "$build_dir/KAAPlay.app/Contents/MacOS/KAAPlay"
    else
        echo "$build_dir/KAAPlay"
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

# The AppImage, in a container (packaging/appimage/): its image is built once, then reused.
do_appimage() {
    local engine out="$root/build/appimage" user=() image_gtk=3 ubuntu=22.04
    engine="$(command -v podman || command -v docker)" || {
        echo "the AppImage is built in a container: install podman (or docker)" >&2; exit 1; }
    # Rootless podman runs as the user already; docker's files would be root's.
    [ "$(basename "$engine")" = docker ] && user=(--user "$(id -u):$(id -g)")
    case "$gtk" in
        auto|3) ;;
        4) image_gtk=4 ubuntu=24.04 ;;
        *) echo "--gtk=$gtk: 3 (or auto) or 4" >&2; exit 2 ;;
    esac
    mkdir -p "$out"
    step "The AppImage's build environment (Ubuntu $ubuntu, GTK $image_gtk, FFmpeg $(sed -n 's/^ARG FFMPEG_VERSION=//p' "$root/packaging/appimage/Containerfile"))"
    "$engine" build -t "kaaplay-appimage-gtk$image_gtk" --build-arg UBUNTU="$ubuntu" --build-arg GTK="$image_gtk" \
        -f "$root/packaging/appimage/Containerfile" "$root/packaging/appimage"
    "$engine" run --rm ${user[@]+"${user[@]}"} -v "$root:/src:ro" -v "$out:/out" "kaaplay-appimage-gtk$image_gtk" \
        bash /src/packaging/appimage/make-appimage.sh "$(echo "$config" | tr '[:upper:]' '[:lower:]')"
}

for action in "${actions[@]}"; do
    case "$action" in
        appimage) do_appimage ;;
        clean) step "Clean $build_dir"; rm -rf "$build_dir" ;;
        build) do_build ;;
        test) do_test ;;
        run)
            do_build
            step "Run KAAPlay ${run_args[*]-}"
            "$(program)" ${run_args[@]+"${run_args[@]}"}
            ;;
    esac
done
