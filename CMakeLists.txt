cmake_minimum_required(VERSION 3.5...3.31)

# Set cmake_policies
include(cmake/policy.cmake)
use_cmake_policy()

project(ulog)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(ULOG_BUILD_EXAMPLES "Build examples" OFF)
option(ULOG_BUILD_TESTS "Build tests" OFF)
option(ULOG_BUILD_TOOLS "Build tools" ON)

# Generate git version info
include(cmake/git_version.cmake)
set_git_version(ULOG_GIT_TAG)
message(STATUS "ulog version: ${ULOG_GIT_TAG}")

add_definitions(-D_CRT_SECURE_NO_WARNINGS)
add_compile_options(-Wextra -Wall)

# ulog library (C11 core)
add_library(ulog src/ulog.c)
target_include_directories(ulog PUBLIC include)

# zeroring lock-free queue dependency (used by C++ async sink, examples, tools, and tests)
include(cmake/zeroring.cmake)
target_link_libraries(ulog PUBLIC zeroring::zeroring)

if (ULOG_BUILD_TOOLS OR ULOG_BUILD_TESTS)
    include(cmake/zstd.cmake)
    find_package(ZLIB REQUIRED)
    include(cmake/lz4.cmake)
endif ()

# ulog_fmt: header-only C++ frontend with {fmt}-style format strings
include(cmake/fmt.cmake)
add_library(ulog_fmt INTERFACE)
target_include_directories(ulog_fmt INTERFACE include)
target_link_libraries(ulog_fmt INTERFACE ulog ulog_fmt_dep)
target_compile_definitions(ulog_fmt INTERFACE ULOG_FMT_AVAILABLE=1)

if (ULOG_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif ()

if (ULOG_BUILD_TESTS)
    include(cmake/googletest.cmake)
    enable_testing()
    add_subdirectory(tests)
endif ()

if (ULOG_BUILD_TOOLS)
    add_subdirectory(tools)
    install(TARGETS logroller
            RUNTIME DESTINATION bin)
endif ()

# install
install(TARGETS ulog
        ARCHIVE DESTINATION lib)
install(DIRECTORY include/ulog DESTINATION include)
