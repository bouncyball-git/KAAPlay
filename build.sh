#!/usr/bin/env bash
# Builds KAAPlay on macOS or Linux. Actions run in order; with none, it builds.
#
#   ./build.sh [clean] [build] [test] [run] [package] [install] [--clean] [--debug] [--gtk=auto|4|3]
#              [--prefix=<folder>] [--uniapi=<which>] [-- <arguments for KAAPlay>]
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
#   install builds the release and installs it (cmake --install) under --prefix. Release only.
#           Linux: into ~/.local without --prefix: bin/kaaplay, and with it the desktop file
#           (share/applications/kaaplay.desktop, written then: its Exec is the installed program's
#           full path) and the icon (share/icons/hicolor/scalable/apps/kaaplay.svg), so KAAPlay is
#           in the applications menu. --prefix=/usr/local for everybody: sudo ./build.sh install
#           --prefix=/usr/local (after a ./build.sh of your own: the build then is not root's).
#           macOS: KAAPlay.app into ~/Applications without --prefix.
#
#   Without --debug: the release, in build/release. No self-test in it: none of its code, nor its
#           switches (--selftest, --remote-debugging-port), and web/ embedded without its
#           "// #if TESTS" regions.
#   --debug the debug build, in build/debug: compiled without optimisation, with the self-test.
#   --clean (or -clean) deletes this build's folder first, then does the actions (build when none
#           is given): ./build.sh --clean is a clean build.
#   --gtk   Linux: the GTK uniapi builds on (auto: 4 when its development files are there, else 3).
#           Set at each build, so a build without it is back on auto.
#   --prefix=<folder>  where install puts it (~/.local on Linux, ~/Applications on macOS).
#   --uniapi=<which>  which uniapi to build with: a commit, tag or branch of its GitHub repository
#           (main: the newest, fetched again at each build), or a local checkout's folder
#           (../uniapi: its changes show at once). Without it: the commit CMakeLists.txt pins
#           (KAAPLAY_UNIAPI_PIN), also after a build that had it.
#
# Needs CMake 3.20+, a C++17 compiler, pkg-config and FFmpeg's development files, of FFmpeg 6.0 or
# newer (Ubuntu 24.04's, Debian 13's: Ubuntu 22.04 has 4.4, too old) (Ninja is used when it is
# there):
#   macOS (Homebrew)   brew install cmake ninja pkg-config ffmpeg   (package: and nasm meson)
#   Arch, Manjaro      sudo pacman -S cmake ninja pkgconf ffmpeg gtk4 webkitgtk-6.0
#   Debian, Ubuntu     sudo apt install cmake ninja-build pkg-config libavformat-dev libavcodec-dev
#                      libavfilter-dev libavutil-dev libswscale-dev libswresample-dev
#                      libgtk-4-dev libwebkitgtk-6.0-dev
#                      (no GTK 4.10+ and WebKitGTK 6.0, as on Ubuntu 22.04: instead of the last two,
#                      libgtk-3-dev libwebkit2gtk-4.1-dev)
# On Linux the script looks for FFmpeg and for the two before it configures, and says what to
# install.
# On Linux, uniapi's README (https://github.com/bouncyball-git/uniapi) has the rest. Pictures are
# drawn by the page here (WebGL): the native output under the page is Windows-only so far.
set -euo pipefail
root="$(cd "$(dirname "$0")" && pwd)"
debug=0
clean_first=0
gtk=auto
uniapi=""
prefix=""
actions=()
run_args=()
while [ $# -gt 0 ]; do
    case "$1" in
        --) shift; run_args=("$@"); break ;;
        --debug) debug=1 ;;
        --clean|-clean) clean_first=1 ;;
        --gtk=*) gtk="${1#*=}" ;;
        --uniapi=*) uniapi="${1#*=}" ;;
        --prefix=*) prefix="${1#*=}" ;;
        clean|build|test|run|package|install) actions+=("$1") ;;
        *) echo "unknown argument: $1 (clean, build, test, run, package, install, --clean, --debug, --gtk=, --prefix=, --uniapi=; KAAPlay's own after --)" >&2; exit 2 ;;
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
    if [ $debug -eq 1 ] && [ "$action" = install ]; then
        echo "The release is what is installed: ./build.sh install" >&2; exit 2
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

# Linux: the GTK and WebKitGTK uniapi builds on, looked for before CMake is (its own message names
# only the GTK 3 ones, the last it tried). GTK 4.10+ with WebKitGTK 6.0, or GTK 3 with WebKitGTK
# 4.1; --gtk=4 or --gtk=3 asks for the one.
gtk4_modules=("gtk4 >= 4.10" webkitgtk-6.0 webkitgtk-web-process-extension-6.0)
gtk3_modules=(gtk+-3.0 webkit2gtk-4.1 webkit2gtk-web-extension-4.1)
missing_modules() {
    local module missing=""
    for module in "$@"; do
        pkg-config --exists "$module" 2>/dev/null || missing+="${missing:+, }$module"
    done
    echo "$missing"
}
# Linux: FFmpeg's development files, and new enough (6.0: libavutil 58), looked for before CMake
# is: an older FFmpeg passed the configure once, and failed as a page of compiler errors.
ffmpeg_modules=(libavformat libavcodec libavfilter libavutil libswscale libswresample)
ffmpeg_debs="libavformat-dev libavcodec-dev libavfilter-dev libavutil-dev libswscale-dev libswresample-dev"
check_ffmpeg() {
    local missing family="" has
    missing="$(missing_modules "${ffmpeg_modules[@]}")"
    [ -z "$missing" ] && pkg-config --exists "libavutil >= 58" && return 0
    case " $(. /etc/os-release 2>/dev/null; echo "${ID:-} ${ID_LIKE:-}") " in
        *" debian "*|*" ubuntu "*) family=debian ;;
        *" arch "*) family=arch ;;
    esac
    # What there is: the installed one, else (Debian, Ubuntu) what the release's packages hold.
    local old=""
    has="$(pkg-config --modversion libavutil 2>/dev/null || true)"
    if [ -n "$has" ]; then
        old="libavutil $has (FFmpeg $(( ${has%%.*} - 52 )).x), the installed one,"
    elif [ "$family" = debian ] && command -v apt-cache >/dev/null 2>&1; then
        has="$(apt-cache policy libavutil-dev 2>/dev/null | sed -n 's/^ *Candidate: *\([0-9]*:\)\{0,1\}//p')"
        case "$has" in [0-5].*) old="FFmpeg $has, which this release's packages hold," ;; esac
    fi
    {
        if [ -n "$old" ]; then
            echo "KAAPlay needs FFmpeg 6.0 or newer (libavutil 58): $old is too old."
            echo "  The packages are $ffmpeg_debs:"
            echo "  Ubuntu 24.04's and Debian 13's are new enough; Ubuntu 22.04's (FFmpeg 4.4) and Debian 12's"
            echo "  (5.1) are not. There: a newer FFmpeg from another source of packages, or one built from"
            echo "  its source (its lib/pkgconfig folder in PKG_CONFIG_PATH)."
        else
            echo "FFmpeg's development files were not found (6.0 or newer): missing $missing"
            [ "$family" != arch ] && echo "      Debian, Ubuntu   sudo apt install $ffmpeg_debs"
            [ "$family" != debian ] && echo "      Arch, Manjaro    sudo pacman -S ffmpeg"
            [ "$family" = debian ] && echo "  (the -dev packages: FFmpeg installed without them runs programs, but nothing builds on it)"
        fi
        true
    } >&2
    exit 1
}
check_gtk() {
    local missing4 missing3
    missing4="$(missing_modules "${gtk4_modules[@]}")"
    missing3="$(missing_modules "${gtk3_modules[@]}")"
    case "$gtk" in
        4) [ -z "$missing4" ] && return 0 ;;
        3) [ -z "$missing3" ] && return 0 ;;
        auto) { [ -z "$missing4" ] || [ -z "$missing3" ]; } && return 0 ;;
        *) echo "--gtk=$gtk: auto, 4 or 3" >&2; exit 2 ;;
    esac
    # Which commands to show: the distribution's own (/etc/os-release), else both.
    local family=""
    case " $(. /etc/os-release 2>/dev/null; echo "${ID:-} ${ID_LIKE:-}") " in
        *" debian "*|*" ubuntu "*) family=debian ;;
        *" arch "*) family=arch ;;
    esac
    # Debian, Ubuntu: do the release's packages hold GTK 4.10+ and WebKitGTK 6.0 at all? (Ubuntu
    # 22.04: WebKitGTK 6.0 yes, in its updates, but GTK 4.6: installing them would not help.)
    local apt_has4=1 gtk4_version
    if [ "$family" = debian ] && command -v apt-cache >/dev/null 2>&1; then
        apt-cache show libwebkitgtk-6.0-dev >/dev/null 2>&1 || apt_has4=0
        gtk4_version="$(apt-cache policy libgtk-4-dev 2>/dev/null | sed -n 's/^ *Candidate: *//p')"
        if [ -z "$gtk4_version" ] || [ "$gtk4_version" = "(none)" ] || \
           ! dpkg --compare-versions "$gtk4_version" ge 4.10 2>/dev/null; then
            apt_has4=0
        fi
    fi
    {
        echo "GTK and WebKitGTK's development files were not found (--gtk=$gtk).$([ "$gtk" = auto ] && echo ' One of the two is needed:')"
        if [ "$gtk" != 3 ]; then
            echo "  GTK 4.10+ with WebKitGTK 6.0: missing $missing4"
            if [ "$family" = debian ] && [ $apt_has4 -eq 0 ]; then
                echo "      (not in this release's packages${gtk4_version:+: its GTK 4 is $gtk4_version}: the GTK 3 one below)"
            else
                [ "$family" != arch ] && echo "      Debian, Ubuntu   sudo apt install libgtk-4-dev libwebkitgtk-6.0-dev"
                [ "$family" != debian ] && echo "      Arch, Manjaro    sudo pacman -S gtk4 webkitgtk-6.0"
            fi
        fi
        if [ "$gtk" != 4 ]; then
            echo "  GTK 3 with WebKitGTK 4.1: missing $missing3"
            [ "$family" != arch ] && echo "      Debian, Ubuntu   sudo apt install libgtk-3-dev libwebkit2gtk-4.1-dev"
            [ "$family" != debian ] && echo "      Arch, Manjaro    sudo pacman -S gtk3 webkit2gtk-4.1"
        fi
        if [ "$family" = debian ]; then
            echo "  Debian and Ubuntu keep what a build needs in the -dev packages: GTK and WebKitGTK"
            echo "  installed without them run programs, but nothing builds on them."
        fi
        true
    } >&2
    exit 1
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
    # Another GTK than the folder was configured with (--gtk=3 after a build without it, or back).
    if [ "$(uname)" = Linux ] && [ -f "$build_dir/CMakeCache.txt" ] && \
       ! grep -q "^UNIAPI_GTK:[A-Z]*=$gtk\$" "$build_dir/CMakeCache.txt"; then again=1; fi
    if [ -n "$uniapi" ] && [ ! -d "$uniapi" ] && ! [[ "$uniapi" =~ ^[0-9a-fA-F]{40}$ ]]; then again=1; fi
    if { [ ! -f "$build_dir/build.ninja" ] && [ ! -f "$build_dir/Makefile" ]; } || [ $again -eq 1 ]; then
        local tests=OFF extra=()
        [ $debug -eq 1 ] && tests=ON
        if [ "$(uname)" = Linux ]; then
            if ! command -v pkg-config >/dev/null 2>&1; then
                echo "pkg-config is not installed (Debian, Ubuntu: sudo apt install pkg-config; Arch: sudo pacman -S pkgconf)" >&2
                exit 1
            fi
            check_ffmpeg
            check_gtk
            extra=(-DUNIAPI_GTK="$gtk")
        fi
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
        # The staged copy goes: Spotlight would list it as a second KAAPlay (the Apps view then
        # showing either, or none).
        rm -rf "$stage"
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

# The release installed under the prefix: on Linux with its desktop file and icon.
do_install() {
    do_build
    local to="$prefix"
    if [ -z "$to" ]; then
        if [ "$(uname)" = Darwin ]; then to="$HOME/Applications"; else to="$HOME/.local"; fi
    fi
    case "$to" in "~") to="$HOME" ;; "~/"*) to="$HOME/${to#"~/"}" ;; esac  # (--prefix=~/x: no shell expanded it)
    mkdir -p "$to"
    to="$(cd "$to" && pwd)"
    step "Install into $to"
    cmake --install "$build_dir" --prefix "$to"
    if [ "$(uname)" = Linux ]; then
        echo "    -> $to/bin/kaaplay"
        echo "    -> $to/share/applications/kaaplay.desktop"
        # The menu reads entries from the applications folders of XDG_DATA_HOME (~/.local/share)
        # and XDG_DATA_DIRS (/usr/local/share, /usr/share): elsewhere it does not see this one.
        local known=0 folder
        IFS=: read -r -a folders <<< "${XDG_DATA_HOME:-$HOME/.local/share}:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
        for folder in "${folders[@]}"; do
            [ "${folder%/}" = "$to/share" ] && known=1
        done
        if [ $known -eq 1 ]; then
            command -v update-desktop-database >/dev/null 2>&1 && \
                update-desktop-database "$to/share/applications" >/dev/null 2>&1 || true
        else
            echo "    $to/share is not a folder the applications menu reads (XDG_DATA_DIRS): KAAPlay will not be in it."
        fi
    fi
}

for action in "${actions[@]}"; do
    case "$action" in
        clean) step "Clean $build_dir"; rm -rf "$build_dir" ;;
        package) do_package ;;
        install) do_install ;;
        build) do_build ;;
        test) do_test ;;
        run)
            do_build
            step "Run KAAPlay ${run_args[*]-}"
            "$(program)" ${run_args[@]+"${run_args[@]}"}
            ;;
    esac
done
