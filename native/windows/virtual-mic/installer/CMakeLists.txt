cmake_minimum_required(VERSION 3.20)
project(desklens_mic_install LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

if(MSVC)
    add_link_options("/MANIFEST:NO")
endif()

add_executable(desklens_mic_install
    desklens_mic_install.cpp
)

target_include_directories(desklens_mic_install PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

target_compile_definitions(desklens_mic_install PRIVATE
    UNICODE
    _UNICODE
)

target_link_libraries(desklens_mic_install PRIVATE
    setupapi
    newdev
    advapi32
)
