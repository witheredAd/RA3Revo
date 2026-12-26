cmake_minimum_required(VERSION 3.20)
project(RA3RevoEngine LANGUAGES CXX)

if(NOT MSVC)
    message(FATAL_ERROR "RA3Revo targets 32-bit x86 MSVC (ra3_1.12.game uses __thiscall / inline x86 asm).")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "RA3Revo must be configured for Win32 (x86): cmake -S engine -B build -A Win32")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

file(GLOB ENGINE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

add_library(RA3RevoEngine SHARED ${ENGINE_SOURCES})
target_include_directories(RA3RevoEngine PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_options(RA3RevoEngine PRIVATE /MP /utf-8 /O2 /EHsc /MT /W3)
target_link_libraries(RA3RevoEngine PRIVATE winmm user32 synchronization)
set_target_properties(RA3RevoEngine PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_SOURCE_DIR}"
)

add_executable(ra3revo_inject ra3revo_inject.cpp)
target_compile_options(ra3revo_inject PRIVATE /utf-8 /O2 /EHsc /MT /W3)
set_target_properties(ra3revo_inject PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_SOURCE_DIR}"
)
