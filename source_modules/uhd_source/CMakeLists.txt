cmake_minimum_required(VERSION 3.13)
set(CMAKE_CXX_STANDARD 17)
project(uhd_source)

set(SOURCES
        src/device.cpp
        src/main.cpp
        )

add_library(${PROJECT_NAME} SHARED ${SOURCES})
target_link_libraries(${PROJECT_NAME} PRIVATE sdrpp_core)
set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "")
set_property(GLOBAL APPEND PROPERTY SDRPP_MODULE_TARGETS ${PROJECT_NAME})

target_include_directories(${PROJECT_NAME} PRIVATE "src/")

if (MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /EHsc)
elseif (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(${PROJECT_NAME} PRIVATE -O3 -std=c++17 -Wno-unused-command-line-argument -undefined dynamic_lookup)
else ()
    target_compile_options(${PROJECT_NAME} PRIVATE -O3 -std=c++17)
endif ()

# Locate with -DUHD_ROOT=<install prefix> if not in a default location.
# UHD's config only provides UHD_INCLUDE_DIRS/UHD_LIBRARIES (no imported target)
# and does not add Boost headers, hence UHD_BOOST_INCLUDE_DIR.
if (TARGET UHD::uhd)
    # UHD built as part of SDR++ (SDRPP_BUILD_UHD, see cmake/uhd.cmake)
    target_link_libraries(${PROJECT_NAME} PRIVATE UHD::uhd)
else ()
    find_package(UHD REQUIRED)
    target_include_directories(${PROJECT_NAME} PRIVATE ${UHD_INCLUDE_DIRS} ${UHD_BOOST_INCLUDE_DIR})
    target_link_libraries(${PROJECT_NAME} PRIVATE ${UHD_LIBRARIES})
endif ()

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMENT "Copy $<TARGET_FILE_NAME:${PROJECT_NAME}> to $<TARGET_FILE_DIR:sdrpp>/modules"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${PROJECT_NAME}>" $<TARGET_FILE_DIR:sdrpp>/modules/$<TARGET_FILE_NAME:${PROJECT_NAME}>)

if (CMAKE_BUILD_TYPE STREQUAL "Debug" AND MSVC)
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMENT "Copy $<TARGET_FILE_NAME:${PROJECT_NAME}> to $<TARGET_FILE_DIR:sdrpp>/modules"
            COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE_DIR:${PROJECT_NAME}>/$<TARGET_FILE_BASE_NAME:${PROJECT_NAME}>.pdb" $<TARGET_FILE_DIR:sdrpp>/modules/$<TARGET_FILE_BASE_NAME:${PROJECT_NAME}>.pdb)
endif()

# Install directives
install(TARGETS ${PROJECT_NAME} DESTINATION lib/sdrpp/plugins)
