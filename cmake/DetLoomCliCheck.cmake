function(detloom_check_cli out_var exe timeout expected pattern)
    execute_process(COMMAND "${exe}" ${ARGN}
        RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT ${timeout})
    if(NOT "${code}" STREQUAL "${expected}" OR NOT "${out}${err}" MATCHES "${pattern}")
        message(FATAL_ERROR "Unexpected result for ${ARGN} (exit ${code})\n${out}\n${err}")
    endif()
    set(${out_var} "${out}" PARENT_SCOPE)
endfunction()