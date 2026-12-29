cmake_minimum_required(VERSION 3.20)
project(bitcask_cpp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(BITCASK_BUILD_TESTS "Build unit and crash tests" ON)
option(BITCASK_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(BITCASK_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

if(BITCASK_ENABLE_ASAN AND BITCASK_ENABLE_TSAN)
    message(FATAL_ERROR "BITCASK_ENABLE_ASAN and BITCASK_ENABLE_TSAN cannot be enabled simultaneously.")
endif()

add_library(bitcask_warnings INTERFACE)
if(MSVC)
    target_compile_options(bitcask_warnings INTERFACE /W4 /WX /permissive- /Zc:__cplusplus)
else()
    target_compile_options(bitcask_warnings INTERFACE
        -Wall -Wextra -Wpedantic -Werror
        -Wconversion -Wsign-conversion
    )
endif()

add_library(bitcask_sanitizers INTERFACE)
if(BITCASK_ENABLE_ASAN)
    if(MSVC)
        target_compile_options(bitcask_sanitizers INTERFACE /fsanitize=address)
    else()
        target_compile_options(bitcask_sanitizers INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(bitcask_sanitizers INTERFACE -fsanitize=address,undefined)
    endif()
elseif(BITCASK_ENABLE_TSAN)
    if(NOT MSVC)
        target_compile_options(bitcask_sanitizers INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(bitcask_sanitizers INTERFACE -fsanitize=thread)
    endif()
endif()

add_library(bitcask_core STATIC
    src/crc32c.cpp
    src/codec.cpp
    # M2: add src/vfs_posix.cpp or src/vfs_win32.cpp
    # M3: add src/segment.cpp src/db.cpp
    # M5: add src/compactor.cpp
)

target_include_directories(bitcask_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(bitcask_core
    PUBLIC
        bitcask_warnings
        bitcask_sanitizers
)

if(BITCASK_BUILD_TESTS)
    enable_testing()

    add_executable(test_codec tests/test_codec.cpp)
    target_include_directories(test_codec PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_codec PRIVATE bitcask_core)
    add_test(NAME test_codec COMMAND test_codec)
endif()
