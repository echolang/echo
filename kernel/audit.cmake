# the axiom audit, run by the build after lake: `cmake -DLAKE=<lake> -P audit.cmake` in kernel/.
# every theorem Audit.lean prints may rest on propext, Classical.choice and Quot.sound and nothing else

execute_process(
    COMMAND "${LAKE}" env lean Audit.lean
    WORKING_DIRECTORY "${CMAKE_CURRENT_LIST_DIR}"
    OUTPUT_VARIABLE audit
    ERROR_VARIABLE audit_errors
    RESULT_VARIABLE status)

if(NOT status EQUAL 0)
    message(FATAL_ERROR "the kernel's axiom audit did not run:\n${audit}${audit_errors}")
endif()

file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/Audit.lean" asked REGEX "^#print axioms ")
list(LENGTH asked asked_count)
string(REPLACE "\n" ";" lines "${audit}")
set(answered 0)

foreach(line IN LISTS lines)
    if(line STREQUAL "")
        continue()
    endif()

    if(line MATCHES "^'([^']+)' does not depend on any axioms$")
        math(EXPR answered "${answered} + 1")
    elseif(line MATCHES "^'([^']+)' depends on axioms: \\[(.*)\\]$")
        set(theorem "${CMAKE_MATCH_1}")
        string(REPLACE ", " ";" axioms "${CMAKE_MATCH_2}")

        foreach(axiom IN LISTS axioms)
            if(NOT axiom MATCHES "^(propext|Classical\\.choice|Quot\\.sound)$")
                message(FATAL_ERROR "the kernel's '${theorem}' rests on '${axiom}'")
            endif()
        endforeach()

        math(EXPR answered "${answered} + 1")
    else()
        message(FATAL_ERROR "the kernel's axiom audit said what it should not:\n${line}")
    endif()
endforeach()

if(NOT answered EQUAL asked_count)
    message(FATAL_ERROR "the kernel's axiom audit answered ${answered} of ${asked_count} theorems")
endif()
