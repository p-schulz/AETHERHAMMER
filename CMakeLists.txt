cmake_minimum_required(VERSION 3.22)
project(AETHERHAMMER VERSION 0.1.3 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(AETHER_BUILD_TESTS  "Build unit tests"                 ON)
option(AETHER_BUILD_TOOLS  "Build render and bench tools"     ON)
option(AETHER_BUILD_PLUGIN "Build DPF plugin (needs external/DPF)" OFF)
option(AETHER_NATIVE       "Tune for the build machine (-march=native)" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
  set(AETHER_CPU "cortex-a72" CACHE STRING "Target CPU for aarch64 (cortex-a72 = CM4, cortex-a76 = CM5)")
  add_compile_options(-mcpu=${AETHER_CPU})
elseif(AETHER_NATIVE)
  add_compile_options(-march=native)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

add_subdirectory(core)

if(AETHER_BUILD_TOOLS)
  add_subdirectory(tools/render)
  add_subdirectory(tools/bench)
endif()

if(AETHER_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(AETHER_BUILD_PLUGIN)
  add_subdirectory(plugin)
endif()
