# mgpu_host - the output program of MGPU Link (see mgpu_host.cpp).
cmake_minimum_required(VERSION 3.21)
project(mgpu_host CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
add_executable(mgpu_host mgpu_host.cpp)
# The add-on's sources are in ../addon (one folder since 2026-12-05). Before that they were the bridge's folder
# (../../_mgpu_src) with this project's files over them (../overrides): those places are still looked in, after it.
set(MGPU_HOST_ADDON "${CMAKE_CURRENT_SOURCE_DIR}/../addon")
if(EXISTS "${MGPU_HOST_ADDON}/src/host_link_proto.h" AND EXISTS "${MGPU_HOST_ADDON}/ext/ngx/nvsdk_ngx.h")
    set(MGPU_HOST_PROTO "${MGPU_HOST_ADDON}/src")
    set(MGPU_HOST_EXT "${MGPU_HOST_ADDON}/ext")
else()
    set(MGPU_HOST_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/../overrides/src")
    set(MGPU_HOST_EXT "${CMAKE_CURRENT_SOURCE_DIR}/../../_mgpu_src/ext")
endif()
# The two ImGui headers (declarations only; ReShade supplies the functions): kept with the add-on's sources, or where
# the add-on's build fetched them.
set(MGPU_HOST_IMGUI_DIR "")
foreach(_dir "${MGPU_HOST_ADDON}/deps/imgui" "${MGPU_HOST_ADDON}/build/ext/imgui"
             "${CMAKE_CURRENT_SOURCE_DIR}/../stage/build/ext/imgui" "${CMAKE_CURRENT_SOURCE_DIR}/../../_mgpu_src/build/ext/imgui")
    if(MGPU_HOST_IMGUI_DIR STREQUAL "" AND EXISTS "${_dir}/imgui.h" AND EXISTS "${_dir}/imconfig.h")
        set(MGPU_HOST_IMGUI_DIR "${_dir}")
    endif()
endforeach()
if(MGPU_HOST_IMGUI_DIR STREQUAL "")
    message(FATAL_ERROR "mgpu_host: imgui.h was not found (the add-on's build fetches it; build the add-on first)")
endif()
message(STATUS "mgpu_host: shared header from ${MGPU_HOST_PROTO}, NGX and ReShade headers from ${MGPU_HOST_EXT}, ImGui from ${MGPU_HOST_IMGUI_DIR}")
target_include_directories(mgpu_host PRIVATE
    "${MGPU_HOST_PROTO}"
    "${MGPU_HOST_EXT}/ngx"
    "${MGPU_HOST_EXT}/reshade"
    "${MGPU_HOST_IMGUI_DIR}")
target_compile_definitions(mgpu_host PRIVATE NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
# The panel's and the display's texts are Korean, written in UTF-8: read and emitted as UTF-8 (ImGui expects UTF-8).
if(MSVC)
    target_compile_options(mgpu_host PRIVATE /utf-8)
endif()
target_link_libraries(mgpu_host PRIVATE d3d12 dxgi dxguid d3dcompiler user32 gdi32 advapi32 psapi)
set_target_properties(mgpu_host PROPERTIES RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}")
