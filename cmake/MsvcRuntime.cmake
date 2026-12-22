# Links the Visual C++ runtime into release builds on Windows (#408). Windows
# doesn't come with its DLLs (MSVCP140.dll, VCRUNTIME140.dll), so without this
# our programs don't start on a PC where nothing else has installed them.
#
# Everything linked together has to use the same runtime, so this comes before
# any target, and covers what FetchContent builds too. The catch: a fix to the
# runtime reaches users only with a new release of ours.
#
# Debug builds (the sanitizer preset is one) keep CMake's default, the debug DLLs.
# So do builds with CEF, which are for debugging and whose wrapper FindCEF.cmake
# builds to match.

if(NOT MSVC OR AM_WITH_CEF)
    return()
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "$<IF:$<CONFIG:Debug>,MultiThreadedDebugDLL,MultiThreaded>")
# A dependency that asks for a CMake older than 3.15 would ignore it otherwise.
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
