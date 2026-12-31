set(TEXTRACTOR_RUNTIME_DIR "" CACHE PATH "Directory containing x86 and x64 Textractor bundles")

if(WIN32 AND CURRENT_ARCH STREQUAL "x86")
    if(MSVC AND NOT TEXTRACTOR_RUNTIME_DIR)
        add_subdirectory(third_party)
    endif()
    return()
endif()

find_package(Qt6 REQUIRED COMPONENTS Core)
add_library(libat-textractor SHARED
    src/plugin_main.h src/plugin_main.cpp
    src/process_utils.h src/process_utils.cpp
    src/plugin_worker.h src/plugin_worker.cpp
    resources/metadata.json
    ../../include/host/plugininterface.h
)

target_include_directories(libat-textractor PRIVATE ../../include)
target_link_libraries(libat-textractor PRIVATE Qt6::Core)
set_target_properties(libat-textractor PROPERTIES AUTOMOC ON PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${PLUGINS_OUTPUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY "${PLUGINS_OUTPUT_DIR}")

if(TEXTRACTOR_RUNTIME_DIR)
    foreach(arch x86 x64)
        configure_file(resources/bin/metadata.json "${PLUGINS_BIN_DIR}/textractor/${arch}/metadata.json" COPYONLY)
        foreach(binary TextractorCLI.exe texthook.dll)
            configure_file("${TEXTRACTOR_RUNTIME_DIR}/${arch}/${binary}"
                           "${PLUGINS_BIN_DIR}/textractor/${arch}/${binary}" COPYONLY)
        endforeach()
    endforeach()
elseif(MSVC)
    add_subdirectory(third_party)
    add_dependencies(libat-textractor TextractorCLI texthook)
endif()
