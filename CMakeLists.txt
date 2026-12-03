cmake_minimum_required(VERSION 3.20)
# The oldest macOS KAAPlay runs on (ignored elsewhere): 14, Sonoma, uniapi's oldest (its web data
# store by identifier; the page needs no newer WebKit than 14's). Before project(): the compilers
# take it from there, and the app's Info.plist (LSMinimumSystemVersion) from this. Only with an
# FFmpeg of KAAPlay's own (FFMPEG_ROOT: build.sh package): Homebrew's is built for the Mac it is
# on, and a build linking it runs there only (the linker would say so at each link).
# (Forced when empty: a first configure on macOS leaves it empty in the cache.)
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET AND FFMPEG_ROOT)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Oldest macOS KAAPlay runs on (14 or later)" FORCE)
endif()
project(KAAPlay VERSION 1.0.3 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
include(FetchContent)

# --- uniapi -------------------------------------------------------------------------------
# Downloaded from its public repository at the commit KAAPlay was last tried with (the pin). To
# take a newer one, change the pin: every build folder takes it at its next build.
# KAAPLAY_UNIAPI builds with another instead: a commit, tag or branch of the repository (a
# branch, main say, is fetched again at each configure: its newest), or a local checkout's folder
# (its changes show at the next build). Empty: the pin. build.ps1 -Uniapi / build.sh --uniapi=
# set it at each configure, so a build without them is back on the pin.
set(KAAPLAY_UNIAPI_PIN "9b4ada36c050b90b6f7d15ee8a8d56cf79619a25")  # 9b4ada3: uniapi_install's MIME_TYPES
set(KAAPLAY_UNIAPI_REPOSITORY "https://github.com/bouncyball-git/uniapi.git")
set(KAAPLAY_UNIAPI "" CACHE STRING
    "uniapi to build with: empty (the pin), a commit, tag or branch (main), or a local checkout's folder")
unset(KAAPLAY_UNIAPI_TAG CACHE)  # (the pin's cached form before: a build folder kept it)
set(uniapi_ref "${KAAPLAY_UNIAPI_PIN}")
set(FETCHCONTENT_SOURCE_DIR_UNIAPI "")  # (hides one set in the cache before)
if(KAAPLAY_UNIAPI STREQUAL "")
    message(STATUS "uniapi: the pinned commit ${KAAPLAY_UNIAPI_PIN}")
elseif(IS_DIRECTORY "${KAAPLAY_UNIAPI}")
    get_filename_component(uniapi_dir "${KAAPLAY_UNIAPI}" ABSOLUTE)
    if(NOT EXISTS "${uniapi_dir}/CMakeLists.txt")
        message(FATAL_ERROR "KAAPLAY_UNIAPI: ${uniapi_dir} isn't uniapi (no CMakeLists.txt)")
    endif()
    set(FETCHCONTENT_SOURCE_DIR_UNIAPI "${uniapi_dir}")
    message(STATUS "uniapi: the local checkout ${uniapi_dir}")
else()
    set(uniapi_ref "${KAAPLAY_UNIAPI}")
    message(STATUS "uniapi: ${KAAPLAY_UNIAPI} of ${KAAPLAY_UNIAPI_REPOSITORY}")
endif()
# MSVC's Debug: without /RTC1 (its run-time checks). uniapi builds its embed tool with /O2 in every
# build type (it runs at each build), and cl refuses /O2 together with /RTC1.
if(MSVC)
    foreach(flags CMAKE_C_FLAGS_DEBUG CMAKE_CXX_FLAGS_DEBUG)
        string(REPLACE "/RTC1" "" ${flags} "${${flags}}")
    endforeach()
endif()
set(UNIAPI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(UNIAPI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(uniapi GIT_REPOSITORY "${KAAPLAY_UNIAPI_REPOSITORY}" GIT_TAG "${uniapi_ref}")
FetchContent_MakeAvailable(uniapi)

# --- FFmpeg (libavformat, libavcodec, libavutil, libswscale, libswresample) ----------------
set(KAAPLAY_FFMPEG_LIBS avformat avcodec avfilter avutil swscale swresample)
if(WIN32)
    # A folder holding include/, lib/*.lib and bin/*.dll (an FFmpeg "shared" build). Empty: the
    # LGPL shared build of FFmpeg 8.1 from BtbN/FFmpeg-Builds is downloaded once into the build folder.
    set(FFMPEG_ROOT "" CACHE PATH "FFmpeg shared build (include/, lib/, bin/); empty downloads one")
    set(KAAPLAY_FFMPEG_URL
        "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip"
        CACHE STRING "FFmpeg build downloaded when FFMPEG_ROOT is empty")
    if(NOT FFMPEG_ROOT)
        FetchContent_Declare(ffmpeg_prebuilt URL "${KAAPLAY_FFMPEG_URL}")
        FetchContent_MakeAvailable(ffmpeg_prebuilt)
        set(FFMPEG_ROOT "${ffmpeg_prebuilt_SOURCE_DIR}")
    endif()
    if(NOT EXISTS "${FFMPEG_ROOT}/include/libavcodec/avcodec.h")
        message(FATAL_ERROR "FFMPEG_ROOT (${FFMPEG_ROOT}) has no include/libavcodec/avcodec.h")
    endif()
    add_library(kaaplay_ffmpeg INTERFACE)
    target_include_directories(kaaplay_ffmpeg SYSTEM INTERFACE "${FFMPEG_ROOT}/include")
    foreach(lib ${KAAPLAY_FFMPEG_LIBS})
        target_link_libraries(kaaplay_ffmpeg INTERFACE "${FFMPEG_ROOT}/lib/${lib}.lib")
    endforeach()
    file(GLOB KAAPLAY_FFMPEG_DLLS "${FFMPEG_ROOT}/bin/*.dll")
    list(FILTER KAAPLAY_FFMPEG_DLLS EXCLUDE REGEX "avdevice")  # (devices: KAAPlay doesn't use them)
elseif(APPLE AND FFMPEG_ROOT)
    # The FFmpeg cmake/ffmpeg-macos.sh builds (build.sh package): universal, LGPL, for the oldest
    # macOS. Its dylibs go into the app (Contents/Frameworks), found there through the rpath.
    if(NOT EXISTS "${FFMPEG_ROOT}/include/libavcodec/avcodec.h")
        message(FATAL_ERROR "FFMPEG_ROOT (${FFMPEG_ROOT}) has no include/libavcodec/avcodec.h")
    endif()
    add_library(kaaplay_ffmpeg INTERFACE)
    target_include_directories(kaaplay_ffmpeg SYSTEM INTERFACE "${FFMPEG_ROOT}/include")
    foreach(lib ${KAAPLAY_FFMPEG_LIBS})
        target_link_libraries(kaaplay_ffmpeg INTERFACE "${FFMPEG_ROOT}/lib/lib${lib}.dylib")
    endforeach()
    # Each library once, as its install name (lib<name>.<major>.dylib); dav1d's with them.
    file(GLOB KAAPLAY_FFMPEG_DYLIBS "${FFMPEG_ROOT}/lib/lib*.*.dylib")
else()
    find_package(PkgConfig REQUIRED)
    # FFmpeg 6.0 or newer (libavutil 58): AVFrame.duration, and the channel layouts of 5.1.
    # build.sh says so before this does, with what to install.
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavfilter libavutil>=58 libswscale libswresample)
    add_library(kaaplay_ffmpeg INTERFACE)
    target_link_libraries(kaaplay_ffmpeg INTERFACE PkgConfig::FFMPEG)
endif()

# --- The player ---------------------------------------------------------------------------
find_package(Threads REQUIRED)

# The self-test (kaaplay --selftest=<folder>, build.ps1 -Debug test, build.sh --debug test): only
# in the debug build (ON). A release (OFF, the default) has none of it: not its C++ (KAAPLAY_TESTS),
# nor its switches, and web/ is embedded without its "// #if TESTS" regions and "// #file TESTS"
# files (cmake/strip_tests.cmake).
option(KAAPLAY_TESTS "The self-test and its switches in the program (the debug build)" OFF)
option(KAAPLAY_EMBED_WEB "Compile web/ into the program (OFF serves it from the source folder: edit and press F5)" ON)
if(NOT KAAPLAY_TESTS AND NOT KAAPLAY_EMBED_WEB)
    message(FATAL_ERROR "KAAPLAY_TESTS=OFF needs KAAPLAY_EMBED_WEB=ON (served from the source folder, the page has its tests)")
endif()

add_executable(kaaplay WIN32 src/main.cpp src/player.cpp src/slot_pool.cpp src/tempo.cpp src/export.cpp src/folder.cpp)
# Pictures drawn natively under the page (uniapi's underlay): Direct3D 11 on Windows; elsewhere
# not yet (the page draws them).
if(WIN32)
    target_sources(kaaplay PRIVATE src/native_video_windows.cpp src/native_hdr_windows.cpp)
    target_link_libraries(kaaplay PRIVATE d3d11 dxgi d3dcompiler)
else()
    target_sources(kaaplay PRIVATE src/native_video_none.cpp)
endif()
if(KAAPLAY_TESTS)
    target_sources(kaaplay PRIVATE src/testing.cpp)
    target_compile_definitions(kaaplay PRIVATE KAAPLAY_TESTS)
endif()
target_link_libraries(kaaplay PRIVATE uniapi kaaplay_ffmpeg Threads::Threads)
# The program is kaaplay (kaaplay.exe); the app is called KAAPlay (window, menu entry, About).
set_target_properties(kaaplay PROPERTIES OUTPUT_NAME kaaplay RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_definitions(kaaplay PRIVATE KAAPLAY_VERSION="${PROJECT_VERSION}")
if(MSVC)
    # A GUI app (no console window) that still starts at a portable main().
    target_link_options(kaaplay PRIVATE /ENTRY:mainCRTStartup)
    target_compile_options(kaaplay PRIVATE /W4 /utf-8 /wd4100)
else()
    target_compile_options(kaaplay PRIVATE -Wall -Wextra)
endif()

set(web_dir "${CMAKE_CURRENT_SOURCE_DIR}/web")
if(NOT KAAPLAY_TESTS)
    # A final build embeds a copy of web/ without its tests, kept up to date at every build.
    set(web_stage "${CMAKE_BINARY_DIR}/web-final")
    set(strip_script "${CMAKE_CURRENT_SOURCE_DIR}/cmake/strip_tests.cmake")
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DSOURCE=${web_dir}" "-DSTAGE=${web_stage}" -P "${strip_script}"
                    RESULT_VARIABLE strip_result)
    if(NOT strip_result EQUAL 0)
        message(FATAL_ERROR "web/ without its tests: cmake/strip_tests.cmake failed")
    endif()
    file(GLOB_RECURSE web_sources CONFIGURE_DEPENDS "${web_dir}/*")
    add_custom_command(
        OUTPUT "${CMAKE_BINARY_DIR}/web-final.stamp"
        COMMAND "${CMAKE_COMMAND}" "-DSOURCE=${web_dir}" "-DSTAGE=${web_stage}" -P "${strip_script}"
        COMMAND "${CMAKE_COMMAND}" -E touch "${CMAKE_BINARY_DIR}/web-final.stamp"
        DEPENDS ${web_sources} "${strip_script}"
        COMMENT "web/ without its tests (a final build)"
        VERBATIM)
    set(web_dir "${web_stage}")
endif()
if(KAAPLAY_EMBED_WEB)
    # player.js and the modules it imports as one script (esbuild); audio-worklet.js, which the
    # AudioWorklet loads by its URL, stays a file of its own.
    uniapi_embed(kaaplay kaaplay_web "${web_dir}" BUNDLE player.js)
    if(NOT KAAPLAY_TESTS)
        add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/uniapi_embed_kaaplay_web.cpp" APPEND
                           DEPENDS "${CMAKE_BINARY_DIR}/web-final.stamp")
    endif()
    target_compile_definitions(kaaplay PRIVATE KAAPLAY_EMBED_WEB)
else()
    target_compile_definitions(kaaplay PRIVATE KAAPLAY_WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web")
endif()
# The icon (assets/kaaplay.svg; on Windows its .ico, 16 to 256 px): the .exe's, the taskbar's and
# the window's; macOS's bundle and the Linux menu's from the SVG (uniapi_install).
uniapi_icon(kaaplay "${CMAKE_CURRENT_SOURCE_DIR}/assets/kaaplay.ico"
            NAME "KAAPlay" DESCRIPTION "KAAPlay video player" VERSION ${PROJECT_VERSION}
            COPYRIGHT "© 2026 Bouncyball")

if(WIN32 AND KAAPLAY_FFMPEG_DLLS)
    # FFmpeg's DLLs next to the program, so it runs from the build folder.
    add_custom_command(TARGET kaaplay POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${KAAPLAY_FFMPEG_DLLS} "$<TARGET_FILE_DIR:kaaplay>"
        VERBATIM)
    install(FILES ${KAAPLAY_FFMPEG_DLLS} DESTINATION bin)
endif()
if(MSVC)
    # The Visual C++ runtime beside the program when installed (build.ps1 package's zip): it then
    # runs on a PC without the redistributable. Only the three DLLs kaaplay.exe loads, not the
    # whole set CMake knows (concrt140, msvcp140_1, _2, _atomic_wait, _codecvt_ids: nothing here
    # loads them; FFmpeg's DLLs are MinGW's and need none of it). The UCRT is Windows 10's own.
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
    set(CMAKE_INSTALL_UCRT_LIBRARIES OFF)
    include(InstallRequiredSystemLibraries)
    list(FILTER CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS INCLUDE REGEX "/(msvcp140|vcruntime140|vcruntime140_1)\\.dll$")
    install(PROGRAMS ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} DESTINATION bin)
endif()
if(APPLE AND KAAPLAY_FFMPEG_DYLIBS)
    # FFmpeg's dylibs: from FFMPEG_ROOT in the build folder, from the app's Frameworks installed;
    # their licenses and source in Resources/Licenses. Before uniapi_install, whose signature seals
    # the bundle as it is then.
    set_target_properties(kaaplay PROPERTIES BUILD_RPATH "${FFMPEG_ROOT}/lib"
                                             INSTALL_RPATH "@executable_path/../Frameworks")
    install(FILES ${KAAPLAY_FFMPEG_DYLIBS} DESTINATION "KAAPlay.app/Contents/Frameworks")
    install(DIRECTORY "${FFMPEG_ROOT}/licenses/" DESTINATION "KAAPlay.app/Contents/Resources/Licenses")
endif()
# Linux: the types of the files src/folder.cpp counts as media (its kExtensions), by
# shared-mime-info's names, so that the file manager offers KAAPlay for them ("Open with"). Where
# a type was renamed (Matroska, AVI, WAV: 2.x names them without x-), both names: an older
# desktop knows only the first.
set(KAAPLAY_MIME_TYPES
    video/x-matroska video/matroska video/mp4 video/x-m4v video/quicktime video/x-msvideo video/vnd.avi
    video/webm video/x-ms-wmv video/x-flv video/mp2t video/mpeg video/ogg video/3gpp
    audio/mpeg audio/mp4 audio/x-m4a audio/aac audio/flac audio/x-wav audio/vnd.wave audio/ogg
    audio/x-vorbis+ogg audio/x-opus+ogg audio/x-ms-wma audio/ac3 audio/vnd.dts
    audio/x-matroska audio/matroska)
uniapi_install(kaaplay NAME "KAAPlay" ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/kaaplay.svg" VERSION ${PROJECT_VERSION}
               COMMENT "Video player" CATEGORIES AudioVideo Video Player MIME_TYPES ${KAAPLAY_MIME_TYPES})
