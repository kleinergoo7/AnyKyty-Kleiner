set(revision unknown)
if(GIT)
    execute_process(COMMAND "${GIT}" -C "${SOURCE}" describe --tags --always
            OUTPUT_VARIABLE described RESULT_VARIABLE failed OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(failed EQUAL 0 AND NOT described STREQUAL "")
        # Patch-based builds intentionally modify the Tracy/jxrlib working
        # trees at configure time. Ignore dirty submodules when deciding
        # whether the parent checkout itself is dirty.
        execute_process(COMMAND "${GIT}" -C "${SOURCE}" status --porcelain --untracked-files=no --ignore-submodules=dirty
                OUTPUT_VARIABLE dirty OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(NOT dirty STREQUAL "")
            string(APPEND described "-dirty")
        endif()
        set(revision ${described})
    endif()
endif()
file(WRITE "${OUTPUT}.new" "#pragma once\n#define ANYPS5_RELINKER_REVISION \"${revision}\"\n")
execute_process(COMMAND ${CMAKE_COMMAND} -E copy_if_different "${OUTPUT}.new" "${OUTPUT}")
file(REMOVE "${OUTPUT}.new")
