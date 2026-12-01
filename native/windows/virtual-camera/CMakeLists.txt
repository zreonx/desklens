cmake_minimum_required(VERSION 3.20)
project(desklens_vcam LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

if(MSVC)
    add_link_options("/MANIFEST:NO")
endif()

add_library(desklens_vcam SHARED
    src/vcam_controller.cpp
    src/audio_output.cpp
)
target_include_directories(desklens_vcam PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../virtual-mic/include
)
target_compile_definitions(desklens_vcam PRIVATE DESKLENS_VCAM_EXPORTS UNICODE _UNICODE)
target_link_libraries(desklens_vcam PRIVATE mfplat mf mfuuid ole32 advapi32 strmiids uuid)

add_library(DeskLensVirtualCameraSource SHARED
    src/vcam_media_source.cpp
    src/DeskLensVirtualCameraSource.def
)
target_include_directories(DeskLensVirtualCameraSource PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(DeskLensVirtualCameraSource PRIVATE UNICODE _UNICODE)
target_link_libraries(DeskLensVirtualCameraSource PRIVATE mfplat mf mfuuid ole32 advapi32 shlwapi winmm)

add_executable(vcam_smoke_test
    src/vcam_smoke_test.cpp
)
target_link_libraries(vcam_smoke_test PRIVATE desklens_vcam mfplat mf mfuuid ole32)
