cmake_minimum_required(VERSION 3.24)
project(Persona3ReloadDLSS VERSION 0.1.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_compile_definitions(UNICODE _UNICODE PROJECT_VERSION_STRING="${PROJECT_VERSION}")
add_compile_options(/W4 /permissive- /utf-8)

# NVIDIA's DLSS SDK is downloaded by tools/fetch_dlss_sdk.ps1 and stays under NVIDIA's license.
set(DLSS_SDK_DIR ${CMAKE_SOURCE_DIR}/third_party/dlss CACHE PATH "NVIDIA DLSS SDK directory")
if(NOT EXISTS ${DLSS_SDK_DIR}/lib/nvsdk_ngx_s.lib)
  message(FATAL_ERROR "DLSS SDK not found in ${DLSS_SDK_DIR}. Run tools/fetch_dlss_sdk.ps1 first.")
endif()

# NVIDIA's NVAPI (MIT, Reflex low-latency sleep), downloaded by tools/fetch_nvapi.ps1.
set(NVAPI_DIR ${CMAKE_SOURCE_DIR}/third_party/nvapi)
if(NOT EXISTS ${NVAPI_DIR}/amd64/nvapi64.lib)
  message(FATAL_ERROR "NVAPI not found in ${NVAPI_DIR}. Run tools/fetch_nvapi.ps1 first.")
endif()

# ReShade's state tracking helper (BSD-3-Clause OR MIT).
add_library(reshade_utils STATIC third_party/reshade/state_tracking.cpp)
target_include_directories(reshade_utils PUBLIC third_party/reshade)
target_compile_options(reshade_utils PRIVATE /W0)

# Shaders are compiled to DXBC headers with the Windows SDK's fxc: shader(<symbol> <file> <profile> <entry> [defines])
# writes ${SHADER_DIR}/<symbol>.h with the bytecode array <symbol>.
find_program(FXC fxc REQUIRED)
set(SHADER_DIR ${CMAKE_BINARY_DIR}/shaders)
set(SHADER_HEADERS)
function(shader symbol file profile entry)
  set(defines)
  foreach(define ${ARGN})
    list(APPEND defines /D ${define})
  endforeach()
  set(header ${SHADER_DIR}/${symbol}.h)
  add_custom_command(
    OUTPUT ${header}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
    COMMAND ${FXC} /nologo /T ${profile} /E ${entry} /O3 ${defines} /Vn ${symbol} /Fh ${header}
            ${CMAKE_SOURCE_DIR}/src/${file}
    DEPENDS src/${file}
    VERBATIM)
  set(SHADER_HEADERS ${SHADER_HEADERS} ${header} PARENT_SCOPE)
endfunction()

shader(kMotionVectorsCs motion_vectors.hlsl cs_5_0 main)

configure_file(src/version.rc.in ${CMAKE_BINARY_DIR}/version.rc @ONLY)
set_source_files_properties(${CMAKE_BINARY_DIR}/version.rc PROPERTIES OBJECT_DEPENDS
                            ${CMAKE_SOURCE_DIR}/src/stbn_64x64x64.bin)

add_library(Persona3ReloadDLSS SHARED src/addon.cpp src/console_variables.cpp src/descriptors.cpp src/dlss.cpp
            src/reflex.cpp src/rt_capture.cpp src/hdr_materials.cpp ${CMAKE_BINARY_DIR}/version.rc ${SHADER_HEADERS})
target_include_directories(Persona3ReloadDLSS PRIVATE src third_party/imgui ${SHADER_DIR})
# UE Extended's resource helper includes <include/reshade.hpp>. Use this add-on's
# own ReShade headers everywhere, including the read-only HDR texture lookup.
set(HDR_DEPS ${CMAKE_SOURCE_DIR}/third_party/reno_bridge)
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/hdr/include/reshade.hpp" CONTENT "#include <reshade.hpp>\n")
target_include_directories(Persona3ReloadDLSS SYSTEM PRIVATE ${DLSS_SDK_DIR}/include ${NVAPI_DIR}
                           ${HDR_DEPS}/renodx ${HDR_DEPS}/gtl/include ${CMAKE_BINARY_DIR}/hdr)
target_link_libraries(Persona3ReloadDLSS PRIVATE reshade_utils ${DLSS_SDK_DIR}/lib/nvsdk_ngx_s.lib
                      ${NVAPI_DIR}/amd64/nvapi64.lib d3d12 dxgi dxguid crypt32)
set_target_properties(Persona3ReloadDLSS PROPERTIES SUFFIX ".addon64")
option(P3R_DEVELOPER "Enable renderer diagnostics and capture tools for local experiments" OFF)
if(P3R_DEVELOPER)
  target_compile_definitions(Persona3ReloadDLSS PRIVATE P3R_DEVELOPER=1)
endif()

# The HUD fix (docs/plan.md, "HUD fix"), a separate add-on. Its pixel shaders go into pipelines with the game's DXIL
# vertex shaders, so they are DXIL too, from the Windows SDK's dxc (which signs them with the SDK's dxil.dll):
# dxil_shader(<symbol> <file> <profile> <entry> [defines]) writes ${SHADER_DIR}/<symbol>.h.
find_program(DXC dxc REQUIRED)
set(HUD_SHADER_HEADERS)
function(dxil_shader symbol file profile entry)
  set(defines)
  foreach(define ${ARGN})
    list(APPEND defines -D ${define})
  endforeach()
  set(header ${SHADER_DIR}/${symbol}.h)
  add_custom_command(
    OUTPUT ${header}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
    COMMAND ${DXC} -nologo -T ${profile} -E ${entry} -O3 ${defines} -Vn ${symbol} -Fh ${header}
            ${CMAKE_SOURCE_DIR}/src/${file}
    DEPENDS src/${file}
    VERBATIM)
  set(HUD_SHADER_HEADERS ${HUD_SHADER_HEADERS} ${header} PARENT_SCOPE)
endfunction()

dxil_shader(kClampAlphaFloorPs hud_fix/clamp_alpha.hlsl ps_6_0 main VALUE=0)
dxil_shader(kClampAlphaCeilingPs hud_fix/clamp_alpha.hlsl ps_6_0 main VALUE=1)

configure_file(src/hud_fix/version.rc.in ${CMAKE_BINARY_DIR}/hud_fix_version.rc @ONLY)
add_library(Persona3ReloadHudFix SHARED src/hud_fix/addon.cpp ${CMAKE_BINARY_DIR}/hud_fix_version.rc
            ${HUD_SHADER_HEADERS})
target_include_directories(Persona3ReloadHudFix PRIVATE third_party/reshade third_party/imgui ${SHADER_DIR})
set_target_properties(Persona3ReloadHudFix PROPERTIES SUFFIX ".addon64")

# The DLSS add-on's stand-in for the game's ray traced AO composite pixel shader (DXIL, like the game's).
dxil_shader(kRtAoCompositePs rt_ao_composite.hlsl ps_6_0 main)
target_sources(Persona3ReloadDLSS PRIVATE ${SHADER_DIR}/kRtAoCompositePs.h)
# Development: the pass that corrects the ray traced AO texture in place before the composite (rt_ao_fix.hlsl).
dxil_shader(kRtAoFixCs rt_ao_fix.hlsl cs_6_0 main)
target_sources(Persona3ReloadDLSS PRIVATE ${SHADER_DIR}/kRtAoFixCs.h)
# DLSS Ray Reconstruction's guide buffers from the G-buffer (rr_guides.hlsl).
dxil_shader(kRrGuidesCs rr_guides.hlsl cs_6_0 main)
target_sources(Persona3ReloadDLSS PRIVATE ${SHADER_DIR}/kRrGuidesCs.h)
# Path tracing, stage 0 (docs/pathtracing.md): primary rays against the game's acceleration structure (inline ray
# tracing, shader model 6.5), and a ray generation library to test the game's shader identifiers in a pipeline of ours.
dxil_shader(kPtPrimaryCs pt_primary.hlsl cs_6_5 main)
target_sources(Persona3ReloadDLSS PRIVATE ${SHADER_DIR}/kPtPrimaryCs.h)
add_custom_command(
  OUTPUT ${SHADER_DIR}/kPtTestLib.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
  COMMAND ${DXC} -nologo -T lib_6_3 -O3 -Vn kPtTestLib -Fh ${SHADER_DIR}/kPtTestLib.h ${CMAKE_SOURCE_DIR}/src/pt_test.hlsl
  DEPENDS src/pt_test.hlsl
  VERBATIM)
target_sources(Persona3ReloadDLSS PRIVATE ${SHADER_DIR}/kPtTestLib.h)
# Stage 1: the debug ray generation and miss shaders that trace through the game's material hit groups.
add_custom_command(
  OUTPUT ${SHADER_DIR}/kPtDebugLib.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${SHADER_DIR}
  COMMAND ${DXC} -nologo -T lib_6_3 -O3 -Vn kPtDebugLib -Fh ${SHADER_DIR}/kPtDebugLib.h ${CMAKE_SOURCE_DIR}/src/pt_debug.hlsl
  DEPENDS src/pt_debug.hlsl
  VERBATIM)
target_sources(Persona3ReloadDLSS PRIVATE ${SHADER_DIR}/kPtDebugLib.h)
