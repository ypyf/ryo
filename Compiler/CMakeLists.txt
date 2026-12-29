find_package(LLVM CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_library(GMP_LIBRARY NAMES gmp REQUIRED)
find_path(GMP_INCLUDE_DIR gmp.h REQUIRED)

llvm_map_components_to_libnames(RYO_LLVM_LIBS
    BitReader BitWriter Core Linker Passes Support Target TransformUtils MC AArch64 X86)

add_library(compiler
    STATIC
        src/lexer.cpp
        src/big_int.cpp
        src/big_float.cpp
        src/scalar_operator.cpp
        src/constant_expression.cpp
        src/constant_solver.cpp
        src/generic_constant.cpp
        src/generic_arguments.cpp
        src/constant_check.cpp
        src/constant_evaluator.cpp
        src/parser.cpp
        src/primitives.cpp
        src/core.cpp
        src/diagnostics.cpp
        src/storage_layout.cpp
        src/hir.cpp
        src/type_checker.cpp
        src/object_lifetimes.cpp
        src/interface_instances.cpp
        src/type_solver.cpp
        src/type_constraints.cpp
        src/effect_simplify.cpp
        src/errors.cpp
        src/control_flow.cpp
        src/ir.cpp
        src/monomorphize.cpp
        src/debug_dump.cpp
        src/driver.cpp
        src/llvm_backend.cpp
)
target_link_libraries(compiler
    PUBLIC
        project_options
        Threads::Threads
        ${GMP_LIBRARY}
        ${RYO_LLVM_LIBS}
)
target_include_directories(compiler
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
        $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/vendor/include>
)
target_include_directories(compiler PRIVATE ${GMP_INCLUDE_DIR})
target_include_directories(compiler SYSTEM PUBLIC ${LLVM_INCLUDE_DIRS})
separate_arguments(RYO_LLVM_DEFINITIONS NATIVE_COMMAND "${LLVM_DEFINITIONS}")
target_compile_definitions(compiler PUBLIC ${RYO_LLVM_DEFINITIONS})
add_library(compiler::compiler ALIAS compiler)
