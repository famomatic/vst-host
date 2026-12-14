set(SRC_DIR ${CMAKE_CURRENT_SOURCE_DIR})

set(SOURCES
    ${SRC_DIR}/AppMain.cpp
    ${SRC_DIR}/audio/DeviceEngine.cpp
    ${SRC_DIR}/audio/Resampler.cpp
    ${SRC_DIR}/audio/VoicemeeterBridge.cpp
    ${SRC_DIR}/host/PluginHost.cpp
    ${SRC_DIR}/host/PluginScanner.cpp
    ${SRC_DIR}/graph/GraphEngine.cpp
    ${SRC_DIR}/graph/NodeFactory.cpp
    ${SRC_DIR}/graph/Node.cpp
    ${SRC_DIR}/graph/Nodes/VstFx.cpp
    ${SRC_DIR}/graph/Nodes/GainNode.cpp
    ${SRC_DIR}/graph/Nodes/EqualizerNode.cpp
    ${SRC_DIR}/graph/Nodes/CompressorNode.cpp
    ${SRC_DIR}/graph/Nodes/ReverbNode.cpp
    ${SRC_DIR}/graph/Nodes/DelayNode.cpp
    ${SRC_DIR}/gui/ConsoleView.cpp
    ${SRC_DIR}/gui/ConsoleWindow.cpp
    ${SRC_DIR}/gui/MainWindow.cpp
    ${SRC_DIR}/gui/MainWindow.Project.cpp
    ${SRC_DIR}/gui/GraphView.cpp
    ${SRC_DIR}/gui/ListView.cpp
    ${SRC_DIR}/gui/LevelMeter.cpp
    ${SRC_DIR}/gui/Preferences.cpp
    ${SRC_DIR}/gui/PluginBrowser.cpp
    ${SRC_DIR}/gui/PluginSettingsComponent.cpp
    ${SRC_DIR}/gui/ChainPresetPanel.cpp
    ${SRC_DIR}/util/ConsoleLogger.cpp
    ${SRC_DIR}/util/Localization.cpp
    ${SRC_DIR}/persist/Config.cpp
    ${SRC_DIR}/persist/Project.cpp
    ${SRC_DIR}/persist/Preset.cpp
    ${SRC_DIR}/persist/ChainPreset.cpp
)

juce_add_gui_app(VSTHostApp
    COMPANY_NAME "Waktaverse"
    PRODUCT_NAME "VST Host"
    VERSION "0.1.0"
)

# 2) 소스 연결
target_sources(VSTHostApp PRIVATE ${SOURCES})

# 3) JUCE가 생성 헤더/빌드 아티팩트를 세팅하도록 호출
juce_generate_juce_header(VSTHostApp)

# 4) 인클루드 경로
target_include_directories(VSTHostApp
    PRIVATE
        ${SRC_DIR}
)

# 5) 필요한 JUCE 모듈 링크
target_link_libraries(VSTHostApp
    PRIVATE
        juce::juce_core
        juce::juce_gui_extra
        juce::juce_audio_basics
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_dsp

)

# 6) 빌드 옵션
target_compile_definitions(VSTHostApp PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_MODAL_LOOPS_PERMITTED=1
    JUCE_PLUGINHOST_VST3=1
    JUCE_PLUGINHOST_VST=1
)

if (MSVC)
    target_compile_options(VSTHostApp PRIVATE /permissive- /Zc:__cplusplus /EHsc /FS)
    target_compile_options(VSTHostApp PRIVATE $<$<CONFIG:Release>:/O2> $<$<CONFIG:Release>:/DNDEBUG>)
    # Keep debug symbols in Release so crash.log stack traces show function names.
    target_compile_options(VSTHostApp PRIVATE $<$<CONFIG:Release>:/Zi>)
    target_link_options(VSTHostApp PRIVATE $<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

# Offline diagnostic: runs a VST3 at several rate/block configs and compares outputs.
juce_add_console_app(ClearProbe PRODUCT_NAME "ClearProbe")
target_sources(ClearProbe PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/ClearProbe.cpp
    ${SRC_DIR}/host/PluginHost.cpp
    ${SRC_DIR}/audio/Resampler.cpp)
target_include_directories(ClearProbe PRIVATE ${SRC_DIR})
target_link_libraries(ClearProbe PRIVATE
    juce::juce_core juce::juce_gui_basics juce::juce_audio_basics juce::juce_audio_formats
    juce::juce_audio_processors juce::juce_events juce::juce_dsp)
target_compile_definitions(ClearProbe PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1
    JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_VST=1)

# Offline diagnostic: runs the real DeviceEngine + GraphEngine from a wav file.
juce_add_console_app(EngineProbe PRODUCT_NAME "EngineProbe")
target_sources(EngineProbe PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/EngineProbe.cpp
    ${SRC_DIR}/host/PluginHost.cpp
    ${SRC_DIR}/audio/Resampler.cpp
    ${SRC_DIR}/audio/DeviceEngine.cpp
    ${SRC_DIR}/graph/GraphEngine.cpp
    ${SRC_DIR}/graph/Node.cpp
    ${SRC_DIR}/graph/Nodes/VstFx.cpp)
target_include_directories(EngineProbe PRIVATE ${SRC_DIR})
target_link_libraries(EngineProbe PRIVATE
    juce::juce_core juce::juce_gui_basics juce::juce_audio_basics juce::juce_audio_devices
    juce::juce_audio_formats juce::juce_audio_processors juce::juce_events juce::juce_dsp)
target_compile_definitions(EngineProbe PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1
    JUCE_PLUGINHOST_VST3=1 JUCE_PLUGINHOST_VST=1)
if (MSVC)
    target_compile_options(EngineProbe PRIVATE $<$<CONFIG:Release>:/Zi>)
    target_link_options(EngineProbe PRIVATE $<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()

# Diagnostic: symbolised stacks of every thread of a running process (for hangs).
add_executable(StackDump ${CMAKE_SOURCE_DIR}/tools/StackDump.cpp)
target_link_libraries(StackDump PRIVATE dbghelp)

# Diagnostic: connects the Voicemeeter callback bridge to a running Voicemeeter.
juce_add_console_app(VmProbe PRODUCT_NAME "VmProbe")
target_sources(VmProbe PRIVATE
    ${CMAKE_SOURCE_DIR}/tools/VmProbe.cpp
    ${SRC_DIR}/audio/VoicemeeterBridge.cpp
    ${SRC_DIR}/audio/DeviceEngine.cpp
    ${SRC_DIR}/audio/Resampler.cpp
    ${SRC_DIR}/graph/GraphEngine.cpp
    ${SRC_DIR}/graph/Node.cpp
    ${SRC_DIR}/graph/Nodes/GainNode.cpp)
target_include_directories(VmProbe PRIVATE ${SRC_DIR})
target_link_libraries(VmProbe PRIVATE
    juce::juce_core juce::juce_gui_basics juce::juce_audio_basics juce::juce_audio_devices
    juce::juce_audio_formats juce::juce_events juce::juce_dsp)
target_compile_definitions(VmProbe PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1)
