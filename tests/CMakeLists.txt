add_executable(dirwatch_unit main.cpp test_glob.cpp test_coalescer.cpp test_internals.cpp)
target_link_libraries(dirwatch_unit PRIVATE dirwatch::dirwatch)
target_include_directories(dirwatch_unit PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME dirwatch_unit COMMAND dirwatch_unit)

add_executable(dirwatch_integration test_watcher.cpp)
target_link_libraries(dirwatch_integration PRIVATE dirwatch::dirwatch)
add_test(NAME dirwatch_integration COMMAND dirwatch_integration)
set_tests_properties(dirwatch_integration PROPERTIES TIMEOUT 300)
