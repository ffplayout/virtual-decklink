cmake_minimum_required(VERSION 3.24)
project(virtual-decklink LANGUAGES C CXX)

if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "The IPC player supports macOS and Linux")
endif()

include(FetchContent)
# Build a real static SDL, independent of the host's SDL installation.
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(SDL3
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.20/SDL3-3.4.20.tar.gz
    URL_HASH SHA256=f3bb06f55bed9557227a700af2ea62e49497ebdf58037732a731a5fb3ef8581f
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(SDL3)
configure_file("${sdl3_SOURCE_DIR}/LICENSE.txt" "${CMAKE_BINARY_DIR}/../SDL3-LICENSE.txt" COPYONLY)

add_executable(virtual-decklink main.cpp)
target_compile_features(virtual-decklink PRIVATE cxx_std_17)
target_compile_options(virtual-decklink PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(virtual-decklink PRIVATE SDL3::SDL3-static)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(virtual-decklink PRIVATE rt)
endif()
set_target_properties(virtual-decklink PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/..")
