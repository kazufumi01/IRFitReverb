cmake_minimum_required(VERSION 3.22)
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "")
if(APPLE AND NOT CMAKE_OSX_ARCHITECTURES)
  set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64" CACHE STRING "")
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(IRFitReverb VERSION 1.0.6)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# local JUCE: -DJUCE_PATH=/path/to/JUCE (default: ~/Documents/jpkplugins/JUCE if present); otherwise fetched from GitHub
if(NOT JUCE_PATH AND EXISTS "$ENV{HOME}/Documents/jpkplugins/JUCE")
  set(JUCE_PATH "$ENV{HOME}/Documents/jpkplugins/JUCE")
endif()
if(JUCE_PATH)
  add_subdirectory(${JUCE_PATH} ${CMAKE_BINARY_DIR}/JUCE)
else()
  include(FetchContent)
  FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 9.0.4 GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(JUCE)
endif()

if(APPLE)
  set(ER_FORMATS AU VST3 Standalone)
  if(NOT DEFINED ER_COPY)
    set(ER_COPY TRUE)
  endif()
else()
  set(ER_FORMATS VST3 Standalone)
  if(NOT DEFINED ER_COPY)
    set(ER_COPY FALSE)
  endif()
endif()

# IR Fit Reverb: the Reverb Anatomy Lab engine (Source/ headers + ERProcessor, hidden) with its own processor / screen / embedded library
juce_add_plugin(IRFitReverb
  COMPANY_NAME "JPK"
  PLUGIN_MANUFACTURER_CODE Jpkl
  PLUGIN_CODE IrFt
  FORMATS ${ER_FORMATS}
  PRODUCT_NAME "IR Fit Reverb"
  VERSION 1.0.6
  BUNDLE_ID com.jpk.irfitreverb
  IS_SYNTH FALSE
  NEEDS_MIDI_INPUT FALSE
  NEEDS_MIDI_OUTPUT FALSE
  AU_MAIN_TYPE kAudioUnitType_Effect
  VST3_CATEGORIES Fx Reverb
  COPY_PLUGIN_AFTER_BUILD ${ER_COPY})

target_sources(IRFitReverb PRIVATE Source/IRFitProcessor.cpp Source/IRFitEditor.cpp Source/IRFitConvert.cpp Source/PluginProcessor.cpp Source/PluginEditor.cpp)
# jpk-reverb-core (shared DSP, synced by jpk-reverb-core/tools/vendor.sh; do not edit the copy)
target_include_directories(IRFitReverb PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ThirdParty/jpk-reverb-core/src)
if(MSVC)
  target_compile_options(IRFitReverb PRIVATE /utf-8 /bigobj)
endif()
target_compile_definitions(IRFitReverb PUBLIC
  IRFIT_PRODUCT=1 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0 JUCE_DISPLAY_SPLASH_SCREEN=0)
target_link_libraries(IRFitReverb PRIVATE juce::juce_audio_utils juce::juce_dsp
  PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_lto_flags juce::juce_recommended_warning_flags)
