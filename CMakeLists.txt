cmake_minimum_required(VERSION 3.22)
set(CMAKE_OSX_DEPLOYMENT_TARGET 11.0 CACHE STRING "")
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(Alligator VERSION 1.0.0)
set(CMAKE_CXX_STANDARD 17)
include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.18-security GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)
juce_add_plugin(Alligator PRODUCT_NAME "Alligator" COMPANY_NAME "Homebrew"
  PLUGIN_MANUFACTURER_CODE Hbrw PLUGIN_CODE Algt FORMATS VST3 AU
  NEEDS_MIDI_INPUT TRUE VST3_CATEGORIES Fx Filter)
target_sources(Alligator PRIVATE Source/Plugin.cpp)
target_compile_definitions(Alligator PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(Alligator PRIVATE juce::juce_audio_utils juce::juce_dsp PUBLIC juce::juce_recommended_config_flags)
