add_executable(dirwatch-cli cli.cpp)
target_link_libraries(dirwatch-cli PRIVATE dirwatch::dirwatch)

add_executable(inbox_processor inbox_processor.cpp)
target_link_libraries(inbox_processor PRIVATE dirwatch::dirwatch)

add_executable(inbox_service inbox_service/main.cpp)
target_link_libraries(inbox_service PRIVATE dirwatch::dirwatch)
if(WIN32)
    target_link_libraries(inbox_service PRIVATE advapi32)  # Service Control Manager API
endif()
