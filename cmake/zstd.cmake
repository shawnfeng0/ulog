option(ULOG_ZSTD_USE_STATIC "Prefer static libzstd when available" OFF)

if (TARGET ulog::zstd)
    return()
endif ()

find_package(zstd QUIET)
if (NOT zstd_FOUND)
    include(FetchContent)
    set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
            zstd
            URL https://github.com/facebook/zstd/archive/refs/tags/v1.5.6.zip
            URL_HASH SHA256=3b1c3b46e416d36931efd34663122d7f51b550c87f74de2d38249516fe7d8be5
            SOURCE_SUBDIR build/cmake
    )
    FetchContent_MakeAvailable(zstd)
endif ()

add_library(ulog_zstd INTERFACE)
add_library(ulog::zstd ALIAS ulog_zstd)

if (ULOG_ZSTD_USE_STATIC)
    set(_ulog_zstd_candidates zstd::libzstd_static libzstd_static zstd::libzstd_shared libzstd_shared)
else ()
    set(_ulog_zstd_candidates zstd::libzstd_shared libzstd_shared zstd::libzstd_static libzstd_static)
endif ()
set(_ulog_zstd_target)
foreach (_cand IN LISTS _ulog_zstd_candidates)
    if (TARGET ${_cand})
        set(_ulog_zstd_target ${_cand})
        break()
    endif ()
endforeach ()
if (_ulog_zstd_target)
    target_link_libraries(ulog_zstd INTERFACE ${_ulog_zstd_target})
else ()
    find_path(ULOG_ZSTD_INCLUDE_DIR zstd.h)
    find_library(ULOG_ZSTD_LIBRARY zstd)
    if (NOT ULOG_ZSTD_INCLUDE_DIR OR NOT ULOG_ZSTD_LIBRARY)
        message(FATAL_ERROR "ulog: zstd library not found")
    endif ()
    target_include_directories(ulog_zstd INTERFACE "${ULOG_ZSTD_INCLUDE_DIR}")
    target_link_libraries(ulog_zstd INTERFACE "${ULOG_ZSTD_LIBRARY}")
endif ()
unset(_ulog_zstd_candidates)
unset(_ulog_zstd_target)
