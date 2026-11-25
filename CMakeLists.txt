cmake_minimum_required(VERSION 3.20)
project(KAAPlay VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
include(FetchContent)

# --- uniapi -------------------------------------------------------------------------------
# A checkout next to this one (../uniapi) is used when present, so changes to the library show
# at once; otherwise it is fetched from GitHub.
set(KAAPLAY_UNIAPI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../uniapi" CACHE PATH "uniapi source folder (fetched from GitHub when missing)")
set(UNIAPI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(UNIAPI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
if(EXISTS "${KAAPLAY_UNIAPI_DIR}/CMakeLists.txt")
    add_subdirectory("${KAAPLAY_UNIAPI_DIR}" uniapi)
else()
    FetchContent_Declare(uniapi GIT_REPOSITORY https://github.com/bouncyball-git/uniapi.git GIT_TAG main GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(uniapi)
endif()

# --- FFmpeg (libavformat, libavcodec, libavutil, libswscale, libswresample) ----------------
set(KAAPLAY_FFMPEG_LIBS avformat avcodec avutil swscale swresample)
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
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
    add_library(kaaplay_ffmpeg INTERFACE)
    target_link_libraries(kaaplay_ffmpeg INTERFACE PkgConfig::FFMPEG)
endif()

# --- The player ---------------------------------------------------------------------------
find_package(Threads REQUIRED)

add_executable(kaaplay WIN32 src/main.cpp src/player.cpp src/slot_pool.cpp)
target_link_libraries(kaaplay PRIVATE uniapi kaaplay_ffmpeg Threads::Threads)
set_target_properties(kaaplay PROPERTIES OUTPUT_NAME KAAPlay RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
target_compile_definitions(kaaplay PRIVATE KAAPLAY_VERSION="${PROJECT_VERSION}")
if(MSVC)
    # A GUI app (no console window) that still starts at a portable main().
    target_link_options(kaaplay PRIVATE /ENTRY:mainCRTStartup)
    target_compile_options(kaaplay PRIVATE /W4 /utf-8 /wd4100)
else()
    target_compile_options(kaaplay PRIVATE -Wall -Wextra)
endif()

option(KAAPLAY_EMBED_WEB "Compile web/ into the program (OFF serves it from the source folder: edit and press F5)" ON)
if(KAAPLAY_EMBED_WEB)
    uniapi_embed(kaaplay kaaplay_web "${CMAKE_CURRENT_SOURCE_DIR}/web")
    target_compile_definitions(kaaplay PRIVATE KAAPLAY_EMBED_WEB)
else()
    target_compile_definitions(kaaplay PRIVATE KAAPLAY_WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web")
endif()
uniapi_icon(kaaplay NAME "KAAPlay" DESCRIPTION "KAAPlay video player" VERSION ${PROJECT_VERSION})

if(WIN32 AND KAAPLAY_FFMPEG_DLLS)
    # FFmpeg's DLLs next to the program, so it runs from the build folder.
    add_custom_command(TARGET kaaplay POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${KAAPLAY_FFMPEG_DLLS} "$<TARGET_FILE_DIR:kaaplay>"
        VERBATIM)
    install(FILES ${KAAPLAY_FFMPEG_DLLS} DESTINATION bin)
endif()
uniapi_install(kaaplay)
