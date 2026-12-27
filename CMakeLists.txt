cmake_minimum_required(VERSION 3.22)
project(MS2000R VERSION 0.9.8 LANGUAGES C CXX OBJC OBJCXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3 -march=native -isystem ${CMAKE_CURRENT_SOURCE_DIR}/src/compat")
set(CMAKE_OSX_ARCHITECTURES "x86_64" CACHE STRING "" FORCE)
set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "" FORCE)

set(EMU ${CMAKE_CURRENT_SOURCE_DIR}/src/ms2000r-emu)
add_subdirectory(${EMU} ${CMAKE_BINARY_DIR}/emu EXCLUDE_FROM_ALL)

include(FetchContent)

if(EXISTS "/Users/admin/Downloads/OpenSynth1-main/JUCE/CMakeLists.txt")
    add_subdirectory(/Users/admin/Downloads/OpenSynth1-main/JUCE ${CMAKE_BINARY_DIR}/juce)
else()
    FetchContent_Declare(
        JUCE
        GIT_REPOSITORY https://github.com
        GIT_TAG 8.0.6
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(JUCE)
endif()

if(EXISTS "/Users/admin/Downloads/OpenSynth1-main/clap-juce-extensions/CMakeLists.txt")
    add_subdirectory(/Users/admin/Downloads/OpenSynth1-main/clap-juce-extensions ${CMAKE_BINARY_DIR}/clap)
else()
    FetchContent_Declare(
        clap-juce-extensions
        GIT_REPOSITORY https://github.com
        GIT_TAG main
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(clap-juce-extensions)
endif()

juce_add_plugin(MS2000R
    COMPANY_NAME "MS2000R"
    BUNDLE_ID "org.ms2000r.emulator"
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT FALSE
    IS_MIDI_EFFECT FALSE
    PLUGIN_MANUFACTURER_CODE Ms2k
    PLUGIN_CODE Ms2r
    FORMATS VST3
    PRODUCT_NAME "MS2000R"
)

clap_juce_extensions_plugin(TARGET MS2000R
    CLAP_ID "org.ms2000r.emulator"
    CLAP_FEATURES instrument synthesizer
)

target_sources(MS2000R PRIVATE plugin_mac/Plugin.cpp)

target_include_directories(MS2000R PRIVATE
    ${EMU}/source
    ${EMU}/source/core
    ${EMU}/external/dsp56300/source
    ${CMAKE_CURRENT_SOURCE_DIR}/src/compat
)

target_compile_options(MS2000R PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-include ${EMU}/source/core/platform_compat.h>)

target_compile_definitions(MS2000R PUBLIC
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    JUCE_STRICT_REFCOUNTEDPOINTER=1
)

target_link_libraries(MS2000R PRIVATE
    ms2000
    juce::juce_audio_utils
    juce::juce_dsp
    juce::juce_audio_processors
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_lto_flags
)
