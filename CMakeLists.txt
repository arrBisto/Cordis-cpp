cmake_minimum_required(VERSION 3.20)

project(cordis-cpp
    VERSION 4.0.0
    DESCRIPTION "Standalone zero-dependency C++20 spatiotemporal plugin runtime"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(CORDIS_BUILD_TESTS "Build the Cordis-cpp unit test and benchmark suite" ON)
option(CORDIS_BUILD_SHARED "Build Cordis-cpp as a shared library instead of static" OFF)
option(CORDIS_INSTALL "Generate install and export targets" ON)

find_package(Threads REQUIRED)

set(CORDIS_HEADERS
    include/cordis/component.hpp
    include/cordis/context.hpp
    include/cordis/cordis.hpp
    include/cordis/events.hpp
    include/cordis/fiber.hpp
    include/cordis/service.hpp
    include/cordis/utils.hpp
)

set(CORDIS_SOURCES
    src/context.cpp
    src/events.cpp
    src/fiber.cpp
    src/service.cpp
)

if(CORDIS_BUILD_SHARED)
    add_library(cordis-cpp SHARED ${CORDIS_SOURCES} ${CORDIS_HEADERS})
else()
    add_library(cordis-cpp STATIC ${CORDIS_SOURCES} ${CORDIS_HEADERS})
endif()

add_library(cordis::cordis-cpp ALIAS cordis-cpp)

target_compile_features(cordis-cpp PUBLIC cxx_std_20)

target_include_directories(cordis-cpp
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_link_libraries(cordis-cpp PUBLIC Threads::Threads)

if(ANDROID)
    target_compile_options(cordis-cpp PRIVATE -fPIC $<$<NOT:$<BOOL:${CORDIS_BUILD_SHARED}>>:-fvisibility=hidden>)
    target_link_libraries(cordis-cpp PUBLIC log)
endif()

if(MSVC)
    target_compile_options(cordis-cpp PRIVATE
        /W4
        /permissive-
        /EHsc
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:RelWithDebInfo>:/O2 /Zi>
    )
else()
    target_compile_options(cordis-cpp PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wshadow
        $<$<CONFIG:Release>:-O3>
        $<$<CONFIG:RelWithDebInfo>:-O2 -g>
        $<$<CONFIG:Debug>:-O0 -g>
    )
endif()

set_target_properties(cordis-cpp PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    OUTPUT_NAME cordis-cpp
    PUBLIC_HEADER "${CORDIS_HEADERS}"
)

if(CORDIS_BUILD_TESTS AND NOT ANDROID)
    enable_testing()
    add_executable(cordis_tests tests/test_cordis.cpp)
    target_link_libraries(cordis_tests PRIVATE cordis::cordis-cpp)
    target_compile_features(cordis_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(cordis_tests PRIVATE
            /W4
            /permissive-
            /EHsc
            $<$<CONFIG:Release>:/O2>
        )
    else()
        target_compile_options(cordis_tests PRIVATE -Wall -Wextra -Wpedantic $<$<CONFIG:Release>:-O3>)
    endif()
    add_test(NAME cordis_tests COMMAND cordis_tests)
endif()

if(CORDIS_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    install(TARGETS cordis-cpp
        EXPORT cordis-cpp-targets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/cordis
    )

    install(EXPORT cordis-cpp-targets
        FILE cordis-cppTargets.cmake
        NAMESPACE cordis::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cordis-cpp
    )

    write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/cordis-cppConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
    )

    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/cordis-cppConfig.cmake"
        "include(CMakeFindDependencyMacro)\n"
        "find_dependency(Threads REQUIRED)\n"
        "include(\"\${CMAKE_CURRENT_LIST_DIR}/cordis-cppTargets.cmake\")\n"
    )

    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/cordis-cppConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/cordis-cppConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cordis-cpp
    )
endif()
