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
)
target_include_directories(aether_core PUBLIC include)
find_package(Threads REQUIRED)
target_link_libraries(aether_core PUBLIC Threads::Threads)
# The DSP core must stay free of framework dependencies.
target_compile_options(aether_core PRIVATE -fno-math-errno)
set_target_properties(aether_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
