file(MAKE_DIRECTORY "${TEST_ROOT}/package")
file(WRITE "${TEST_ROOT}/package/main.ryo" "package main\nfunc main() {}\n")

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

file(MAKE_DIRECTORY "${TEST_ROOT}/invalid")
file(WRITE "${TEST_ROOT}/invalid/main.ryo"
    "package main\ntype Item struct { id int }\nfunc main() { first := Item{id: 1}; second := first; print(first) }\n")

execute_process(COMMAND "${RYO}" compile "${TEST_ROOT}/invalid" --dump-on-error
    RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
string(FIND "${diagnostic}" "Ryo MIR stage=" dump_position)
if(status EQUAL 0 OR dump_position EQUAL -1)
    message(FATAL_ERROR "--dump-on-error did not emit MIR: ${diagnostic}")
endif()

