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

include_directories(SYSTEM ${CMAKE_SOURCE_DIR}/vendor/include)
