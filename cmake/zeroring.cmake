# Locate the zeroring lock-free queue library, using this priority order:
#
#   1. Explicit local checkout (-DULOG_ZERORING_LOCAL_PATH=<path> or -DULOG_USE_SIBLING_ZERORING=ON)
#   2. System-installed zeroring (find_package(zeroring))
#   3. Automatic download of zeroring v0.1.3 via FetchContent

option(ULOG_USE_SIBLING_ZERORING "Use sibling ../zeroring checkout when present" OFF)
set(ULOG_ZERORING_LOCAL_PATH "" CACHE PATH "Optional local path to a zeroring source tree")
set(ULOG_ZERORING_IMPORTED FALSE)

if (TARGET zeroring::zeroring)
    get_target_property(_ulog_zr_imported zeroring::zeroring IMPORTED)
    if (_ulog_zr_imported)
        set(ULOG_ZERORING_IMPORTED TRUE)
    endif ()
    unset(_ulog_zr_imported)
    return()
endif ()

# --- Priority 1: local checkout (explicit or sibling directory) ---
set(_ulog_zeroring_dir "${ULOG_ZERORING_LOCAL_PATH}")
if (NOT _ulog_zeroring_dir AND ULOG_USE_SIBLING_ZERORING)
    get_filename_component(_ulog_sibling_zeroring "${CMAKE_CURRENT_LIST_DIR}/../../zeroring" ABSOLUTE)
    if (EXISTS "${_ulog_sibling_zeroring}/include/zeroring/zeroring.h" AND EXISTS "${_ulog_sibling_zeroring}/CMakeLists.txt")
        set(_ulog_zeroring_dir "${_ulog_sibling_zeroring}")
    endif ()
endif ()

if (_ulog_zeroring_dir AND EXISTS "${_ulog_zeroring_dir}/CMakeLists.txt")
    set(ZERORING_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ZERORING_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ZERORING_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(ZERORING_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${_ulog_zeroring_dir}" "${CMAKE_CURRENT_BINARY_DIR}/_deps/zeroring-build" EXCLUDE_FROM_ALL)
    message(STATUS "ulog: using local zeroring from ${_ulog_zeroring_dir}")
    return()
endif ()

# --- Priority 2: system-installed zeroring ---
find_package(zeroring QUIET)
if (zeroring_FOUND)
    set(ULOG_ZERORING_IMPORTED TRUE)
    message(STATUS "ulog: using installed zeroring ${zeroring_VERSION}")
    return()
endif ()

# --- Priority 3: FetchContent zeroring v0.1.3 ---
include(FetchContent)
FetchContent_Declare(
        zeroring
        GIT_REPOSITORY https://github.com/ShawnFeng0/zeroring.git
        GIT_TAG v0.1.3
        GIT_SHALLOW TRUE
)
set(ZERORING_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZERORING_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZERORING_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(ZERORING_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(zeroring)
message(STATUS "ulog: using fetched zeroring v0.1.3")
