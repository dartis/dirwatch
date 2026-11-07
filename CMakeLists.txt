cmake_minimum_required(VERSION 3.21)
project(dirwatch VERSION 0.1.0 DESCRIPTION "Cross-platform event-driven directory watching" LANGUAGES CXX)

set(DIRWATCH_CXX_STANDARD 23 CACHE STRING "C++ standard to build with (23 or 26)")
set_property(CACHE DIRWATCH_CXX_STANDARD PROPERTY STRINGS 23 26)
option(DIRWATCH_BUILD_TESTS    "Build dirwatch tests"    ${PROJECT_IS_TOP_LEVEL})
option(DIRWATCH_BUILD_EXAMPLES "Build dirwatch examples" ${PROJECT_IS_TOP_LEVEL})
option(DIRWATCH_INSTALL        "Generate install rules"  ${PROJECT_IS_TOP_LEVEL})
option(DIRWATCH_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)

find_package(Threads REQUIRED)
include(GNUInstallDirs)

add_library(dirwatch
    src/watcher.cpp
    src/coalescer.cpp
    src/glob.cpp
    src/common.cpp
    src/backend_poll.cpp)
add_library(dirwatch::dirwatch ALIAS dirwatch)

if(CMAKE_SYSTEM_NAME MATCHES "Linux|Android")
    target_sources(dirwatch PRIVATE src/backend_inotify.cpp)
elseif(WIN32)
    target_sources(dirwatch PRIVATE src/backend_windows.cpp)
    target_compile_definitions(dirwatch PRIVATE _WIN32_WINNT=0x0A00 UNICODE _UNICODE)
    set_target_properties(dirwatch PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
elseif(APPLE)
    target_sources(dirwatch PRIVATE src/backend_fsevents.cpp)
    target_link_libraries(dirwatch PRIVATE "-framework CoreServices")
else()
    target_sources(dirwatch PRIVATE src/backend_none.cpp)  # Auto falls back to polling
endif()

if("cxx_std_${DIRWATCH_CXX_STANDARD}" IN_LIST CMAKE_CXX_COMPILE_FEATURES)
    target_compile_features(dirwatch PUBLIC cxx_std_${DIRWATCH_CXX_STANDARD})
else()
    # Older CMake releases don't map C++26 for compilers that already support it (GCC 13, Clang 17/18).
    message(STATUS "dirwatch: CMake has no cxx_std_${DIRWATCH_CXX_STANDARD} for this compiler; passing the flag directly")
    target_compile_features(dirwatch PUBLIC cxx_std_23)
    if(MSVC)
        target_compile_options(dirwatch PUBLIC /std:c++latest)
    else()
        target_compile_options(dirwatch PUBLIC -std=c++2c)
    endif()
endif()
set_target_properties(dirwatch PROPERTIES
    CXX_EXTENSIONS OFF
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    EXPORT_NAME dirwatch)
target_include_directories(dirwatch PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(dirwatch PUBLIC Threads::Threads)

if(MSVC)
    target_compile_options(dirwatch PRIVATE /W4 /permissive- /utf-8 $<$<BOOL:${DIRWATCH_WARNINGS_AS_ERRORS}>:/WX>)
else()
    target_compile_options(dirwatch PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion
                           $<$<BOOL:${DIRWATCH_WARNINGS_AS_ERRORS}>:-Werror>)
endif()

if(DIRWATCH_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(DIRWATCH_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(DIRWATCH_INSTALL)
    include(CMakePackageConfigHelpers)
    install(TARGETS dirwatch EXPORT dirwatchTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(EXPORT dirwatchTargets NAMESPACE dirwatch:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/dirwatch)
    configure_package_config_file(cmake/dirwatchConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/dirwatchConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/dirwatch)
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/dirwatchConfigVersion.cmake
        COMPATIBILITY SameMinorVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/dirwatchConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/dirwatchConfigVersion.cmake
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/dirwatch)
endif()
