add_library(ryo_runtime STATIC
    ryo_runtime.cpp
)

target_link_libraries(ryo_runtime PRIVATE project_options)
set_target_properties(ryo_runtime PROPERTIES OUTPUT_NAME ryo_runtime)
