# VOLK always builds a shared library (the optional static one is exported
# under a different target name), so force dynamic linkage for this port.
vcpkg_check_linkage(ONLY_DYNAMIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO gnuradio/volk
    REF "v${VERSION}"
    SHA512 16812c5416a129c6814feef66278a40699ca89b79755e97b08280c12006d0cbceeb8c21e15f55bfeedc13fdd71f76fc4f3ed8197992d4a14c7e724fbde8c2afb
    HEAD_REF main
    PATCHES
        # fmt >= 11 no longer provides fmt::format through <fmt/core.h>
        fix-fmt-format.patch
)

# VOLK generates its kernel dispatchers with Mako templates.
vcpkg_find_acquire_program(PYTHON3)
x_vcpkg_get_python_packages(
    PYTHON_EXECUTABLE "${PYTHON3}"
    PACKAGES mako
    OUT_PYTHON_VAR PYTHON3
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        "-DPYTHON_EXECUTABLE=${PYTHON3}"
        -DVOLK_CPU_FEATURES=ON
        -DENABLE_STATIC_LIBS=OFF
        -DENABLE_TESTING=OFF
        -DENABLE_PROFILING=OFF
        -DENABLE_MODTOOL=OFF
        -DENABLE_ORC=OFF
        # VOLK defaults to an absolute install name on macOS. Consumers would
        # then not get an rpath to the vcpkg lib directory.
        -DCMAKE_INSTALL_NAME_DIR=@rpath
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME volk CONFIG_PATH lib/cmake/volk)
vcpkg_fixup_pkgconfig()

vcpkg_copy_tools(TOOL_NAMES volk_profile volk-config-info AUTO_CLEAN)

file(REMOVE_RECURSE
    "${CURRENT_PACKAGES_DIR}/debug/include"
    "${CURRENT_PACKAGES_DIR}/debug/share"
)

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/COPYING")
