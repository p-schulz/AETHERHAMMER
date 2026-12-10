# instruments/calibrated_grand.json, compiled in (calibratedGrandJson()): the
# plugin's default instrument. Editing the file re-runs CMake.
set(AETHER_CALIBRATED_FILE "${PROJECT_SOURCE_DIR}/instruments/calibrated_grand.json")
file(READ "${AETHER_CALIBRATED_FILE}" AETHER_CALIBRATED_JSON)
configure_file(src/CalibratedGrand.cpp.in "${CMAKE_CURRENT_BINARY_DIR}/CalibratedGrand.cpp" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${AETHER_CALIBRATED_FILE}")

add_library(aether_core STATIC
  src/Params.cpp
  src/Instrument.cpp
  src/Design.cpp
  src/Engine.cpp
  src/State.cpp
  src/Output.cpp
  src/OutputDesign.cpp
  src/Noise.cpp
  src/InstrumentFile.cpp
  src/Workers.cpp
  ${CMAKE_CURRENT_BINARY_DIR}/CalibratedGrand.cpp
)
target_include_directories(aether_core PUBLIC include)
find_package(Threads REQUIRED)
target_link_libraries(aether_core PUBLIC Threads::Threads)
# The DSP core must stay free of framework dependencies.
target_compile_options(aether_core PRIVATE -fno-math-errno)
set_target_properties(aether_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
