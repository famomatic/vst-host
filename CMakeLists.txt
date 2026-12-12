cmake_minimum_required(VERSION 3.22)

project(VSTHostScaffold VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/permissive- /Zc:__cplusplus /EHsc /utf-8 /FS)
    add_compile_options($<$<CONFIG:Release>:/O2> $<$<CONFIG:Release>:/DNDEBUG>)
endif()

set(JUCE_SUBMODULE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/externals/JUCE)

include_directories(
    ${CMAKE_SOURCE_DIR}/externals/JUCE/modules
    ${CMAKE_SOURCE_DIR}/externals/vst2headers
)

if(NOT EXISTS ${JUCE_SUBMODULE_DIR}/CMakeLists.txt)
    message(FATAL_ERROR "JUCE submodule not found. Please initialise submodules under externals/JUCE.")
endif()

# Local fix for JUCE's VST2 host: some plug-ins (e.g. Clear) pass an unwritable
# buffer when asking for the host/product string, which crashed the host when
# their editor opened. The patch is applied once to the submodule checkout.
find_package(Git QUIET)
set(JUCE_VST2_PATCH ${CMAKE_SOURCE_DIR}/patches/juce-vst2-unwritable-host-string.patch)
if(GIT_FOUND AND EXISTS ${JUCE_VST2_PATCH})
    execute_process(COMMAND ${GIT_EXECUTABLE} apply --check --reverse ${JUCE_VST2_PATCH}
                    WORKING_DIRECTORY ${JUCE_SUBMODULE_DIR}
                    RESULT_VARIABLE JUCE_VST2_PATCH_APPLIED OUTPUT_QUIET ERROR_QUIET)
    if(NOT JUCE_VST2_PATCH_APPLIED EQUAL 0)
        execute_process(COMMAND ${GIT_EXECUTABLE} apply ${JUCE_VST2_PATCH}
                        WORKING_DIRECTORY ${JUCE_SUBMODULE_DIR}
                        RESULT_VARIABLE JUCE_VST2_PATCH_RESULT OUTPUT_QUIET ERROR_QUIET)
        if(NOT JUCE_VST2_PATCH_RESULT EQUAL 0)
            message(WARNING "Could not apply ${JUCE_VST2_PATCH}; opening some VST2 editors may crash.")
        endif()
    endif()
endif()

add_subdirectory(externals/JUCE)
add_subdirectory(src)
