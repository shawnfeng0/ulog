# lz4::lz4 target.
#
# - Default (ULOG_LZ4_MEMORY_USAGE=14, the stock value): use the system / externally provided liblz4 if present.
# - If it is missing, or ULOG_LZ4_MEMORY_USAGE is not 14, build lz4.c from source with that LZ4_MEMORY_USAGE.
#   The hash table is a compile-time constant of liblz4 (2^N bytes): 14 = 16KB, 12 = 4KB, 10 = 1KB, so a distribution
#   liblz4 cannot go below ~20KB of compressor memory.
set(ULOG_LZ4_MEMORY_USAGE 14 CACHE STRING "LZ4_MEMORY_USAGE (10..20). Values other than 14 build lz4 from source")

if (TARGET lz4::lz4)
    return()
endif ()

set(ULOG_LZ4_BACKEND "NONE")

if (ULOG_LZ4_MEMORY_USAGE EQUAL 14)
    find_package(lz4 CONFIG QUIET)
    if (TARGET lz4::lz4)
        set(ULOG_LZ4_BACKEND "SYSTEM_CONFIG")
        message(STATUS "ulog: using system lz4 (config)")
        return()
    endif ()
    find_path(ULOG_LZ4_INCLUDE_DIR lz4.h)
    find_library(ULOG_LZ4_LIBRARY lz4)
    if (ULOG_LZ4_INCLUDE_DIR AND ULOG_LZ4_LIBRARY)
        add_library(lz4::lz4 UNKNOWN IMPORTED)
        set_target_properties(lz4::lz4 PROPERTIES
                IMPORTED_LOCATION "${ULOG_LZ4_LIBRARY}"
                INTERFACE_INCLUDE_DIRECTORIES "${ULOG_LZ4_INCLUDE_DIR}")
        set(ULOG_LZ4_BACKEND "SYSTEM_LIB")
        message(STATUS "ulog: using system lz4")
        return()
    endif ()
endif ()

message(STATUS "ulog: building lz4 from source (LZ4_MEMORY_USAGE=${ULOG_LZ4_MEMORY_USAGE})")
include(FetchContent)
FetchContent_Declare(
        lz4_src
        URL https://github.com/lz4/lz4/archive/refs/tags/v1.10.0.zip
        URL_HASH SHA256=3224b4c80f351f194984526ef396f6079bd6332dd9825c72ac0d7a37b3cdc565
        SOURCE_SUBDIR ulog_no_cmake  # only download, we compile lib/lz4.c ourselves
)
FetchContent_MakeAvailable(lz4_src)
add_library(ulog_lz4 STATIC
        ${lz4_src_SOURCE_DIR}/lib/lz4.c
        ${lz4_src_SOURCE_DIR}/lib/lz4hc.c
        ${lz4_src_SOURCE_DIR}/lib/lz4frame.c
        ${lz4_src_SOURCE_DIR}/lib/xxhash.c
)
target_include_directories(ulog_lz4 PUBLIC $<BUILD_INTERFACE:${lz4_src_SOURCE_DIR}/lib>)
target_compile_definitions(ulog_lz4
        PUBLIC $<BUILD_INTERFACE:LZ4_MEMORY_USAGE=${ULOG_LZ4_MEMORY_USAGE}>
        PRIVATE XXH_NAMESPACE=LZ4_
)
set_target_properties(ulog_lz4 PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(lz4::lz4 ALIAS ulog_lz4)
set(ULOG_LZ4_BACKEND "SOURCE")
