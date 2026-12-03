cmake_minimum_required(VERSION 3.21)
project(FluxOMT VERSION 1.2.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")   # static CRT: no redistributable needed

# --- HLSL -> C headers (compiled at build time, nothing to compile at run time)
file(GLOB FXC_CANDIDATES "C:/Program Files (x86)/Windows Kits/10/bin/*/x64/fxc.exe")
list(SORT FXC_CANDIDATES COMPARE NATURAL ORDER DESCENDING)
list(GET FXC_CANDIDATES 0 FXC)
if(NOT FXC)
  message(FATAL_ERROR "fxc.exe (Windows SDK) introuvable")
endif()
set(GEN_DIR ${CMAKE_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${GEN_DIR})
set(HLSL ${CMAKE_SOURCE_DIR}/src/shaders/convert.hlsl)
add_custom_command(
  OUTPUT ${GEN_DIR}/convert_vs.h ${GEN_DIR}/convert_ps.h
  COMMAND "${FXC}" /nologo /O3 /T vs_4_0 /E VS /Vn g_convertVS /Fh ${GEN_DIR}/convert_vs.h ${HLSL}
  COMMAND "${FXC}" /nologo /O3 /T ps_4_0 /E PS /Vn g_convertPS /Fh ${GEN_DIR}/convert_ps.h ${HLSL}
  DEPENDS ${HLSL}
  VERBATIM)

add_executable(FluxOMT WIN32
  src/main.cpp
  src/ui.cpp
  src/ui.h
  src/video.cpp
  src/camera.cpp
  src/audio.cpp
  src/obs.cpp
  src/app.rc
  ${GEN_DIR}/convert_vs.h
  ${GEN_DIR}/convert_ps.h)

target_include_directories(FluxOMT PRIVATE src third_party/omt ${GEN_DIR})
target_compile_definitions(FluxOMT PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_compile_options(FluxOMT PRIVATE /W3 /utf-8 /permissive- /fp:fast
  $<$<CONFIG:Release>:/O2 /GL /Gy /GS->)
target_link_options(FluxOMT PRIVATE /MANIFEST:NO
  $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO>)
target_link_directories(FluxOMT PRIVATE third_party/omt)
target_link_libraries(FluxOMT PRIVATE libomt d2d1 dwrite dwmapi d3d11 dxgi avrt winmm ole32 oleaut32 strmiids version)

# What the exe needs next to it: the OMT libraries, and the OBS plugin the application can install.
add_custom_command(TARGET FluxOMT POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/third_party/omt/libomt.dll
    ${CMAKE_SOURCE_DIR}/third_party/omt/libvmx.dll
    $<TARGET_FILE_DIR:FluxOMT>
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:FluxOMT>/obs-plugin
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/third_party/omt/obs-plugin/omtplugin.dll
    $<TARGET_FILE_DIR:FluxOMT>/obs-plugin
  VERBATIM)

# --- test tools, not shipped
# omtprobe: command line receiver that measures a stream
add_executable(omtprobe tools/omtprobe.cpp)
target_include_directories(omtprobe PRIVATE third_party/omt)
target_compile_definitions(omtprobe PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_directories(omtprobe PRIVATE third_party/omt)
target_link_libraries(omtprobe PRIVATE libomt)

# motion: on-screen animation to load capture and encoding
add_executable(motion WIN32 tools/motion.cpp)

# camtest: console check of the capture-device module
add_executable(camtest tools/camtest.cpp src/camera.cpp)
target_include_directories(camtest PRIVATE src)
target_compile_definitions(camtest PRIVATE UNICODE _UNICODE)
target_compile_options(camtest PRIVATE /utf-8)
target_link_libraries(camtest PRIVATE ole32 oleaut32 strmiids)
