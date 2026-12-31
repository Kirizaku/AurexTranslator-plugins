cmake_minimum_required(VERSION 3.20)
project(TextractorRuntime LANGUAGES C CXX)
if(NOT MSVC)
    message(FATAL_ERROR "Build the Windows runtime with Visual Studio")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# Parent projects using legacy CMP0091 put /MD directly in the compiler flags
foreach(lang C CXX)
    foreach(config DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
        set(flags CMAKE_${lang}_FLAGS_${config})
        string(REPLACE "/MD" "/MT" ${flags} "${${flags}}")
    endforeach()
endforeach()
add_compile_definitions(UNICODE _UNICODE VERSION="5.2.0" ENGLISH)
add_compile_options(/utf-8 /wd4018)
include_directories("${CMAKE_CURRENT_SOURCE_DIR}/include")
add_library(pch STATIC "${CMAKE_CURRENT_SOURCE_DIR}/text.cpp")
target_precompile_headers(pch PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include/common.h")
add_library(text STATIC "${CMAKE_CURRENT_SOURCE_DIR}/text.cpp")
link_libraries(text)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/host" host)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/texthook" texthook)
install(TARGETS TextractorCLI texthook RUNTIME DESTINATION . LIBRARY DESTINATION .)

install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/../resources/bin/metadata.json" DESTINATION .)

if(PLUGINS_BIN_DIR)
    configure_file("../resources/bin/metadata.json" "${PLUGINS_BIN_DIR}/textractor/${CURRENT_ARCH}/metadata.json" COPYONLY)
    set_target_properties(TextractorCLI texthook PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${PLUGINS_BIN_DIR}/textractor/${CURRENT_ARCH}"
        LIBRARY_OUTPUT_DIRECTORY "${PLUGINS_BIN_DIR}/textractor/${CURRENT_ARCH}")
endif()
