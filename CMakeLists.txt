cmake_minimum_required(VERSION 3.20)
project(always-on VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(always-on WIN32
    src/main.cpp
    src/resource.rc
)

target_link_libraries(always-on PRIVATE
    user32 gdi32 gdiplus shell32
)

set_target_properties(always-on PROPERTIES
    VS_DPI_AWARE "PerMonitor"
    OUTPUT_NAME  "always-on"
)
