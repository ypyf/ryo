find_package(LLVM CONFIG REQUIRED)

llvm_map_components_to_libnames(RYO_LLVM_LIBS Core Support Target MC AArch64 X86)

add_library(compiler
    STATIC
        src/lexer.cpp
        src/parser.cpp
        src/semantic.cpp
        src/borrow_checker.cpp
        src/ir.cpp
        src/mir_monomorphize.cpp
        src/debug_dump.cpp
        src/driver.cpp
        src/llvm_backend.cpp
)
target_link_libraries(compiler
    PUBLIC
        project_options
        unordered_dense::unordered_dense
        ${RYO_LLVM_LIBS}
)
add_dependencies(compiler ryo_runtime)
target_compile_definitions(compiler PRIVATE
    RYO_RUNTIME_LIBRARY_PATH="$<TARGET_FILE:ryo_runtime>"
)
target_include_directories(compiler
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
        $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/vendor/include>
)
target_include_directories(compiler SYSTEM PUBLIC ${LLVM_INCLUDE_DIRS})
target_compile_definitions(compiler PUBLIC ${LLVM_DEFINITIONS})
add_library(compiler::compiler ALIAS compiler)
