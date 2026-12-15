enable_language(C)

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(AT_OVERLAY_ARCH "x64")
else()
    set(AT_OVERLAY_ARCH "x86")
endif()


set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/metadata.json")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/resources/metadata.json" RAW_JSON_CONTENT)
string(REGEX REPLACE "\n"    " " RAW_JSON_CONTENT "${RAW_JSON_CONTENT}")
string(REGEX REPLACE "[ ]+" " " RAW_JSON_CONTENT "${RAW_JSON_CONTENT}")
string(REPLACE "\"" "\"\"" CONFIG_JSON_PATH "${RAW_JSON_CONTENT}")
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/resources/windows.rc.in
    ${CMAKE_CURRENT_BINARY_DIR}/windows.rc
    @ONLY
)

if(NOT EXISTS "${IMGUI_DIR}/imgui.h")
    message(FATAL_ERROR "Dear ImGui not found at ${IMGUI_DIR}")
endif()

set(DETOURS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/detours")
add_library(at_detours STATIC
    ${DETOURS_DIR}/detours.cpp
    ${DETOURS_DIR}/modules.cpp
    ${DETOURS_DIR}/disasm.cpp
)
target_include_directories(at_detours PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

add_library(at_overlay_imgui_dx STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx9.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx10.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx12.cpp
    ${AT_OVERLAY_WIN}/capture/gl/imgui_gl_backend.cpp
)
target_include_directories(at_overlay_imgui_dx PUBLIC ${IMGUI_DIR} ${IMFILEBROWSER_DIR})

if(AT_OVERLAY_BUILD_VULKAN)
    find_package(Vulkan)
    if(Vulkan_FOUND)
        set(AT_OVERLAY_HAVE_VULKAN ON)
        add_library(at_overlay_imgui_vk STATIC
            ${IMGUI_DIR}/imgui.cpp
            ${IMGUI_DIR}/imgui_draw.cpp
            ${IMGUI_DIR}/imgui_tables.cpp
            ${IMGUI_DIR}/imgui_widgets.cpp
            ${IMGUI_DIR}/backends/imgui_impl_vulkan.cpp
        )
        target_include_directories(at_overlay_imgui_vk PUBLIC ${IMGUI_DIR} ${IMFILEBROWSER_DIR} ${Vulkan_INCLUDE_DIRS})
        target_compile_definitions(at_overlay_imgui_vk PUBLIC
            IMGUI_IMPL_VULKAN_NO_PROTOTYPES=1
            VK_NO_PROTOTYPES=1
        )
    else()
        message(STATUS "libat-overlay: Vulkan SDK not found, skipping the Vulkan layer")
    endif()
endif()

add_library(libat-overlay SHARED
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/obs-studio/graphics-hook/d3d10-capture.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/obs-studio/graphics-hook/d3d11-capture.cpp
    ${AT_OVERLAY_WIN}/capture/d3d/obs_dxgi_bridge.cpp
    ${AT_OVERLAY_WIN}/capture/d3d/obs_d3d9_bridge.cpp
    ${AT_OVERLAY_WIN}/capture/d3d/d3d9_offsets.cpp
    ${AT_OVERLAY_WIN}/capture/d3d/obs_d3d12_bridge.cpp
    ${AT_OVERLAY_WIN}/capture/d3d/obs_dxgi_hook_bridge.cpp
    ${AT_OVERLAY_WIN}/capture/gl/obs_gl_capture.c
    ${AT_OVERLAY_WIN}/capture/gl/obs_gl_bridge.cpp
    ${AT_OVERLAY_WIN}/inject/dllmain.cpp
    ${AT_OVERLAY_WIN}/backends/hook_dxgi.cpp
    ${AT_OVERLAY_WIN}/backends/overlay_d3d11.cpp
    ${AT_OVERLAY_WIN}/backends/overlay_d3d12.cpp
    ${AT_OVERLAY_WIN}/backends/overlay_d3d10.cpp
    ${AT_OVERLAY_WIN}/backends/overlay_d3d9.cpp
    ${AT_OVERLAY_WIN}/backends/overlay_gl.cpp
    ${AT_OVERLAY_WIN}/capture/win_capture.cpp
    ${AT_OVERLAY_COMMON}/overlay_text.cpp
    ${AT_OVERLAY_COMMON}/overlay_ui.cpp
    ${AT_OVERLAY_WIN}/win_input.cpp
    ${AT_OVERLAY_COMMON}/overlay_interact.cpp
    ${AT_OVERLAY_COMMON}/overlay_controls.cpp
    ${AT_OVERLAY_COMMON}/overlay_localization.cpp
    ${AT_OVERLAY_COMMON}/overlay_icons.cpp
    ${AT_OVERLAY_COMMON}/overlay_zones.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/windows.rc
)
target_include_directories(libat-overlay PRIVATE
    ${AT_OVERLAY_WIN}/capture/d3d
    ${AT_OVERLAY_WIN}/capture
    ${DETOURS_DIR}
    ${AT_OVERLAY_COMMON}
    ${AT_OVERLAY_WIN}
    ${AT_OVERLAY_WIN}/backends
    ${AT_OVERLAY_WIN}/layer
    ${AT_PLUGINS_INCLUDE}
)
target_link_libraries(libat-overlay PRIVATE
    at_detours at_overlay_imgui_dx
    d3d9 d3d10 d3d11 d3d12 dxgi dxguid opengl32
)
set_target_properties(libat-overlay PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${PLUGINS_OUTPUT_DIR}
    RUNTIME_OUTPUT_DIRECTORY ${PLUGINS_OUTPUT_DIR}
    OUTPUT_NAME "libat-overlay_${AT_OVERLAY_ARCH}"
    PREFIX ""
)

if(AT_OVERLAY_HAVE_VULKAN)
    target_sources(libat-overlay PRIVATE
        ${AT_OVERLAY_WIN}/capture/vulkan/obs_vk_adapter.c
        ${AT_OVERLAY_WIN}/layer/capture_bridge.cpp
        ${AT_OVERLAY_COMMON}/overlay_vk.cpp
        ${AT_OVERLAY_WIN}/layer/vklayer.def
    )
    target_compile_definitions(libat-overlay PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(libat-overlay PRIVATE at_overlay_imgui_vk)
endif()
