cmake_minimum_required(VERSION 3.20)

project(ultramodern)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED True)
set(CMAKE_CXX_EXTENSIONS OFF)

set(PSR_PLATFORM "AUTO" CACHE STRING "Runtime platform: AUTO, WINDOWS, LINUX, or PS4")
set_property(CACHE PSR_PLATFORM PROPERTY STRINGS AUTO WINDOWS LINUX PS4)

if (PSR_PLATFORM STREQUAL "AUTO")
    if (WIN32)
        set(_PSR_PLATFORM_DEFAULT "WINDOWS")
    elseif (UNIX)
        set(_PSR_PLATFORM_DEFAULT "LINUX")
    else()
        message(FATAL_ERROR "Could not infer PSR_PLATFORM; set it explicitly")
    endif()
    set(PSR_PLATFORM "${_PSR_PLATFORM_DEFAULT}" CACHE STRING
        "Runtime platform: AUTO, WINDOWS, LINUX, or PS4" FORCE)
endif()

if (NOT PSR_PLATFORM MATCHES "^(WINDOWS|LINUX|PS4)$")
    message(FATAL_ERROR "Unsupported PSR_PLATFORM='${PSR_PLATFORM}'")
endif()

set(ULTRAMODERN_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/audio.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/error_handling.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/events.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/input.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mesgqueue.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/misc_ultra.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer_context.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/rsp.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scheduling.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scheduler_tick.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/threadqueue.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/threads.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/timer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ultra_trace.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ultrainit.cpp"
)

if (PSR_PLATFORM STREQUAL "WINDOWS")
    list(APPEND ULTRAMODERN_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/task_win32.cpp")
elseif (PSR_PLATFORM STREQUAL "PS4")
    list(APPEND ULTRAMODERN_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/ps4/audio.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/ps4/filesystem.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/ps4/input.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/ps4/input_mapping.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/ps4/platform.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/ps4/savedata.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/ps4/system.cpp"
    )
endif()

add_library(ultramodern STATIC
    ${ULTRAMODERN_SOURCES}
)

target_include_directories(ultramodern PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include/"
    "${PROJECT_SOURCE_DIR}/../thirdparty"
    "${PROJECT_SOURCE_DIR}/../thirdparty/concurrentqueue"
    "${PROJECT_SOURCE_DIR}/../thirdparty/sse2neon"
)

target_compile_options(ultramodern PRIVATE
#    -Wall
#    -Wextra
    -Wno-unused-parameter
)

if (PSR_PLATFORM STREQUAL "WINDOWS")
    add_compile_definitions(NOMINMAX)
elseif (PSR_PLATFORM STREQUAL "PS4")
    target_compile_definitions(ultramodern PUBLIC PSR_PLATFORM_PS4=1 _GNU_SOURCE=1)
    target_link_libraries(ultramodern PUBLIC
        pthread
        SceAudioOut
        ScePad
        SceSaveData
        SceUserService
    )
endif()
