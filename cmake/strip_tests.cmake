# The page for a final build (KAAPLAY_TESTS=OFF):
# a web folder copied to STAGE without its tests.
#
#   cmake -DSOURCE=<web> -DSTAGE=<folder> -P strip_tests.cmake
#
# Scripts and markup lose the regions between a line holding "// #if TESTS" and the next line
# holding "// #endif" (both lines included; no nesting): the self-test, the bench, the debayer
# experiments and their hooks. A file whose first line holds "// #file TESTS" is left out whole.
# Every other file is copied as it is. Files are written only when they change (the embedding
# runs again only then), and files no longer in the source are removed from the stage.
# Development builds embed or serve web/ itself, where the markers are plain comments.
cmake_minimum_required(VERSION 3.18)

if(NOT SOURCE OR NOT STAGE)
    message(FATAL_ERROR "strip_tests.cmake: give -DSOURCE=<web folder> -DSTAGE=<stage folder>")
endif()

set(begin_marker "// #if TESTS")
set(end_marker "// #endif")
set(file_marker "// #file TESTS")

# `content` without its test regions (the lines that hold the markers go too).
function(strip_regions path content out)
    set(result "")
    while(TRUE)
        string(FIND "${content}" "${begin_marker}" at)
        if(at EQUAL -1)
            break()
        endif()
        # the start of the marker's line
        string(SUBSTRING "${content}" 0 ${at} before)
        string(FIND "${before}" "\n" newline REVERSE)
        math(EXPR line_start "${newline} + 1")
        string(SUBSTRING "${content}" 0 ${line_start} keep)
        string(APPEND result "${keep}")
        # the end marker after it, and no other region begun on the way
        string(LENGTH "${begin_marker}" begin_length)
        math(EXPR after_begin "${at} + ${begin_length}")
        string(SUBSTRING "${content}" ${after_begin} -1 rest)
        string(FIND "${rest}" "${end_marker}" end_at)
        if(end_at EQUAL -1)
            message(FATAL_ERROR "${path}: \"${begin_marker}\" without \"${end_marker}\"")
        endif()
        string(SUBSTRING "${rest}" 0 ${end_at} inside)
        string(FIND "${inside}" "${begin_marker}" nested)
        if(NOT nested EQUAL -1)
            message(FATAL_ERROR "${path}: \"${begin_marker}\" inside another (regions don't nest)")
        endif()
        # past the end marker's line
        string(SUBSTRING "${rest}" ${end_at} -1 rest)
        string(FIND "${rest}" "\n" newline)
        if(newline EQUAL -1)
            set(content "")
        else()
            math(EXPR next_line "${newline} + 1")
            string(SUBSTRING "${rest}" ${next_line} -1 content)
        endif()
    endwhile()
    string(APPEND result "${content}")
    string(FIND "${result}" "${end_marker}" stray)
    if(NOT stray EQUAL -1)
        message(FATAL_ERROR "${path}: \"${end_marker}\" without \"${begin_marker}\"")
    endif()
    set(${out} "${result}" PARENT_SCOPE)
endfunction()

file(GLOB_RECURSE files RELATIVE "${SOURCE}" "${SOURCE}/*")
set(staged "")
foreach(file IN LISTS files)
    set(from "${SOURCE}/${file}")
    set(to "${STAGE}/${file}")
    get_filename_component(ext "${file}" EXT)
    string(TOLOWER "${ext}" ext)
    if(ext MATCHES "\\.(js|mjs|css|html|htm)$")
        file(READ "${from}" content)
        string(FIND "${content}" "\n" first_end)
        if(first_end EQUAL -1)
            set(first_line "${content}")
        else()
            string(SUBSTRING "${content}" 0 ${first_end} first_line)
        endif()
        string(FIND "${first_line}" "${file_marker}" whole)
        if(NOT whole EQUAL -1)
            continue()  # a test file: not in the final build
        endif()
        strip_regions("${file}" "${content}" content)
        set(old "")
        if(EXISTS "${to}")
            file(READ "${to}" old)
        endif()
        if(NOT old STREQUAL content)
            file(WRITE "${to}" "${content}")
        endif()
    else()
        configure_file("${from}" "${to}" COPYONLY)  # (copies only when the file differs)
    endif()
    list(APPEND staged "${file}")
endforeach()

# What the stage holds and the source no longer does (or holds as a test file): gone.
file(GLOB_RECURSE present RELATIVE "${STAGE}" "${STAGE}/*")
foreach(file IN LISTS present)
    if(NOT file IN_LIST staged)
        file(REMOVE "${STAGE}/${file}")
    endif()
endforeach()
