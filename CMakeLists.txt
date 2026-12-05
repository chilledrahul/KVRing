cmake_minimum_required(VERSION 3.16)
project(KVRing VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# -DKVRING_SANITIZE=address|undefined|thread|address,undefined   (GCC/Clang only)
set(KVRING_SANITIZE "" CACHE STRING "Sanitizers to enable, e.g. address,undefined or thread")
option(KVRING_WERROR "Treat warnings as errors" OFF)
option(KVRING_BUILD_TESTS "Build the automated test suite" ON)

find_package(Threads REQUIRED)

add_library(kvring_options INTERFACE)
if (MSVC)
    target_compile_options(kvring_options INTERFACE /W4)
    if (KVRING_WERROR)
        target_compile_options(kvring_options INTERFACE /WX)
    endif()
else()
    target_compile_options(kvring_options INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
    if (KVRING_WERROR)
        target_compile_options(kvring_options INTERFACE -Werror)
    endif()
    if (KVRING_SANITIZE)
        target_compile_options(kvring_options INTERFACE -fsanitize=${KVRING_SANITIZE} -fno-omit-frame-pointer -g)
        target_link_options(kvring_options INTERFACE -fsanitize=${KVRING_SANITIZE})
    endif()
endif()

# Everything except main(): shared by the executable and the tests.
add_library(kvring_core STATIC
    src/platform.cpp
    src/tcp_server.cpp
    src/protocol.cpp
    src/crc32.cpp
    src/fileio.cpp
    src/hlc.cpp
    src/kv_store.cpp
    src/wal.cpp
    src/engine.cpp
    src/hash_ring.cpp
    src/node.cpp
    src/peer.cpp
    src/router.cpp
    src/client.cpp
    src/benchmark.cpp
)
target_include_directories(kvring_core PUBLIC include)
target_link_libraries(kvring_core PUBLIC kvring_options Threads::Threads)
if (WIN32)
    target_link_libraries(kvring_core PUBLIC ws2_32)
endif()

add_executable(kvring src/main.cpp)
target_link_libraries(kvring PRIVATE kvring_core)

if (KVRING_BUILD_TESTS AND NOT WIN32)
    enable_testing()
    add_subdirectory(tests)
endif()
