# Run at build time so the revision follows new commits without reconfiguring.
# Inputs: SOURCE_DIR, OUTPUT_FILE, APP_VERSION
set(version "${APP_VERSION}")

if(EXISTS "${SOURCE_DIR}/.git")
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" describe --always --dirty --exclude=*
            WORKING_DIRECTORY "${SOURCE_DIR}"
            OUTPUT_VARIABLE revision
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE result)
        if(result EQUAL 0 AND revision)
            string(APPEND version " (${revision})")
        endif()
    endif()
endif()

set(content "#pragma once\n#define QREOLINK_VERSION \"${version}\"\n")
set(previous "")
if(EXISTS "${OUTPUT_FILE}")
    file(READ "${OUTPUT_FILE}" previous)
endif()
# Keep the timestamp when nothing changed to avoid needless rebuilds.
if(NOT content STREQUAL previous)
    file(WRITE "${OUTPUT_FILE}" "${content}")
endif()
