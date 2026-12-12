cmake_minimum_required(VERSION 3.22.1)
project(fluxomt_native CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# libvmx (codec VMX d'Open Media Transport, licence MIT), sources officielles non modifiées :
# chemin ARM NEON (vmxcodec_arm.cpp) par sse2neon. Compilée dans la même bibliothèque que le pont JNI.
add_library(fluxomt SHARED
    vmxjni.cpp
    libvmx/vmxcodec.cpp
    libvmx/vmxcodec_arm.cpp)

target_include_directories(fluxomt PRIVATE libvmx)
target_compile_options(fluxomt PRIVATE -O3 -fdeclspec -fvisibility=hidden -Wno-unused-parameter
    -Wno-unused-variable -Wno-unused-but-set-variable -Wno-sign-compare -Wno-deprecated-declarations)
target_link_libraries(fluxomt PRIVATE jnigraphics log)
# pages de 16 Ko (Android 15 et plus)
target_link_options(fluxomt PRIVATE "-Wl,-z,max-page-size=16384")
