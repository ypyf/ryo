if(APPLE)
    # Both runtime profiles use macOS 15 and belong to this toolchain build.
    add_custom_target(ryo_runtime ALL)
    foreach(profile aarch64 x86_64)
        if(profile STREQUAL "aarch64")
            set(architecture arm64)
        else()
            set(architecture x86_64)
        endif()
        set(directory "lib/runtime/${profile}-apple-macos")
        add_library(ryo_runtime_${profile} STATIC ryo_runtime.cpp)
        set_target_properties(ryo_runtime_${profile} PROPERTIES
            OSX_ARCHITECTURES "${architecture}"
            OUTPUT_NAME ryo_runtime
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${directory}")
        target_compile_options(ryo_runtime_${profile} PRIVATE
            -mmacosx-version-min=15.0 -O2 -fno-exceptions -fno-rtti -funwind-tables)
        add_dependencies(ryo_runtime ryo_runtime_${profile})
        install(TARGETS ryo_runtime_${profile} ARCHIVE DESTINATION "${directory}")
    endforeach()
else()
    # Other hosts retain the external toolchain path until native validation.
    set(RYO_RUNTIME_SOURCE_DIR "${CMAKE_BINARY_DIR}/share/runtime")
    file(MAKE_DIRECTORY "${RYO_RUNTIME_SOURCE_DIR}")
    foreach(source ryo_runtime.cpp ryo_runtime.hpp time_conversion.hpp)
        configure_file("${source}" "${RYO_RUNTIME_SOURCE_DIR}/${source}" COPYONLY)
    endforeach()
    install(FILES ryo_runtime.cpp ryo_runtime.hpp time_conversion.hpp DESTINATION share/runtime)
endif()
