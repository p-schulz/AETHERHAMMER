add_executable(aether-bench main.cpp)
target_link_libraries(aether-bench PRIVATE aether_core)
target_include_directories(aether-bench PRIVATE ${PROJECT_SOURCE_DIR}/tools/common)
