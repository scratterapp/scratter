function(am_enable_warnings target)
    if(MSVC)
        # C4324: the padding from alignas(64) is the point.
        target_compile_options(${target} PRIVATE /W4 /WX /permissive- /GR- /EHs-c- /wd4324)
        # Without this MSVC's headers warn (C4530) with exceptions off.
        target_compile_definitions(${target} PRIVATE _HAS_EXCEPTIONS=0)
    else()
        target_compile_options(${target} PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Werror
            -Wconversion
            -Wshadow
            -fno-exceptions
            -fno-rtti
        )
    endif()
endfunction()
