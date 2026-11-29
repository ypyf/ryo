file(MAKE_DIRECTORY "${TEST_ROOT}/project")
file(MAKE_DIRECTORY "${TEST_ROOT}/project/server")
file(MAKE_DIRECTORY "${TEST_ROOT}/project/shared")
file(MAKE_DIRECTORY "${TEST_ROOT}/project/tests")
file(WRITE "${TEST_ROOT}/project/ryo.toml" "name = \"cli-test\"\n")
file(WRITE "${TEST_ROOT}/project/main.ryo" "func main() { print(1); }\n")
file(WRITE "${TEST_ROOT}/project/server/main.ryo"
    "import \"shared\";\nfunc main() { print(shared.value()); }\n")
file(WRITE "${TEST_ROOT}/project/shared/shared.ryo"
    "func value() i64 { return 73; }\n")
file(WRITE "${TEST_ROOT}/project/tests/main.ryo"
    "import \"std/testing\";\ntest \"cli pass\" { testing.expect_eq(3, 3); }\n")

execute_process(COMMAND "${RYO}" help
    RESULT_VARIABLE status OUTPUT_VARIABLE help_text ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "ryo help failed: ${diagnostic}")
endif()
foreach(required_text
        "[entry-module]"
        "Compile this directory as the entry module"
        "path is relative to the current working"
        "default: ."
        "End options; pass remaining arguments to")
    string(FIND "${help_text}" "${required_text}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "ryo help is missing: ${required_text}")
    endif()
endforeach()

execute_process(COMMAND "${RYO}" compile -o "${TEST_ROOT}/main.o"
    WORKING_DIRECTORY "${TEST_ROOT}/project"
    RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT EXISTS "${TEST_ROOT}/main.o")
    message(FATAL_ERROR "ryo compile failed: ${diagnostic}")
endif()

execute_process(COMMAND "${RYO}" compile
    --emit=llvm-ir -o "${TEST_ROOT}/main.ll"
    WORKING_DIRECTORY "${TEST_ROOT}/project"
    RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT EXISTS "${TEST_ROOT}/main.ll")
    message(FATAL_ERROR "ryo compile --emit=llvm-ir failed: ${diagnostic}")
endif()

execute_process(COMMAND "${RYO}" build -o "${TEST_ROOT}/program"
    WORKING_DIRECTORY "${TEST_ROOT}/project"
    RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT EXISTS "${TEST_ROOT}/program")
    message(FATAL_ERROR "ryo build failed: ${diagnostic}")
endif()

execute_process(COMMAND "${RYO}" compile ./server
    -o "${TEST_ROOT}/server.o"
    WORKING_DIRECTORY "${TEST_ROOT}/project"
    RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT EXISTS "${TEST_ROOT}/server.o")
    message(FATAL_ERROR "ryo compile ./server failed: ${diagnostic}")
endif()

file(MAKE_DIRECTORY "${TEST_ROOT}/standalone")
file(WRITE "${TEST_ROOT}/standalone/main.ryo" "func main() { print(7); }\n")
execute_process(COMMAND "${RYO}" run
    WORKING_DIRECTORY "${TEST_ROOT}/standalone"
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT output STREQUAL "7\n")
    message(FATAL_ERROR "standalone ryo run failed: ${diagnostic}; output=${output}")
endif()

execute_process(COMMAND "${RYO}" test tests
    WORKING_DIRECTORY "${TEST_ROOT}/project"
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE diagnostic)
if(NOT status EQUAL 0 OR NOT output STREQUAL "PASS tests/main.ryo:2 cli pass\n")
    message(FATAL_ERROR "ryo test failed: ${diagnostic}; output=${output}")
endif()

file(MAKE_DIRECTORY "${TEST_ROOT}/origins")
file(WRITE "${TEST_ROOT}/origins/main.ryo"
    "func main(){relay[256]();}\nfunc relay[N:u16](){first[N]();second[N]();}\nfunc byte[N:u8]()u8{return N;}\n")
file(WRITE "${TEST_ROOT}/origins/first.ryo" "func first[N:u16]()u8{return byte[N]();}\n")
file(WRITE "${TEST_ROOT}/origins/second.ryo" "func second[N:u16]()u8{return byte[N]();}\n")
execute_process(COMMAND "${RYO}" compile
    WORKING_DIRECTORY "${TEST_ROOT}/origins"
    RESULT_VARIABLE status ERROR_VARIABLE diagnostic)
if(status EQUAL 0 OR NOT diagnostic MATCHES "out of range"
    OR NOT diagnostic MATCHES "first.ryo:1:"
    OR NOT diagnostic MATCHES "second.ryo:1:"
    OR NOT diagnostic MATCHES "note: the same requirement also originates here")
    message(FATAL_ERROR "constant constraint origins were not preserved: ${diagnostic}")
endif()
