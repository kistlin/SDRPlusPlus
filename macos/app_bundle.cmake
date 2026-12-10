# Creates ${CMAKE_BINARY_DIR}/SDR++.app with the sdrpp_app target (part of ALL).
#
# Included by the top-level CMakeLists.txt on macOS when USE_BUNDLE_DEFAULTS is
# ON, which makes SDR++ look for its modules and resources inside the bundle.
# Must be included after all modules have been added.

include_guard(GLOBAL)

file(STRINGS "${CMAKE_SOURCE_DIR}/core/src/version.h" _sdrpp_version_line REGEX "#define VERSION_STR")
string(REGEX MATCH "[0-9]+(\\.[0-9]+)*" SDRPP_VERSION "${_sdrpp_version_line}")

set(SDRPP_APP_BUNDLE "${CMAKE_BINARY_DIR}/SDR++.app")
set(SDRPP_APP_ICON "${CMAKE_SOURCE_DIR}/root/res/icons/sdrpp.macos.png" CACHE FILEPATH "Icon of the macOS app bundle (1024x1024 PNG)")
configure_file("${CMAKE_SOURCE_DIR}/macos/Info.plist.in" "${CMAKE_BINARY_DIR}/Info.plist" @ONLY)

get_property(_sdrpp_modules GLOBAL PROPERTY SDRPP_MODULE_TARGETS)
set(_sdrpp_module_files "")
foreach (_module IN LISTS _sdrpp_modules)
    list(APPEND _sdrpp_module_files "$<TARGET_FILE:${_module}>")
endforeach ()

set(_sdrpp_uhd_images "-")
set(_sdrpp_app_depends sdrpp ${_sdrpp_modules})
if (SDRPP_BUILD_UHD AND SDRPP_UHD_IMAGES)
    set(_sdrpp_uhd_images "${SDRPP_UHD_PREFIX}/share/uhd/images")
    list(APPEND _sdrpp_app_depends uhd_external)
endif ()

add_custom_target(sdrpp_app ALL
    COMMAND "${CMAKE_SOURCE_DIR}/macos/make_app_bundle.sh"
            "${SDRPP_APP_BUNDLE}"
            "${CMAKE_BINARY_DIR}/Info.plist"
            "${SDRPP_APP_ICON}"
            "${CMAKE_SOURCE_DIR}/root/res"
            "${_sdrpp_uhd_images}"
            "$<TARGET_FILE:sdrpp>"
            ${_sdrpp_module_files}
    COMMENT "Creating SDR++.app"
    VERBATIM
)
add_dependencies(sdrpp_app ${_sdrpp_app_depends})
