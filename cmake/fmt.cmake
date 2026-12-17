# Locate the {fmt} formatting library, using this priority order:
#
#   1. C++20 standard library std::format  (when C++20+ is already enabled)
#   2. System-installed {fmt} library >= 9.0 (find_package)
#   3. Automatic download of a fixed-version {fmt} via FetchContent

if (TARGET ulog_fmt_dep)
    return()
endif ()

option(ULOG_FMT_PREFER_STD_FORMAT "Use C++20 std::format when C++ standard >= 20" ON)

set(_ulog_cxx_is_20 FALSE)
if (DEFINED CMAKE_CXX_STANDARD AND CMAKE_CXX_STANDARD GREATER_EQUAL 20)
    set(_ulog_cxx_is_20 TRUE)
elseif (CMAKE_CXX_FLAGS MATCHES "(^| )-std=(c|gnu)\\+\\+(20|23|26|2a|2b)($| )")
    set(_ulog_cxx_is_20 TRUE)
endif ()

# --- Priority 1: C++20 std::format (only if C++20+ is already active) ---
if (ULOG_FMT_PREFER_STD_FORMAT AND _ulog_cxx_is_20)
    include(CheckCXXSourceCompiles)
    check_cxx_source_compiles([=[
#include <format>
int main() { return std::format("{}", 42).size() > 0 ? 0 : 1; }
]=] ULOG_HAS_STD_FORMAT)
    if (ULOG_HAS_STD_FORMAT)
        add_library(ulog_fmt_dep INTERFACE)
        target_compile_features(ulog_fmt_dep INTERFACE cxx_std_20)
        target_compile_definitions(ulog_fmt_dep INTERFACE ULOG_FMT_USE_STD=1)
        set(ULOG_FMT_BACKEND "STD")
        message(STATUS "ulog_fmt: using std::format (C++20 standard library)")
        return()
    endif ()
endif ()

# --- Priority 2: system-installed {fmt} >= 9.0 ---
find_package(fmt 9.0 QUIET)
if (fmt_FOUND)
    add_library(ulog_fmt_dep INTERFACE)
    target_link_libraries(ulog_fmt_dep INTERFACE fmt::fmt)
    target_compile_definitions(ulog_fmt_dep INTERFACE ULOG_FMT_USE_STD=0)
    set(ULOG_FMT_BACKEND "SYSTEM")
    message(STATUS "ulog_fmt: using system {fmt} ${fmt_VERSION}")
    return()
endif ()

# --- Priority 3: download {fmt} 11.1.4 via FetchContent ---
include(FetchContent)
FetchContent_Declare(
        fmt
        URL https://github.com/fmtlib/fmt/archive/refs/tags/11.1.4.zip
        URL_HASH SHA256=7e85cbf6125a76daa0f83cd9240eff863d988aca68cd5f66c01ff7b59fa886b6
)
set(FMT_DOC OFF CACHE BOOL "" FORCE)
set(FMT_TEST OFF CACHE BOOL "" FORCE)
set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(fmt)
add_library(ulog_fmt_dep INTERFACE)
target_include_directories(ulog_fmt_dep INTERFACE $<BUILD_INTERFACE:${fmt_SOURCE_DIR}/include>)
target_compile_definitions(ulog_fmt_dep INTERFACE FMT_HEADER_ONLY=1 ULOG_FMT_USE_STD=0)
set(ULOG_FMT_BACKEND "FETCHED")
message(STATUS "ulog_fmt: using downloaded {fmt} 11.1.4 (header-only)")
