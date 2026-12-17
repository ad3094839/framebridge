cmake_minimum_required(VERSION 3.24)
project(framebridge LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(
        /W4
        /EHsc
        /arch:AVX2
        /utf-8
        $<$<CONFIG:Release>:/O2>
    )
    add_compile_definitions(
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _UNICODE
        UNICODE
    )
endif()

include(FetchContent)

# Dear ImGui (docking-capable release tag)
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.8
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(imgui)

add_library(imgui_dx12 STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx12.cpp
)
target_include_directories(imgui_dx12 PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_link_libraries(imgui_dx12 PUBLIC d3d12 dxgi d3dcompiler)

# Core library: AVX2 Luma MAD, Cadence Engine, Media Foundation Capture, WASAPI Audio, Config, CustomFX, SVG Icons
add_library(framebridge_core STATIC
    src/audio/audio_delay_ring.cpp
    src/audio/wasapi_passthrough.cpp
    src/cadence/luma_mad_avx2.cpp
    src/cadence/cadence_engine.cpp
    src/cadence/frame_gen_pacer.cpp
    src/capture/mf_capture.cpp
    src/config/app_config.cpp
    src/config/profile_manager.cpp
    src/postfx/custom_fx.cpp
    src/ui/icon_atlas.cpp
)
target_include_directories(framebridge_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(framebridge_core PUBLIC
    mf
    mfplat
    mfreadwrite
    mfuuid
    avrt
    winmm
    ole32
    propsys
    shlwapi
    d3dcompiler
    d2d1
    windowscodecs
)

# Phase 1 Research & Benchmark Probe
add_executable(framebridge_probe
    src/probe/main_probe.cpp
)
target_link_libraries(framebridge_probe PRIVATE framebridge_core)

# Main Application
add_executable(framebridge WIN32
    src/main.cpp
    src/render/d3d12_context.cpp
    src/render/motion_engine.cpp
    src/render/dml_neural_fg.cpp
    src/render/fg_benchmark.cpp
    src/ui/ui_overlay.cpp
    assets/framebridge.rc
)
target_include_directories(framebridge PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/ort/include/onnxruntime_c_api.h")
    target_include_directories(framebridge PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/external/ort/include")
    target_compile_definitions(framebridge PRIVATE FB_HAS_ORT_HEADERS=1)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/ort/lib/onnxruntime.lib")
        target_link_libraries(framebridge PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/external/ort/lib/onnxruntime.lib")
    endif()
endif()
target_link_libraries(framebridge PRIVATE
    framebridge_core
    imgui_dx12
    d3d12
    dxgi
    dxguid
    directml
    d3dcompiler
    dwmapi
    winmm
    avrt
)

# Shader compilation (DXC SM 6.0 DXIL -> .cso)
find_program(DXC_EXECUTABLE
    NAMES dxc dxc.exe
    HINTS
        "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}/x64"
        "$ENV{WindowsSdkVerBinPath}/x64"
)
if(NOT DXC_EXECUTABLE)
    file(GLOB WIN_KIT_DXC "C:/Program Files (x86)/Windows Kits/10/bin/*/x64/dxc.exe")
    if(WIN_KIT_DXC)
        list(SORT WIN_KIT_DXC ORDER DESCENDING)
        list(GET WIN_KIT_DXC 0 DXC_EXECUTABLE)
    endif()
endif()

set(SHADER_SOURCES
    shaders/yuy2_to_rgba.hlsl
    shaders/nv12_to_rgba.hlsl
    shaders/postfx_grade.hlsl
    shaders/cas_upscale.hlsl
    shaders/acrylic_blur.hlsl
    shaders/of_pyramid.hlsl
    shaders/of_estimate.hlsl
    shaders/of_filter.hlsl
    shaders/of_masks.hlsl
    shaders/tsr_resolve.hlsl
    shaders/fg_synthesize.hlsl
    shaders/dml_tensor_io.hlsl
)
set(SHADER_OUTPUTS "")

if(DXC_EXECUTABLE)
    message(STATUS "Found DXC: ${DXC_EXECUTABLE}")
    foreach(SHADER_SRC ${SHADER_SOURCES})
        get_filename_component(SHADER_NAME ${SHADER_SRC} NAME_WE)
        set(SHADER_CSO "${CMAKE_BINARY_DIR}/shaders/${SHADER_NAME}.cso")
        add_custom_command(
            OUTPUT ${SHADER_CSO}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/shaders"
            COMMAND ${DXC_EXECUTABLE} -T cs_6_0 -E CSMain -O3 -Fo ${SHADER_CSO} "${CMAKE_CURRENT_SOURCE_DIR}/${SHADER_SRC}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${SHADER_SRC}"
            COMMENT "Compiling HLSL shader ${SHADER_SRC} -> ${SHADER_NAME}.cso"
        )
        list(APPEND SHADER_OUTPUTS ${SHADER_CSO})
    endforeach()

    set(PRESENT_VS_CSO "${CMAKE_BINARY_DIR}/shaders/present_vs.cso")
    set(PRESENT_PS_CSO "${CMAKE_BINARY_DIR}/shaders/present_ps.cso")
    add_custom_command(
        OUTPUT ${PRESENT_VS_CSO} ${PRESENT_PS_CSO}
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/shaders"
        COMMAND ${DXC_EXECUTABLE} -T vs_6_0 -E VSMain -O3 -Fo ${PRESENT_VS_CSO} "${CMAKE_CURRENT_SOURCE_DIR}/shaders/present_quad.hlsl"
        COMMAND ${DXC_EXECUTABLE} -T ps_6_0 -E PSMain -O3 -Fo ${PRESENT_PS_CSO} "${CMAKE_CURRENT_SOURCE_DIR}/shaders/present_quad.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/present_quad.hlsl"
        COMMENT "Compiling HLSL graphics shaders present_quad.hlsl -> present_vs.cso / present_ps.cso"
    )
    list(APPEND SHADER_OUTPUTS ${PRESENT_VS_CSO} ${PRESENT_PS_CSO})

    add_custom_target(compile_shaders ALL DEPENDS ${SHADER_OUTPUTS})
    add_dependencies(framebridge compile_shaders)

    add_custom_command(TARGET framebridge POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:framebridge>/shaders/fx"
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:framebridge>/assets/icons"
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:framebridge>/profiles"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_BINARY_DIR}/shaders" "$<TARGET_FILE_DIR:framebridge>/shaders"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/shaders/fx" "$<TARGET_FILE_DIR:framebridge>/shaders/fx"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons" "$<TARGET_FILE_DIR:framebridge>/assets/icons"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/profiles/Default.ini" "$<TARGET_FILE_DIR:framebridge>/profiles/Default.ini"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "$<TARGET_FILE_DIR:framebridge>/LICENSE"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_LICENSES.txt" "$<TARGET_FILE_DIR:framebridge>/THIRD_PARTY_LICENSES.txt"
    )
else()
    message(WARNING "dxc.exe not found; copying raw HLSL shaders for runtime compilation")
    add_custom_command(TARGET framebridge POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:framebridge>/shaders/fx"
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:framebridge>/assets/icons"
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:framebridge>/profiles"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/shaders" "$<TARGET_FILE_DIR:framebridge>/shaders"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/shaders/fx" "$<TARGET_FILE_DIR:framebridge>/shaders/fx"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons" "$<TARGET_FILE_DIR:framebridge>/assets/icons"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/profiles/Default.ini" "$<TARGET_FILE_DIR:framebridge>/profiles/Default.ini"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "$<TARGET_FILE_DIR:framebridge>/LICENSE"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_LICENSES.txt" "$<TARGET_FILE_DIR:framebridge>/THIRD_PARTY_LICENSES.txt"
    )
endif()

# Automated Tests
enable_testing()
add_executable(framebridge_tests
    tests/test_main.cpp
)
target_link_libraries(framebridge_tests PRIVATE framebridge_core)
add_test(NAME framebridge_tests COMMAND framebridge_tests)
