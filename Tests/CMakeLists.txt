find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
add_test(NAME RyoTestRunner COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/test_runner.py")
add_test(NAME RyoConditionalTarget COMMAND Python3::Interpreter
    "${CMAKE_CURRENT_SOURCE_DIR}/test_conditional_target.py" "$<TARGET_FILE:ryo>")
if(UNIX)
    add_test(NAME RyoDriverTarget COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_driver_target.py" "$<TARGET_FILE:ryo>")
    add_test(NAME RyoPanicTrace COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_panic_trace.py" "$<TARGET_FILE:ryo>")
    add_test(NAME RyoErrorTraceStorage COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_error_trace_storage.py" "$<TARGET_FILE:ryo>")
    add_test(NAME RyoBuildProfiles COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_build_profiles.py" "$<TARGET_FILE:ryo>")
endif()

add_executable(RyoInternalTest main.cpp internal_test.cpp runtime_test.cpp
    ../Runtime/ryo_runtime.cpp)
target_link_libraries(RyoInternalTest PRIVATE project_options compiler::compiler ${CMAKE_DL_LIBS})
target_compile_definitions(RyoInternalTest PRIVATE
    RYO_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
    $<$<BOOL:${ENABLE_NO_EXCEPTIONS}>:DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS>)
add_test(NAME RyoInternalTest COMMAND RyoInternalTest)

# Python owns Ryo test discovery and execution. Source changes can add or remove
# comment directives, so refresh registration when the sources change.
file(GLOB_RECURSE RYO_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/cases/*.ryo")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${RYO_TEST_SOURCES} "${CMAKE_CURRENT_SOURCE_DIR}/run_case.py")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/run_case.py"
    --list "${CMAKE_CURRENT_SOURCE_DIR}/cases"
    OUTPUT_VARIABLE RYO_TESTS OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY)
string(REPLACE "\n" ";" RYO_TESTS "${RYO_TESTS}")
foreach(test IN LISTS RYO_TESTS)
    string(REPLACE "|" ";" fields "${test}")
    list(GET fields 0 name)
    list(GET fields 1 source)
    add_test(NAME "Ryo/${name}" COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/run_case.py"
        --ryo "$<TARGET_FILE:ryo>" "${source}")
    set_tests_properties("Ryo/${name}" PROPERTIES TIMEOUT 180 LABELS "ryo")
endforeach()

include_directories(SYSTEM ${CMAKE_SOURCE_DIR}/vendor/include)
