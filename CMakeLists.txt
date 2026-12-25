cmake_minimum_required(VERSION 3.20)
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
project(presentmon-bridge VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(BRIDGE_VERSION_STRING "v${PROJECT_VERSION}"
    CACHE STRING "Version string printed by presentmon-bridge --version")

set(PRESENTMON_SDK_DIR "C:/Program Files/Intel/PresentMon/SDK"
    CACHE PATH "Path to Intel PresentMon Service SDK directory containing PresentMonAPI.h and PresentMonAPI2Loader.{lib,dll}")

set(_PM_HEADER "${PRESENTMON_SDK_DIR}/PresentMonAPI.h")
set(_PM_LIB    "${PRESENTMON_SDK_DIR}/PresentMonAPI2Loader.lib")
set(_PM_DLL    "${PRESENTMON_SDK_DIR}/PresentMonAPI2Loader.dll")

if(NOT EXISTS "${_PM_HEADER}")
    message(FATAL_ERROR "PresentMonAPI.h not found in PRESENTMON_SDK_DIR='${PRESENTMON_SDK_DIR}'")
endif()
if(NOT EXISTS "${_PM_LIB}")
    message(FATAL_ERROR "PresentMonAPI2Loader.lib not found in PRESENTMON_SDK_DIR='${PRESENTMON_SDK_DIR}'")
endif()
if(NOT EXISTS "${_PM_DLL}")
    message(FATAL_ERROR "PresentMonAPI2Loader.dll not found in PRESENTMON_SDK_DIR='${PRESENTMON_SDK_DIR}'")
endif()

add_executable(presentmon-bridge
    src/main.cpp
)

target_include_directories(presentmon-bridge PRIVATE
    "${PRESENTMON_SDK_DIR}"
)

target_link_libraries(presentmon-bridge PRIVATE
    "${_PM_LIB}"
)

target_compile_definitions(presentmon-bridge PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    "PRESENTMON_BRIDGE_VERSION=\"${BRIDGE_VERSION_STRING}\""
)

if(MSVC)
    set_property(TARGET presentmon-bridge PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_compile_options(presentmon-bridge PRIVATE /W4 /utf-8 /EHsc)
endif()

# Copy ONLY PresentMonAPI2Loader.dll alongside the executable (never copy PresentMonAPI2.dll)
add_custom_command(TARGET presentmon-bridge POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_PM_DLL}"
        "$<TARGET_FILE_DIR:presentmon-bridge>/PresentMonAPI2Loader.dll"
    COMMENT "Copying PresentMonAPI2Loader.dll to output directory"
)
