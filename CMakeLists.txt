cmake_minimum_required(VERSION 3.26)
project(milkyway_native LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 👇 add WIN32 so the linker looks for wWinMain instead of main
add_executable(milkyway_native WIN32
  src/main.cpp
)

target_compile_definitions(milkyway_native PRIVATE
  UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS
  _WIN32_WINNT=0x0A00
  SHADER_DIR="${CMAKE_SOURCE_DIR}/shaders"
)

target_include_directories(milkyway_native PRIVATE
  ${CMAKE_SOURCE_DIR}/external/d3dx12
)

target_link_libraries(milkyway_native
  d3d12 dxgi d3dcompiler Shell32
)

if (MSVC)
  target_compile_options(milkyway_native PRIVATE /W4 /permissive-)
endif()