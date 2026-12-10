cmake_minimum_required(VERSION 3.13)
project(usrp_source)

file(GLOB SRC "src/*.cpp")

include(${SDRPP_MODULE_CMAKE})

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

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMENT "Copy $<TARGET_FILE_NAME:${PROJECT_NAME}> to $<TARGET_FILE_DIR:sdrpp>/modules"
            COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${PROJECT_NAME}>" $<TARGET_FILE_DIR:sdrpp>/modules/$<TARGET_FILE_NAME:${PROJECT_NAME}>)
endif ()

