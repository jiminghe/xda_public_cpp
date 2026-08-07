# Set minimum required CMake version
cmake_minimum_required(VERSION 3.5)

# Set project name
project(mti_example)

# Set C++ standard to C++14
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Include ExternalProject module
include(ExternalProject)

# Define the external project for xspublic
ExternalProject_Add(
    xspublic
    PREFIX ${CMAKE_BINARY_DIR}/xspublic
    SOURCE_DIR ${CMAKE_SOURCE_DIR}/xspublic
    CONFIGURE_COMMAND ""  # No configure step
    BUILD_COMMAND env --unset=MAKEFLAGS make
    BUILD_IN_SOURCE 1  # Build in the source directory
    INSTALL_COMMAND ""  # No install step
)

add_custom_target(clean_all
    COMMAND make clean
    COMMAND cd ${CMAKE_SOURCE_DIR}/xspublic && make clean
)

# Specify additional locations of header files
include_directories(
    ${CMAKE_SOURCE_DIR}/xspublic
)

# Link directories for the libraries
link_directories(
    ${CMAKE_SOURCE_DIR}/xspublic/xscontroller
    ${CMAKE_SOURCE_DIR}/xspublic/xscommon
    ${CMAKE_SOURCE_DIR}/xspublic/xstypes
)

# Add the executables
add_executable(
    mti_example
    main.cpp
)

add_executable(
    config_measure_cycling_test
    config_measure_cycling_test.cpp
)

# Make sure both depend on the xspublic build
add_dependencies(mti_example xspublic)
add_dependencies(config_measure_cycling_test xspublic)

# Link the required libraries
foreach(target mti_example config_measure_cycling_test)
    target_link_libraries(
        ${target}
        xscontroller
        xscommon
        xstypes
        pthread
        dl
    )
endforeach()