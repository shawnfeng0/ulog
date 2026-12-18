option(ULOG_ZSTD_USE_STATIC "Prefer static libzstd when available" OFF)

if (TARGET ulog::zstd)
    return()
endif ()

set(ULOG_ZSTD_BACKEND "NONE")
set(ULOG_ZSTD_TARGET "")

find_package(zstd QUIET)
if (zstd_FOUND)
    if (ULOG_ZSTD_USE_STATIC)
        set(_ulog_zstd_candidates zstd::libzstd_static libzstd_static zstd::libzstd_shared libzstd_shared)
    else ()
        set(_ulog_zstd_candidates zstd::libzstd_shared libzstd_shared zstd::libzstd_static libzstd_static)
    endif ()
    foreach (_cand IN LISTS _ulog_zstd_candidates)
        if (TARGET ${_cand})
            set(ULOG_ZSTD_TARGET "${_cand}")
            set(ULOG_ZSTD_BACKEND "SYSTEM_PACKAGE")
            break()
        endif ()
    endforeach ()
    unset(_ulog_zstd_candidates)
endif ()

if (NOT ULOG_ZSTD_TARGET)
    find_path(ULOG_ZSTD_INCLUDE_DIR zstd.h)
    find_library(ULOG_ZSTD_LIBRARY zstd)
    if (ULOG_ZSTD_INCLUDE_DIR AND ULOG_ZSTD_LIBRARY)
        add_library(ulog::zstd_system UNKNOWN IMPORTED)
        set_target_properties(ulog::zstd_system PROPERTIES
                IMPORTED_LOCATION "${ULOG_ZSTD_LIBRARY}"
                INTERFACE_INCLUDE_DIRECTORIES "${ULOG_ZSTD_INCLUDE_DIR}")
        set(ULOG_ZSTD_TARGET "ulog::zstd_system")
        set(ULOG_ZSTD_BACKEND "SYSTEM_LIB")
    endif ()
endif ()

if (NOT ULOG_ZSTD_TARGET)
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
    if (ULOG_ZSTD_USE_STATIC)
        set(_ulog_zstd_candidates zstd::libzstd_static libzstd_static zstd::libzstd_shared libzstd_shared)
    else ()
        set(_ulog_zstd_candidates zstd::libzstd_shared libzstd_shared zstd::libzstd_static libzstd_static)
    endif ()
    foreach (_cand IN LISTS _ulog_zstd_candidates)
        if (TARGET ${_cand})
            set(ULOG_ZSTD_TARGET "${_cand}")
            set(ULOG_ZSTD_BACKEND "FETCHED")
            break()
        endif ()
    endforeach ()
    unset(_ulog_zstd_candidates)
endif ()

if (NOT ULOG_ZSTD_TARGET)
    message(FATAL_ERROR "ulog: zstd library not found")
endif ()

add_library(ulog_zstd INTERFACE)
add_library(ulog::zstd ALIAS ulog_zstd)
target_link_libraries(ulog_zstd INTERFACE "${ULOG_ZSTD_TARGET}")
