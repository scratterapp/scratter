# Links the VC++ runtime into release builds (#408), since Windows lacks its DLLs. Must come before
# any target.

if(NOT MSVC OR AM_WITH_CEF)
    return()
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "$<IF:$<CONFIG:Debug>,MultiThreadedDebugDLL,MultiThreaded>")
# Dependencies asking for CMake < 3.15 would ignore it otherwise.
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
