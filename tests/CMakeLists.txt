file(GLOB KVRING_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)

add_executable(kvring_tests ${KVRING_TEST_SOURCES})
target_link_libraries(kvring_tests PRIVATE kvring_core)
# The crash tests launch the real server binary and kill it with SIGKILL.
target_compile_definitions(kvring_tests PRIVATE KVRING_BINARY="$<TARGET_FILE:kvring>")
add_dependencies(kvring_tests kvring)

add_test(NAME kvring_tests COMMAND kvring_tests)
set_tests_properties(kvring_tests PROPERTIES TIMEOUT 600)
