cmake_minimum_required(VERSION 3.20)
project(bt_bridge_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(bt-bridge-cpp
    main.cpp
    audio_engine.cpp
    bt_receiver.cpp
    wifi_audio_rx.cpp
)

target_compile_definitions(bt-bridge-cpp PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)

if(MSVC)
    target_compile_options(bt-bridge-cpp PRIVATE /O2 /W3 /EHsc /utf-8 /permissive- /bigobj)
endif()

target_link_libraries(bt-bridge-cpp PRIVATE
    ole32
    avrt
    mmdevapi
    propsys
    ws2_32
    windowsapp
    shell32
)
