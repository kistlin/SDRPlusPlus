# Builds UHD (USRP Hardware Driver) from git as part of the SDR++ build.
#
# Enabled with -DSDRPP_BUILD_UHD=ON. Provides the imported target UHD::uhd,
# which the usrp_source and uhd_source modules link against instead of
# looking for a system-wide UHD with find_package(UHD).
#
# Dependencies (Boost, libusb) come from vcpkg; enable the "uhd" feature of
# the vcpkg manifest (VCPKG_MANIFEST_FEATURES=uhd) for them to be installed.
# Python with Mako (code generation) and requests (uhd_images_downloader) is
# provided through a virtual environment inside the build directory.
#
# UHD is installed into ${CMAKE_BINARY_DIR}/uhd/install. With
# SDRPP_UHD_IMAGES set, the matching FPGA/firmware images are downloaded into
# its share/uhd/images directory, which is where libuhd looks by default.

include_guard(GLOBAL)
include(ExternalProject)

set(SDRPP_UHD_GIT_REPOSITORY "https://github.com/EttusResearch/uhd.git" CACHE STRING "Git repository UHD is built from")
set(SDRPP_UHD_GIT_TAG "v4.11.0.0" CACHE STRING "Git tag, branch or commit of UHD to build")
set(SDRPP_UHD_IMAGES "b2xx" CACHE STRING "Image types fetched with uhd_images_downloader after the UHD build (regex for its -t option, empty to skip)")
set(SDRPP_UHD_EXTRA_CMAKE_ARGS "" CACHE STRING "Additional CMake arguments for the UHD build, e.g. -DENABLE_X300=ON")

if (NOT VCPKG_TOOLCHAIN)
    message(FATAL_ERROR "SDRPP_BUILD_UHD requires the vcpkg toolchain (for Boost and libusb)")
endif ()
if (NOT APPLE)
    message(FATAL_ERROR "SDRPP_BUILD_UHD is currently only set up for macOS")
endif ()

set(SDRPP_UHD_PREFIX "${CMAKE_BINARY_DIR}/uhd/install")
set(_uhd_deps_prefix "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")

# --- Python environment with the modules needed by the UHD build ------------
find_package(Python3 3.7 REQUIRED COMPONENTS Interpreter)
set(_uhd_venv "${CMAKE_BINARY_DIR}/uhd/python-venv")
set(SDRPP_UHD_PYTHON "${_uhd_venv}/bin/python3")
set(_uhd_python_requirements "Mako==1.3.10" "requests==2.32.5")
if (NOT EXISTS "${SDRPP_UHD_PYTHON}")
    message(STATUS "UHD: creating Python virtual environment in ${_uhd_venv}")
    execute_process(COMMAND "${Python3_EXECUTABLE}" -m venv "${_uhd_venv}" COMMAND_ERROR_IS_FATAL ANY)
endif ()
execute_process(COMMAND "${SDRPP_UHD_PYTHON}" -c "import mako, requests"
                RESULT_VARIABLE _uhd_python_modules_missing OUTPUT_QUIET ERROR_QUIET)
if (_uhd_python_modules_missing)
    message(STATUS "UHD: installing ${_uhd_python_requirements} into the virtual environment")
    execute_process(COMMAND "${SDRPP_UHD_PYTHON}" -m pip install --disable-pip-version-check --quiet ${_uhd_python_requirements}
                    COMMAND_ERROR_IS_FATAL ANY)
endif ()

# --- libusb ------------------------------------------------------------------
# UHD's FindLIBUSB only picks up the bare library. The static vcpkg libusb also
# needs the macOS frameworks it uses, which are added to the linker flags.
find_library(_uhd_libusb NAMES usb-1.0 PATHS "${_uhd_deps_prefix}/lib" NO_DEFAULT_PATH REQUIRED)
set(_uhd_linker_flags "")
if (_uhd_libusb MATCHES "\\.a$")
    set(_uhd_linker_flags "-lobjc -framework IOKit -framework CoreFoundation -framework Security")
endif ()

# --- UHD ---------------------------------------------------------------------
set(_uhd_library "${SDRPP_UHD_PREFIX}/lib/${CMAKE_SHARED_LIBRARY_PREFIX}uhd${CMAKE_SHARED_LIBRARY_SUFFIX}")

ExternalProject_Add(uhd_external
    PREFIX "${CMAKE_BINARY_DIR}/uhd"
    GIT_REPOSITORY "${SDRPP_UHD_GIT_REPOSITORY}"
    GIT_TAG "${SDRPP_UHD_GIT_TAG}"
    GIT_SHALLOW TRUE
    GIT_SUBMODULES ""
    GIT_PROGRESS TRUE
    UPDATE_DISCONNECTED TRUE
    SOURCE_SUBDIR host
    CMAKE_ARGS
        -DCMAKE_BUILD_TYPE=Release
        "-DCMAKE_INSTALL_PREFIX=${SDRPP_UHD_PREFIX}"
        "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
        "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
        "-DCMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
        "-DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
        "-DCMAKE_OSX_SYSROOT=${CMAKE_OSX_SYSROOT}"
        # Resolve Boost and libusb from the same vcpkg tree as SDR++
        "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
        "-DVCPKG_TARGET_TRIPLET=${VCPKG_TARGET_TRIPLET}"
        "-DVCPKG_INSTALLED_DIR=${VCPKG_INSTALLED_DIR}"
        -DVCPKG_MANIFEST_MODE=OFF
        "-DPYTHON_EXECUTABLE=${SDRPP_UHD_PYTHON}"
        "-DLIBUSB_INCLUDE_DIRS=${_uhd_deps_prefix}/include/libusb-1.0"
        "-DLIBUSB_LIBRARIES=${_uhd_libusb}"
        "-DCMAKE_SHARED_LINKER_FLAGS=${_uhd_linker_flags}"
        "-DCMAKE_EXE_LINKER_FLAGS=${_uhd_linker_flags}"
        # Components
        -DENABLE_LIBUHD=ON
        -DENABLE_C_API=ON
        -DENABLE_UTILS=ON
        -DENABLE_PYTHON_API=OFF
        -DENABLE_PYMOD_UTILS=OFF
        -DENABLE_EXAMPLES=OFF
        -DENABLE_TESTS=OFF
        -DENABLE_MANUAL=OFF
        -DENABLE_DOXYGEN=OFF
        -DENABLE_MAN_PAGES=OFF
        # Devices: USB B2xx series (B200/B210/B200mini/B205mini) only
        -DENABLE_USB=ON
        -DENABLE_B200=ON
        -DENABLE_B100=OFF
        -DENABLE_USRP1=OFF
        -DENABLE_USRP2=OFF
        -DENABLE_X300=OFF
        -DENABLE_MPMD=OFF
        -DENABLE_OCTOCLOCK=OFF
        -DENABLE_DPDK=OFF
        ${SDRPP_UHD_EXTRA_CMAKE_ARGS}
    INSTALL_BYPRODUCTS "${_uhd_library}"
)

if (SDRPP_UHD_IMAGES)
    ExternalProject_Add_Step(uhd_external images
        COMMENT "Downloading UHD images matching '${SDRPP_UHD_IMAGES}'"
        COMMAND "${SDRPP_UHD_PYTHON}" "${SDRPP_UHD_PREFIX}/lib/uhd/utils/uhd_images_downloader.py"
                -t "${SDRPP_UHD_IMAGES}" -i "${SDRPP_UHD_PREFIX}/share/uhd/images"
        DEPENDEES install
        LOG TRUE
    )
endif ()

# The UHD headers include Boost headers
find_package(Boost REQUIRED CONFIG)

# Imported target used by the UHD based source modules. The include directory
# only gets populated by the UHD build, but must exist at configure time.
file(MAKE_DIRECTORY "${SDRPP_UHD_PREFIX}/include")
add_library(UHD::uhd SHARED IMPORTED GLOBAL)
set_target_properties(UHD::uhd PROPERTIES
    IMPORTED_LOCATION "${_uhd_library}"
    INTERFACE_INCLUDE_DIRECTORIES "${SDRPP_UHD_PREFIX}/include"
    INTERFACE_LINK_LIBRARIES Boost::headers
)
add_dependencies(UHD::uhd uhd_external)
