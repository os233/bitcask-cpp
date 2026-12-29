cmake_minimum_required(VERSION 3.20)
project(bitcask_cpp VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(BITCASK_BUILD_TESTS "Build unit and crash tests" ON)
option(BITCASK_ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(BITCASK_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(BITCASK_BUILD_FUZZER "Build libFuzzer targets (Clang only)" OFF)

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
    if(MSVC)
        message(FATAL_ERROR "BITCASK_ENABLE_TSAN requires a toolchain with ThreadSanitizer support.")
    endif()
    target_compile_options(bitcask_sanitizers INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(bitcask_sanitizers INTERFACE -fsanitize=thread)
endif()

if(WIN32)
    set(BITCASK_VFS_SOURCE src/vfs_win32.cpp)
else()
    set(BITCASK_VFS_SOURCE src/vfs_posix.cpp)
endif()

set(BITCASK_CORE_SOURCES
    src/crc32c.cpp
    src/codec.cpp
    ${BITCASK_VFS_SOURCE}
    src/segment.cpp
    src/db.cpp
)

find_package(Threads REQUIRED)
function(bitcask_add_core target)
    add_library(${target} STATIC ${BITCASK_CORE_SOURCES})
    target_include_directories(${target}
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(${target} PUBLIC bitcask_warnings bitcask_sanitizers Threads::Threads)
endfunction()
bitcask_add_core(bitcask_core)

add_executable(bitcask_cli tools/bitcask_cli.cpp)
target_include_directories(bitcask_cli PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(bitcask_cli PRIVATE bitcask_core)

if(BITCASK_BUILD_FUZZER)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # Coverage must reach DB recovery and the parsers, not just the harness.
        # Keep the normal core separate so tests/CLI do not need the fuzz runtime.
        bitcask_add_core(bitcask_fuzz_core)
        target_compile_options(bitcask_fuzz_core PRIVATE -fsanitize=fuzzer-no-link)
        add_executable(fuzz_recovery fuzz/fuzz_recovery.cpp)
        target_include_directories(fuzz_recovery PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/tests
        )
        target_link_libraries(fuzz_recovery PRIVATE bitcask_fuzz_core)
        target_compile_options(fuzz_recovery PRIVATE -fsanitize=fuzzer-no-link)
        target_link_options(fuzz_recovery PRIVATE -fsanitize=fuzzer)
    else()
        message(FATAL_ERROR "BITCASK_BUILD_FUZZER requires Clang with libFuzzer.")
    endif()
endif()

if(BITCASK_BUILD_TESTS)
    enable_testing()

    add_executable(test_codec tests/test_codec.cpp)
    target_include_directories(test_codec PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_codec PRIVATE bitcask_core)
    add_test(NAME test_codec COMMAND test_codec)

    add_executable(test_vfs tests/test_vfs.cpp)
    target_include_directories(test_vfs PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_vfs PRIVATE bitcask_core)
    add_test(NAME test_vfs COMMAND test_vfs)

    add_executable(test_oracle tests/test_oracle.cpp)
    target_include_directories(test_oracle PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_oracle PRIVATE bitcask_core)
    add_test(NAME test_oracle COMMAND test_oracle)

    add_executable(test_crash tests/test_crash.cpp)
    target_include_directories(test_crash PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_crash PRIVATE bitcask_core)
    add_test(NAME test_crash COMMAND test_crash)

    add_executable(test_compact tests/test_compact.cpp)
    target_include_directories(test_compact PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_compact PRIVATE bitcask_core)
    add_test(NAME test_compact COMMAND test_compact)
endif()
