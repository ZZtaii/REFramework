cmake_minimum_required(VERSION 3.20)
project(OpenUpscalerPlugin LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static runtime: the plugin needs no Visual C++ redistributable on the player's PC.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# The vendor kits are not part of this repository. See README.md for where they come from.
set(DEPS "${CMAKE_SOURCE_DIR}/deps")

add_library(plugin SHARED
    src/plugin.cpp
    src/dlss.cpp
    src/fsr.cpp
    src/xess.cpp
    src/version.rc
)

# REFramework loads the upscaler backend by this exact name.
set_target_properties(plugin PROPERTIES OUTPUT_NAME "PDPerfPlugin")

target_include_directories(plugin PRIVATE
    "${DEPS}/dlss/include"
    "${DEPS}/fsr/Kits/FidelityFX/api/include"
    "${DEPS}/fsr/Kits/FidelityFX/upscalers/include"
    "${DEPS}/xess/inc"
)

target_compile_definitions(plugin PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WINDOWS)
target_compile_options(plugin PRIVATE /W4 /permissive-)

target_link_libraries(plugin PRIVATE
    "${DEPS}/dlss/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib"
    "${DEPS}/xess/lib/libxess.lib"
    d3d12
    dxgi
    delayimp
)

# Without Intel's DLL beside it the plugin must still load; XeSS is then simply not offered.
target_link_options(plugin PRIVATE /DELAYLOAD:libxess.dll)

# Test tool: feeds a made-up moving scene through a plugin outside any game.
add_executable(harness test/harness.cpp)
target_compile_definitions(harness PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(harness PRIVATE d3d12 dxgi)
