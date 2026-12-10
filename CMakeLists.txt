cmake_minimum_required(VERSION 3.20)
project(warplab CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# Third-party code is not in this repository. scripts/fetch-deps.bat clones it into deps/.
set(DEPS_DIR "${CMAKE_SOURCE_DIR}/deps")
set(IMGUI_DIR "${DEPS_DIR}/imgui")
set(NGX_DIR "${DEPS_DIR}/Streamline/external/ngx-sdk")
if(NOT EXISTS "${IMGUI_DIR}/imgui.h" OR NOT EXISTS "${NGX_DIR}/include/nvsdk_ngx.h")
    message(FATAL_ERROR "Dependencies are missing. Run scripts\\fetch-deps.bat first (build.bat does this for you).")
endif()

# Folder holding the files pulled from THE FINALS by scripts/get-reflex2-files.cmd.
# It is searched recursively, so a folder containing just nvngx_latewarp.dll works too.
set(FINALS_DIR "${CMAKE_SOURCE_DIR}/finals-reflex2" CACHE PATH "Folder containing nvngx_latewarp.dll")

add_executable(warplab WIN32
    src/main.cpp
    src/latewarp.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx12.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp)

target_include_directories(warplab PRIVATE ${IMGUI_DIR} ${IMGUI_DIR}/backends ${NGX_DIR}/include)
target_compile_definitions(warplab PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(warplab PRIVATE d3d12 dxgi dxguid d3dcompiler winmm
    $<IF:$<CONFIG:Debug>,${NGX_DIR}/lib/Windows_x86_64/nvsdk_ngx_d_dbg.lib,${NGX_DIR}/lib/Windows_x86_64/nvsdk_ngx_d.lib>)

file(GLOB_RECURSE LATEWARP_DLLS "${FINALS_DIR}/nvngx_latewarp.dll")
if(LATEWARP_DLLS)
    list(GET LATEWARP_DLLS 0 LATEWARP_DLL)
    message(STATUS "Frame Warp runtime: ${LATEWARP_DLL}")
    add_custom_command(TARGET warplab POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${LATEWARP_DLL}" "$<TARGET_FILE_DIR:warplab>")
else()
    message(WARNING "nvngx_latewarp.dll was not found under ${FINALS_DIR}. "
        "The demo will build, but Frame Warp stays off until you run scripts\\get-reflex2-files.cmd "
        "and build again, or copy the DLL next to warplab.exe yourself.")
endif()
