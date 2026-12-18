add_executable(ryo
    main.cpp
)
target_link_libraries(ryo
    PRIVATE
        project_options
        compiler::compiler
)
install(TARGETS ryo RUNTIME DESTINATION bin)
if(TARGET ryo_runtime)
    add_dependencies(ryo ryo_runtime)
endif()
