cmake_minimum_required(VERSION 3.28)

# APPLE is initialized by project(), but deployment selection must precede it.
if (CMAKE_HOST_APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    if (NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "15.0" CACHE STRING "Minimum macOS deployment version" FORCE)
    endif ()
endif ()

# Select the native Windows toolchain before project() enables C and C++.
if (CMAKE_HOST_WIN32 AND NOT CMAKE_SYSTEM_NAME AND NOT CMAKE_TOOLCHAIN_FILE
        AND NOT DEFINED ENV{CMAKE_TOOLCHAIN_FILE})
    if (CMAKE_GENERATOR STREQUAL "Ninja")
        # The runtime uses __int128, which cl.exe does not provide.
        if (NOT CMAKE_C_COMPILER AND NOT DEFINED ENV{CC})
            set(CMAKE_C_COMPILER clang-cl)
        endif ()
        if (NOT CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX})
            set(CMAKE_CXX_COMPILER clang-cl)
        endif ()
    endif ()
    if (DEFINED ENV{VCPKG_INSTALLATION_ROOT})
        # CMake embeds this path in a quoted include() in CMakeSystem.cmake.
        string(REPLACE "\\" "/" CMAKE_TOOLCHAIN_FILE
            "$ENV{VCPKG_INSTALLATION_ROOT}/scripts/buildsystems/vcpkg.cmake")
        if (DEFINED ENV{VCPKG_DEFAULT_TRIPLET})
            set(VCPKG_TARGET_TRIPLET "$ENV{VCPKG_DEFAULT_TRIPLET}" CACHE STRING "vcpkg target triplet")
        endif ()
    endif ()
endif ()

project(ryo LANGUAGES C CXX)

if (APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS "15.0")
    message(FATAL_ERROR "Ryo requires a macOS deployment target of 15.0 or later")
endif ()

if (NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build configuration" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif ()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # Generate the compile_commands.json file for clangd

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# LLVMConfig.cmake selects the SDK's MSVC runtime. Load it before creating
# targets so the compiler, executable and tests use the same CRT.
find_package(LLVM CONFIG REQUIRED)

add_library(project_options INTERFACE)
target_compile_features(project_options INTERFACE cxx_std_23)

option(ENABLE_NO_EXCEPTIONS "Disable exceptions" ON)
option(ENABLE_NO_RTTI "Disable RTTI" ON)
option(ENABLE_SANITIZER "Enable sanitizer" OFF)

if (ENABLE_SANITIZER)
    target_compile_options(project_options INTERFACE
        $<$<CONFIG:Debug>:-fsanitize=address,undefined -fno-omit-frame-pointer>
    )
    target_link_options(project_options INTERFACE
        $<$<CONFIG:Debug>:-fsanitize=address,undefined>
    )
endif ()

if (CMAKE_PROJECT_NAME STREQUAL PROJECT_NAME)
    include(CTest)
    if (BUILD_TESTING)
        add_subdirectory(Tests)
    endif ()
endif ()

if (MSVC)
    target_compile_options(project_options INTERFACE
        /W4
        $<$<BOOL:${ENABLE_NO_EXCEPTIONS}>:/EHs-c->
        $<$<BOOL:${ENABLE_NO_RTTI}>:/GR->
    )
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # The third-party doctest header includes deprecated <ciso646> for Clang.
    # Keep Werror on production targets while allowing the internal test target
    # to consume that header without promoting its system-header warning.
    target_compile_options(project_options INTERFACE
        $<$<BOOL:${ENABLE_NO_EXCEPTIONS}>:-fno-exceptions>
        $<$<BOOL:${ENABLE_NO_RTTI}>:-fno-rtti>
        -Wall -Wextra -Wpedantic
        "$<$<NOT:$<STREQUAL:$<TARGET_PROPERTY:NAME>,RyoInternalTest>>:-Werror>"
    )
endif ()

add_subdirectory(vendor)
add_subdirectory(Runtime)
add_subdirectory(Compiler)
add_subdirectory(Main)

add_custom_target(ryo_stdlib ALL
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${CMAKE_BINARY_DIR}/share/std"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/share/std"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/Stdlib" "${CMAKE_BINARY_DIR}/share/std"
    COMMENT "Updating bundled standard library")
add_dependencies(ryo ryo_stdlib)
if (TARGET RyoInternalTest)
    add_dependencies(RyoInternalTest ryo_stdlib)
endif ()
install(DIRECTORY Stdlib/ DESTINATION share/std PATTERN ".DS_Store" EXCLUDE)
