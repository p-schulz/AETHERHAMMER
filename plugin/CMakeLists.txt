# DPF wrapper: VST3, LV2, CLAP and a JACK standalone from one source.
set(DPF_DIR "${PROJECT_SOURCE_DIR}/external/DPF")
if(NOT EXISTS "${DPF_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "DPF not found. Run: git submodule update --init --recursive")
endif()
add_subdirectory("${DPF_DIR}" "${CMAKE_BINARY_DIR}/dpf" EXCLUDE_FROM_ALL)

set(AETHER_PLUGIN_TARGETS vst3 lv2 clap jack CACHE STRING "DPF plugin formats to build")

dpf_add_plugin(aetherhammer
  TARGETS ${AETHER_PLUGIN_TARGETS}
  FILES_DSP AetherPlugin.cpp)

target_include_directories(aetherhammer PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(aetherhammer PUBLIC aether_core)
find_package(Threads REQUIRED)
target_link_libraries(aetherhammer PUBLIC Threads::Threads)

# Host-free smoke test for the CLAP build (loads the bundle with dlopen).
if("clap" IN_LIST AETHER_PLUGIN_TARGETS)
  add_executable(aether-clap-smoke "${PROJECT_SOURCE_DIR}/tools/plugin-smoke/main.cpp")
  target_include_directories(aether-clap-smoke PRIVATE "${DPF_DIR}/distrho/src")
  target_link_libraries(aether-clap-smoke PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  add_dependencies(aether-clap-smoke aetherhammer-clap)
  if(AETHER_BUILD_TESTS)
    add_test(NAME clap_smoke COMMAND aether-clap-smoke "${CMAKE_BINARY_DIR}/bin/aetherhammer.clap")
    if(CMAKE_CROSSCOMPILING)
      set_tests_properties(clap_smoke PROPERTIES ENVIRONMENT "AETHER_SMOKE_TIMEOUT=900" TIMEOUT 1800)
    endif()
  endif()
endif()
