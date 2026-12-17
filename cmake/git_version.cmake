macro(set_git_version version)
    # Generate git version info
    if (EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/.git)
        execute_process(
                COMMAND git describe --always --tags --long --dirty=+
                RESULT_VARIABLE _ulog_git_rc
                OUTPUT_VARIABLE ${version}
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
                WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        )
        if (NOT _ulog_git_rc EQUAL 0 OR "${${version}}" STREQUAL "")
            if (DEFINED PROJECT_VERSION)
                set(${version} "v${PROJECT_VERSION}-unknown")
            else ()
                set(${version} "v0.0.0-0-not_git_repo")
            endif ()
        endif ()
        unset(_ulog_git_rc)
    else ()
        set(${version} "v0.0.0-0-not_git_repo")
    endif ()
endmacro()
