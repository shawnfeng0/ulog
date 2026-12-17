cmake_minimum_required(VERSION 3.16...3.31)

# Set cmake_policies
include(cmake/policy.cmake)
use_cmake_policy()

set(ULOG_TOP_LEVEL OFF)
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(ULOG_TOP_LEVEL ON)
endif ()

option(ULOG_BUILD_EXAMPLES "Build examples" OFF)
option(ULOG_BUILD_TESTS "Build tests" OFF)
option(ULOG_BUILD_TOOLS "Build tools" ${ULOG_TOP_LEVEL})
option(ULOG_BUILD_FMT "Build C++ {fmt}/std::format frontend target" ${ULOG_TOP_LEVEL})
option(ULOG_BUILD_ASYNC "Build C++ async sink target (requires zeroring)" ${ULOG_TOP_LEVEL})
option(ULOG_INSTALL "Generate CMake install rules for ulog" ${ULOG_TOP_LEVEL})

set(_ulog_need_cxx OFF)
if (ULOG_BUILD_FMT OR ULOG_BUILD_ASYNC OR ULOG_BUILD_TOOLS OR ULOG_BUILD_TESTS OR ULOG_BUILD_EXAMPLES)
    set(_ulog_need_cxx ON)
endif ()

if (_ulog_need_cxx)
    project(ulog VERSION 0.6.2 LANGUAGES C CXX)
else ()
    project(ulog VERSION 0.6.2 LANGUAGES C)
endif ()

if (ULOG_TOP_LEVEL)
    if (NOT DEFINED CMAKE_C_STANDARD)
        set(CMAKE_C_STANDARD 11)
    endif ()
    set(CMAKE_C_STANDARD_REQUIRED ON)
    set(CMAKE_C_EXTENSIONS OFF)

    if (_ulog_need_cxx)
        if (NOT DEFINED CMAKE_CXX_STANDARD)
            set(CMAKE_CXX_STANDARD 17)
        endif ()
        set(CMAKE_CXX_STANDARD_REQUIRED ON)
        set(CMAKE_CXX_EXTENSIONS OFF)
    endif ()
endif ()

# Generate git version info
include(cmake/git_version.cmake)
set_git_version(ULOG_GIT_TAG)
message(STATUS "ulog version: ${ULOG_GIT_TAG}")

function(ulog_set_warnings target)
    if (MSVC)
        target_compile_options(${target} PRIVATE /W4)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    elseif (CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang" OR
            CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif ()
endfunction()

include(GNUInstallDirs)

# ulog library (pure C11 core, no external dependencies)
add_library(ulog src/ulog.c)
add_library(ulog::ulog ALIAS ulog)
target_compile_features(ulog PUBLIC c_std_11)
target_include_directories(ulog PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
ulog_set_warnings(ulog)

# ulog_async: C++ async sink wrapper backed by zeroring
if (ULOG_BUILD_ASYNC OR ULOG_BUILD_TOOLS OR ULOG_BUILD_TESTS OR ULOG_BUILD_EXAMPLES)
    include(cmake/zeroring.cmake)
    find_package(Threads REQUIRED)
    add_library(ulog_async INTERFACE)
    add_library(ulog::async ALIAS ulog_async)
    set_target_properties(ulog_async PROPERTIES EXPORT_NAME async)
    target_compile_features(ulog_async INTERFACE cxx_std_17)
    target_include_directories(ulog_async INTERFACE
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    )
    target_link_libraries(ulog_async INTERFACE ulog zeroring::zeroring Threads::Threads)
endif ()

# Optional compression dependencies for tools and tests
if (ULOG_BUILD_TOOLS OR ULOG_BUILD_TESTS)
    include(cmake/zstd.cmake)
    find_package(ZLIB REQUIRED)
    include(cmake/lz4.cmake)
endif ()

# ulog_fmt: header-only C++ frontend with {fmt}-style format strings
if (ULOG_BUILD_FMT OR ULOG_BUILD_TESTS)
    include(cmake/fmt.cmake)
    add_library(ulog_fmt INTERFACE)
    add_library(ulog::fmt ALIAS ulog_fmt)
    set_target_properties(ulog_fmt PROPERTIES EXPORT_NAME fmt)
    target_compile_features(ulog_fmt INTERFACE cxx_std_17)
    target_include_directories(ulog_fmt INTERFACE
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    )
    target_link_libraries(ulog_fmt INTERFACE ulog ulog_fmt_dep)
    target_compile_definitions(ulog_fmt INTERFACE ULOG_FMT_AVAILABLE=1)
endif ()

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
endif ()

# Install & CMake package config
if (ULOG_INSTALL)
    include(CMakePackageConfigHelpers)

    set(ULOG_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/ulog" CACHE PATH
            "Installation directory for CMake package config files")

    set(_ulog_export_targets ulog)
    set(ULOG_EXPORT_FMT FALSE)
    set(ULOG_EXPORT_FMT_SYSTEM FALSE)
    set(ULOG_EXPORT_ASYNC FALSE)

    if (TARGET ulog_fmt AND NOT ULOG_FMT_BACKEND STREQUAL "FETCHED")
        set(ULOG_EXPORT_FMT TRUE)
        if (ULOG_FMT_BACKEND STREQUAL "SYSTEM")
            set(ULOG_EXPORT_FMT_SYSTEM TRUE)
        endif ()
        list(APPEND _ulog_export_targets ulog_fmt ulog_fmt_dep)
    endif ()

    if (TARGET ulog_async AND ULOG_ZERORING_IMPORTED)
        set(ULOG_EXPORT_ASYNC TRUE)
        list(APPEND _ulog_export_targets ulog_async)
    endif ()

    install(TARGETS ${_ulog_export_targets}
            EXPORT ulogTargets
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )

    install(EXPORT ulogTargets
            FILE ulogTargets.cmake
            NAMESPACE ulog::
            DESTINATION "${ULOG_INSTALL_CMAKEDIR}"
    )

    configure_package_config_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/ulogConfig.cmake.in"
            "${CMAKE_CURRENT_BINARY_DIR}/ulogConfig.cmake"
            INSTALL_DESTINATION "${ULOG_INSTALL_CMAKEDIR}"
    )

    write_basic_package_version_file(
            "${CMAKE_CURRENT_BINARY_DIR}/ulogConfigVersion.cmake"
            VERSION ${PROJECT_VERSION}
            COMPATIBILITY SameMinorVersion
    )

    install(FILES
            "${CMAKE_CURRENT_BINARY_DIR}/ulogConfig.cmake"
            "${CMAKE_CURRENT_BINARY_DIR}/ulogConfigVersion.cmake"
            DESTINATION "${ULOG_INSTALL_CMAKEDIR}"
    )

    set(_ulog_hdr_excludes
            PATTERN "file_writer_deflate.h" EXCLUDE
            PATTERN "file_writer_lz4.h" EXCLUDE
            PATTERN "file_writer_zstd.h" EXCLUDE)
    if (NOT ULOG_EXPORT_FMT)
        list(APPEND _ulog_hdr_excludes PATTERN "ulog_fmt.h" EXCLUDE)
    endif ()
    if (NOT ULOG_EXPORT_ASYNC)
        list(APPEND _ulog_hdr_excludes PATTERN "sink_async_wrapper.h" EXCLUDE)
    endif ()
    install(DIRECTORY include/ulog
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
            FILES_MATCHING PATTERN "*.h" ${_ulog_hdr_excludes}
    )
    unset(_ulog_hdr_excludes)

    if (ULOG_BUILD_TOOLS)
        install(TARGETS logroller
                RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        )
    endif ()
endif ()
