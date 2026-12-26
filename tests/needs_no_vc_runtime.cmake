# Fails if PROGRAM loads a Visual C++ runtime DLL (#408).

execute_process(COMMAND "${DUMPBIN}" /nologo /dependents "${PROGRAM}"
                OUTPUT_VARIABLE dlls COMMAND_ERROR_IS_FATAL ANY)
# Every program loads kernel32, so its absence means the output wasn't read.
if(NOT dlls MATCHES "[Kk][Ee][Rr][Nn][Ee][Ll]32\\.dll")
    message(FATAL_ERROR "dumpbin listed no DLLs for ${PROGRAM}:\n${dlls}")
endif()
string(TOUPPER "${dlls}" upper)
if(upper MATCHES "(MSVCP|VCRUNTIME|CONCRT|UCRTBASE|API-MS-WIN-CRT)[^\n]*")
    message(FATAL_ERROR "${PROGRAM} needs ${CMAKE_MATCH_0}")
endif()
