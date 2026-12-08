add_executable(aether-render main.cpp)
target_link_libraries(aether-render PRIVATE aether_core)
target_include_directories(aether-render PRIVATE ${PROJECT_SOURCE_DIR}/tools/common)
