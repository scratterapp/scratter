if(WIN32)
    set(_am_cef_platform windows64)
else()
    set(_am_cef_platform linux64)
endif()
set(CEF_ROOT "${PROJECT_SOURCE_DIR}/third_party/cef/${_am_cef_platform}"
    CACHE PATH "Our CEF build (a CEF binary distribution built with AAC)")

if(NOT EXISTS "${CEF_ROOT}/cmake/cef_variables.cmake")
    set(CEF_FOUND FALSE)
    if(CEF_FIND_REQUIRED)
        message(FATAL_ERROR
            "CEF not found in ${CEF_ROOT}. Build it as the \"Building CEF with AAC\" "
            "section of docs/CEF.md describes, "
            "or point CEF_ROOT at a CEF binary distribution.")
    endif()
    return()
endif()

# Replaces CEF's FindCEF.cmake, which has the same name.
set(_CEF_ROOT "${CEF_ROOT}")
set(_CEF_ROOT_EXPLICIT 1)
if(WIN32)
    # CEF's wrapper defaults to /MT and ours is /MD; MSVC won't link the two.
    set(CEF_RUNTIME_LIBRARY_FLAG /MD)
endif()
enable_language(C) # cef_variables checks C compiler flags too.
list(APPEND CMAKE_MODULE_PATH "${CEF_ROOT}/cmake")
include(cef_variables)
include(cef_macros)

# We only build a Release CEF; a Debug daemon links it fine over the C interface.
if(NOT EXISTS "${CEF_BINARY_DIR}/${CMAKE_SHARED_LIBRARY_PREFIX}cef${CMAKE_SHARED_LIBRARY_SUFFIX}")
    set(CEF_BINARY_DIR "${CEF_BINARY_DIR_RELEASE}")
endif()
if(WIN32)
    set(_am_cef_lib "${CEF_BINARY_DIR}/libcef.lib")
else()
    set(_am_cef_lib "${CEF_BINARY_DIR}/libcef.so")
endif()
if(NOT EXISTS "${_am_cef_lib}")
    message(FATAL_ERROR "${CEF_ROOT} has no ${_am_cef_lib}")
endif()

# A newer compiler can warn in CEF's code, so no -Werror there.
list(REMOVE_ITEM CEF_COMPILER_FLAGS -Werror /WX)
list(REMOVE_ITEM CEF_CXX_COMPILER_FLAGS -Werror /WX)
add_subdirectory("${CEF_LIBCEF_DLL_WRAPPER_PATH}" "${CMAKE_BINARY_DIR}/libcef_dll_wrapper"
                 EXCLUDE_FROM_ALL)

add_library(CEF::CEF INTERFACE IMPORTED)
target_include_directories(CEF::CEF SYSTEM INTERFACE "${CEF_ROOT}")
target_link_libraries(CEF::CEF INTERFACE libcef_dll_wrapper "${_am_cef_lib}" ${CEF_STANDARD_LIBS})

file(STRINGS "${CEF_ROOT}/include/cef_version.h" _am_cef_version_line
     REGEX "^#define CEF_VERSION \"")
string(REGEX REPLACE "^#define CEF_VERSION \"([^\"]*)\".*" "\\1" CEF_VERSION_STRING
       "${_am_cef_version_line}")
message(STATUS "Found CEF ${CEF_VERSION_STRING} in ${CEF_ROOT}")
set(CEF_FOUND TRUE)

function(am_cef_copy_runtime target)
    COPY_FILES(${target} "${CEF_BINARY_FILES}" "${CEF_BINARY_DIR}" "$<TARGET_FILE_DIR:${target}>")
    COPY_FILES(${target} "${CEF_RESOURCE_FILES}" "${CEF_RESOURCE_DIR}" "$<TARGET_FILE_DIR:${target}>")
    if(NOT WIN32)
        set_target_properties(${target} PROPERTIES BUILD_RPATH "$ORIGIN")
    endif()
endfunction()
