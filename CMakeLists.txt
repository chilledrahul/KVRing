cmake_minimum_required(VERSION 3.16)
project(KVRing LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (MSVC)
    add_compile_options(/W4)
else()
    add_compile_options(-Wall -Wextra -Wpedantic -O2)
endif()

add_executable(kvring
    src/main.cpp
    src/platform.cpp
    src/kv_store.cpp
    src/hash_ring.cpp
    src/protocol.cpp
    src/wal.cpp
    src/node.cpp
    src/router.cpp
    src/client.cpp
    src/benchmark.cpp
)

target_include_directories(kvring PRIVATE include)

if (WIN32)
    target_link_libraries(kvring PRIVATE ws2_32)
endif()
