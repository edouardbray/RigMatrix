cmake_minimum_required(VERSION 3.22)

# macOS deployment target must be set before project().
if(APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment version")
endif()

project(RigMatrix VERSION 2.4.2 LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

# Use static CRT (/MT in Release, /MTd in Debug) on Windows to match RigMatrix.jucer.
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# -----------------------------------------------------------------------------
# JUCE dependency (pinned to 9.0.4 — matches RigMatrix.jucer & JuceLibraryCode)
# Pass -DJUCE_DIR=/path/to/JUCE to use an existing local checkout.
# -----------------------------------------------------------------------------
set(JUCE_DIR "" CACHE PATH "Path to an existing JUCE 9.0.4 source directory")

if(JUCE_DIR AND EXISTS "${JUCE_DIR}/CMakeLists.txt")
    message(STATUS "Using local JUCE from: ${JUCE_DIR}")
    add_subdirectory("${JUCE_DIR}" "${CMAKE_BINARY_DIR}/JUCE" EXCLUDE_FROM_ALL)
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../Downloads/JUCE/CMakeLists.txt")
    get_filename_component(_default_juce_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../Downloads/JUCE" ABSOLUTE)
    message(STATUS "Using detected local JUCE from: ${_default_juce_dir}")
    add_subdirectory("${_default_juce_dir}" "${CMAKE_BINARY_DIR}/JUCE" EXCLUDE_FROM_ALL)
else()
    include(FetchContent)
    message(STATUS "Fetching JUCE 9.0.4 via FetchContent...")
    FetchContent_Declare(
        JUCE
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG        9.0.4
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(JUCE)
endif()

# -----------------------------------------------------------------------------
# Windows ASIO option (GPLv3)
# JUCE 9.0.4 bundles Steinberg's GPLv3-licensed ASIO headers directly in
# modules/juce_audio_devices/native/asio/. Optionally pass -DASIO_SDK_DIR=...
# to override with an external SDK checkout (https://github.com/audiosdk/asio).
# -----------------------------------------------------------------------------
option(RIGMATRIX_ENABLE_ASIO "Enable Steinberg ASIO driver support on Windows (GPLv3)" ON)
set(ASIO_SDK_DIR "" CACHE PATH "Optional path to external ASIO SDK root containing common/iasiodrv.h")

# -----------------------------------------------------------------------------
# Embedded BinaryData (matches Projucer resources and BinaryData::* symbols)
# -----------------------------------------------------------------------------
juce_add_binary_data(RigMatrixData
    NAMESPACE BinaryData
    SOURCES
        Source/RigMatrixIcon.svg
        docs/MANUAL_FR.html
        docs/MANUAL_EN.html
        docs/assets/quickstart_first_rig.svg
        docs/assets/arch_hierarchy.svg
        docs/assets/bpm_hierarchy.svg
        docs/assets/looper6_studio.svg
        docs/assets/network_audio_routing.svg
        docs/assets/fractal_famc_wiring.svg
)

# -----------------------------------------------------------------------------
# Application target
# -----------------------------------------------------------------------------
set(RIGMATRIX_EXTRA_PLIST [[
<plist version="1.0">
<dict>
    <key>NSBluetoothAlwaysUsageDescription</key>
    <string>RigMatrix uses Bluetooth to connect wireless MIDI controllers.</string>
</dict>
</plist>
]])

juce_add_gui_app(RigMatrix
    PRODUCT_NAME                  "RigMatrix"
    COMPANY_NAME                  "Doud"
    BUNDLE_ID                     "com.Doud.RigMatrix"
    VERSION                       "${PROJECT_VERSION}"
    ICON_BIG                      "${CMAKE_CURRENT_SOURCE_DIR}/Source/RigMatrixIcon.svg"
    ICON_SMALL                    "${CMAKE_CURRENT_SOURCE_DIR}/Source/RigMatrixIcon.svg"
    DOCUMENT_EXTENSIONS           "rigmatrix"
    MICROPHONE_PERMISSION_ENABLED TRUE
    MICROPHONE_PERMISSION_TEXT    "This app requires audio input. If you do not have an audio interface connected it will use the built-in microphone."
    NEEDS_WEB_BROWSER             TRUE
    PLIST_TO_MERGE                "${RIGMATRIX_EXTRA_PLIST}"
)

juce_generate_juce_header(RigMatrix)

# -----------------------------------------------------------------------------
# Source files (mirrors RigMatrix.jucer)
# -----------------------------------------------------------------------------
set(RIGMATRIX_SOURCES
    Source/BackingTrackModule.h
    Source/ClickModule.h
    Source/FeedbackModules.h
    Source/GraphCanvas.h
    Source/LooperModule.h
    Source/Main.cpp
    Source/MainComponent.cpp
    Source/MainComponent.h
    Source/MatrixMixerModule.h
    Source/MidiBridgeAndMerger.h
    Source/NoiseGateModule.h
    Source/PanBoxModule.h
    Source/ParametricEq9.h
    Source/ParametricEq9Editor.h
    Source/PedalboardView.h
    Source/PresetSceneTreePanel.h
    Source/RigMatrixEngine.h
    Source/RoutingModules.h
    Source/StageNetworkSync.h
    Source/TunerAndTempo.h
)

if(APPLE)
    list(APPEND RIGMATRIX_SOURCES Source/PedalboardCaptureMac.mm)
endif()

target_sources(RigMatrix PRIVATE ${RIGMATRIX_SOURCES})

# -----------------------------------------------------------------------------
# Compile definitions & platform flags
# -----------------------------------------------------------------------------
target_compile_definitions(RigMatrix PRIVATE
    DONT_SET_USING_JUCE_NAMESPACE=1
    JUCE_STRICT_REFCOUNTEDPOINTER=1
    JUCE_PLUGINHOST_VST3=1
    JUCE_PLUGINHOST_LV2=1
    JUCE_USE_COREAUDIO_BLUETOOTH_MIDI=0
    JUCE_WEB_BROWSER=1
    JUCE_USE_CURL=0
    JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:RigMatrix,JUCE_PRODUCT_NAME>"
    JUCE_APPLICATION_VERSION_STRING="$<TARGET_PROPERTY:RigMatrix,JUCE_VERSION>"
)

if(APPLE)
    target_compile_definitions(RigMatrix PRIVATE JUCE_PLUGINHOST_AU=1)
    target_compile_options(RigMatrix PRIVATE -finput-charset=UTF-8 -fexec-charset=UTF-8)
    # CGWindowListCreateImage is deprecated in macOS 15 SDK but still required for macOS 12+ compatibility.
    set_source_files_properties(Source/PedalboardCaptureMac.mm PROPERTIES
        COMPILE_OPTIONS "-Wno-deprecated-declarations"
    )
elseif(WIN32)
    target_compile_definitions(RigMatrix PRIVATE
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
        _WINSOCK_DEPRECATED_NO_WARNINGS
    )
    if(RIGMATRIX_ENABLE_ASIO)
        target_compile_definitions(RigMatrix PRIVATE JUCE_ASIO=1)
        if(ASIO_SDK_DIR AND EXISTS "${ASIO_SDK_DIR}/common/iasiodrv.h")
            message(STATUS "Using external ASIO SDK headers from: ${ASIO_SDK_DIR}/common")
            target_compile_definitions(RigMatrix PRIVATE JUCE_ASIO_USE_EXTERNAL_SDK=1)
            target_include_directories(RigMatrix PRIVATE "${ASIO_SDK_DIR}/common")
        elseif(ASIO_SDK_DIR AND EXISTS "${ASIO_SDK_DIR}/iasiodrv.h")
            message(STATUS "Using external ASIO SDK headers from: ${ASIO_SDK_DIR}")
            target_compile_definitions(RigMatrix PRIVATE JUCE_ASIO_USE_EXTERNAL_SDK=1)
            target_include_directories(RigMatrix PRIVATE "${ASIO_SDK_DIR}")
        else()
            message(STATUS "ASIO enabled using JUCE 9.0.4 bundled GPLv3 ASIO headers.")
        endif()
    endif()
endif()

if(MSVC)
    target_compile_options(RigMatrix PRIVATE /utf-8 /bigobj)
endif()

# -----------------------------------------------------------------------------
# Link JUCE modules (matches RigMatrix.jucer)
# -----------------------------------------------------------------------------
target_link_libraries(RigMatrix
    PRIVATE
        RigMatrixData
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_audio_formats
        juce::juce_audio_processors
        juce::juce_audio_processors_headless
        juce::juce_audio_utils
        juce::juce_core
        juce::juce_data_structures
        juce::juce_dsp
        juce::juce_events
        juce::juce_graphics
        juce::juce_gui_basics
        juce::juce_gui_extra
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
)
