file(MAKE_DIRECTORY "${TEST_ROOT}/package")
file(WRITE "${TEST_ROOT}/package/main.ryo" "package main\nfunc main() { print(1) }\n")

execute_process(COMMAND "${RYO}" compile "${TEST_ROOT}/package"
    -o "${TEST_ROOT}/main.o" RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT EXISTS "${TEST_ROOT}/main.o")
    message(FATAL_ERROR "ryo compile failed: ${diagnostic}")
endif()

execute_process(COMMAND "${RYO}" compile "${TEST_ROOT}/package"
    --emit=llvm-ir -o "${TEST_ROOT}/main.ll"
    RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT EXISTS "${TEST_ROOT}/main.ll")
    message(FATAL_ERROR "ryo compile --emit=llvm-ir failed: ${diagnostic}")
endif()

execute_process(COMMAND "${RYO}" build "${TEST_ROOT}/package"
    -o "${TEST_ROOT}/program" RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT EXISTS "${TEST_ROOT}/program")
    message(FATAL_ERROR "ryo build failed: ${diagnostic}")
endif()

