add_executable(Test
    main.cpp
    driver_test.cpp
)
target_link_libraries(Test
    PRIVATE
        project_options
        compiler::compiler
)
add_test(NAME Test COMMAND Test)

add_executable(RyoLexerParserTest
    main.cpp
    lexer_parser_test.cpp
)
target_link_libraries(RyoLexerParserTest
    PRIVATE
        project_options
        compiler::compiler
)
add_test(NAME RyoLexerParserTest COMMAND RyoLexerParserTest)

add_executable(RyoSemanticTest
    main.cpp
    semantic_test.cpp
)
target_link_libraries(RyoSemanticTest
    PRIVATE
        project_options
        compiler::compiler
)
add_test(NAME RyoSemanticTest COMMAND RyoSemanticTest)

add_test(NAME RyoCliTest COMMAND ${CMAKE_COMMAND}
    "-DRYO=$<TARGET_FILE:ryo>"
    "-DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/cli-test"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_test.cmake")

add_test(NAME RyoLanguageTest COMMAND $<TARGET_FILE:ryo> test Tests/ryo)
set_tests_properties(RyoLanguageTest PROPERTIES
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

include_directories(SYSTEM ${CMAKE_SOURCE_DIR}/vendor/include)
