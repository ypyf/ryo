set(RYO_RUNTIME_SOURCE_DIR "${CMAKE_BINARY_DIR}/share/ryo/runtime")
file(MAKE_DIRECTORY "${RYO_RUNTIME_SOURCE_DIR}")
configure_file(ryo_runtime.cpp "${RYO_RUNTIME_SOURCE_DIR}/ryo_runtime.cpp" COPYONLY)

install(FILES ryo_runtime.cpp DESTINATION share/ryo/runtime)
