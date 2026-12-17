cmake_minimum_required(VERSION 3.16)
project(astro_mount_indi_driver VERSION 2.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(GNUInstallDirs)

# Install into /usr by default instead of /usr/local.  The driver must land in
# /usr/bin, where indiserver (and the standard indi_* drivers) live: KStars
# launches indiserver with a minimal GUI PATH that may omit /usr/local/bin, so a
# binary installed only there is visible in the KStars device list but cannot be
# started ("execlp: No such file or directory").
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Install prefix" FORCE)
endif()

# ============================================
# Dependencies
# ============================================

find_package(PkgConfig REQUIRED)

# INDI is discovered via pkg-config (libindi.pc) — this is how Debian/Ubuntu
# (INDI 1.x/2.x) ship it. The CMake package config (INDIConfig.cmake) is only
# provided by newer builds, so we prefer pkg-config and fall back to
# find_package(INDI) for those.
pkg_check_modules(INDI_PKG QUIET libindi)

if(INDI_PKG_FOUND)
    set(INDI_INCLUDE_DIRS ${INDI_PKG_INCLUDE_DIRS})
    set(INDI_LIBRARIES ${INDI_PKG_LIBRARIES})
    set(INDI_LIBRARY_DIRS ${INDI_PKG_LIBRARY_DIRS})
    # The drivers directory is not exposed by pkg-config; default to the
    # standard location and allow override with -DINDI_DATA_DIR=...
    set(INDI_DATA_DIR "/usr/share/indi" CACHE PATH "INDI drivers directory")
    message(STATUS "INDI found via pkg-config (${INDI_PKG_VERSION})")
else()
    find_package(INDI QUIET)
    if(NOT INDI_FOUND)
        message(FATAL_ERROR
            "INDI library not found.\n"
            "Install it, e.g.:  sudo apt install libindi-dev\n"
            "or point CMAKE_PREFIX_PATH at an INDI installation "
            "that provides libindi.pc / INDIConfig.cmake.")
    endif()
    # find_package(INDI) sets INDI_INCLUDE_DIRS/INDI_LIBRARIES/INDI_DATA_DIR;
    # INDI_LIBRARY_DIRS may be unset — leave it empty (system lib dirs are used).
    if(NOT DEFINED INDI_DATA_DIR)
        set(INDI_DATA_DIR "/usr/share/indi")
    endif()
endif()

find_package(gRPC REQUIRED)
find_package(Protobuf REQUIRED)

# Prefer the protoc executable discovered by find_package(Protobuf) so the
# generated sources always match the headers/runtime that CMake links against.
# Falling back to the bare `protoc` from PATH can silently use a different
# protobuf version, producing a ".pb.h built with an incompatible version"
# compile error after a system protobuf upgrade.
if(Protobuf_PROTOC_EXECUTABLE)
    set(INDI_PROTOC_EXECUTABLE ${Protobuf_PROTOC_EXECUTABLE})
elseif(PROTOBUF_PROTOC_EXECUTABLE)
    set(INDI_PROTOC_EXECUTABLE ${PROTOBUF_PROTOC_EXECUTABLE})
else()
    set(INDI_PROTOC_EXECUTABLE protoc)
endif()

# Resolve the full gRPC C++ link line (grpc++ pulls in grpc, gpr, upb, absl,
# re2, cares, z, ssl, crypto). The generated .grpc.pb.cc references symbols
# from libgrpc/libgpr directly, and modern linkers require those DSOs on the
# command line when the symbols come from a static archive.
pkg_check_modules(GRPCXX_PKG QUIET grpc++)

# libnova — runtime library (libnova-0.16) is usually already installed as a
# dependency of libindi; the dev headers may be missing on minimal systems.
# We look for the headers via pkg-config or a provided directory.
pkg_check_modules(LIBNOVA QUIET libnova)
if(NOT LIBNOVA_FOUND AND NOT DEFINED LIBNOVA_INCLUDE_DIR)
    set(LIBNOVA_INCLUDE_DIR "" CACHE PATH "libnova include directory (e.g. /usr/include)")
endif()
if(LIBNOVA_FOUND)
    set(LIBNOVA_INCLUDE_DIRS ${LIBNOVA_INCLUDE_DIRS})
endif()
if(LIBNOVA_INCLUDE_DIR)
    set(LIBNOVA_INCLUDE_DIRS ${LIBNOVA_INCLUDE_DIR})
endif()

# libnova runtime library (some distributions ship headers without a .pc file).
find_library(LIBNOVA_LIBRARY NAMES nova libnova)

# cfitsio — INDI's CCD header (indiccd.h) includes <fitsio.h>, so the CCD
# driver needs the development headers in addition to the runtime library.
pkg_check_modules(CFITSIO QUIET cfitsio)
if(NOT CFITSIO_FOUND)
    find_path(CFITSIO_INCLUDE_DIR NAMES fitsio.h)
    find_library(CFITSIO_LIBRARY NAMES cfitsio)
    if(NOT CFITSIO_INCLUDE_DIR OR NOT CFITSIO_LIBRARY)
        message(FATAL_ERROR
            "cfitsio development files not found.\n"
            "Install them, e.g.:  sudo apt install libcfitsio-dev")
    endif()
    set(CFITSIO_INCLUDE_DIRS ${CFITSIO_INCLUDE_DIR})
    set(CFITSIO_LIBRARIES ${CFITSIO_LIBRARY})
endif()

# SOFA (Standards of Fundamental Astronomy) — compiled from the sources bundled
# with the project (sofa/ directory). core/sidereal_time.h includes <sofa.h>,
# so the header must be on the include path and the routines linked in. This
# standalone driver build does not inherit the sofa_static target from the root
# CMakeLists.txt, so it is redefined here.
file(GLOB SOFA_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/../sofa/*.c)
add_library(sofa_static STATIC ${SOFA_SOURCES})
target_include_directories(sofa_static PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../sofa)

# The gRPC C++ plugin path — the imported target is the reliable way to locate
# it (some gRPC builds do not set the GRPC_CPP_PLUGIN variable).
get_target_property(GRPC_CPP_PLUGIN gRPC::grpc_cpp_plugin LOCATION)
if(NOT GRPC_CPP_PLUGIN)
    set(GRPC_CPP_PLUGIN "")
endif()

# ============================================
# Proto generation
# ============================================

set(PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../proto)
set(PROTO_BINARY_DIR ${CMAKE_CURRENT_BINARY_DIR}/proto)

file(MAKE_DIRECTORY ${PROTO_BINARY_DIR})

# Protos needed by the INDI drivers (mount + camera).
set(PROTO_FILES
    ${PROTO_DIR}/mount_controller.proto
    ${PROTO_DIR}/camera.proto
)

set(PROTO_SOURCES
    ${PROTO_BINARY_DIR}/mount_controller.pb.cc
    ${PROTO_BINARY_DIR}/mount_controller.grpc.pb.cc
    ${PROTO_BINARY_DIR}/camera.pb.cc
    ${PROTO_BINARY_DIR}/camera.grpc.pb.cc
)

foreach(_proto ${PROTO_FILES})
    get_filename_component(_name ${_proto} NAME_WE)
    add_custom_command(
        OUTPUT
            ${PROTO_BINARY_DIR}/${_name}.pb.cc
            ${PROTO_BINARY_DIR}/${_name}.grpc.pb.cc
        COMMAND ${INDI_PROTOC_EXECUTABLE}
            --proto_path=${PROTO_DIR}
            --cpp_out=${PROTO_BINARY_DIR}
            --grpc_out=${PROTO_BINARY_DIR}
            --plugin=protoc-gen-grpc=${GRPC_CPP_PLUGIN}
            ${_proto}
        # Depending on the protoc binary forces regeneration whenever protobuf is
        # upgraded, preventing stale generated sources from being compiled against
        # a newer runtime (the cross-version compile error).
        DEPENDS ${_proto} ${INDI_PROTOC_EXECUTABLE}
        COMMENT "Generating protobuf/gRPC sources from ${_proto}"
    )
endforeach()

# ============================================
# Library: MountGrpcClient (standalone, reusable)
# ============================================

add_library(mount_grpc_client STATIC
    MountGrpcClient.cpp
    ${PROTO_SOURCES}
)

target_include_directories(mount_grpc_client PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROTO_BINARY_DIR}
    ${PROTOBUF_INCLUDE_DIRS}
    ${GRPC_INCLUDE_DIRS}
)

target_link_libraries(mount_grpc_client PUBLIC
    ${PROTOBUF_LIBRARIES}
    ${GRPC_LIBRARIES}
    grpc++
    protobuf::libprotobuf
)

# ============================================
# Executable: INDI Driver
# ============================================

add_executable(astro_mount_indi_driver
    astro_mount_driver.cpp
    IndiPropertyMapper.cpp
)

add_library(camera_grpc_client STATIC
    CameraGrpcClient.cpp
    ${PROTO_BINARY_DIR}/camera.pb.cc
    ${PROTO_BINARY_DIR}/camera.grpc.pb.cc
)

target_include_directories(camera_grpc_client PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROTO_BINARY_DIR}
    ${PROTOBUF_INCLUDE_DIRS}
    ${GRPC_INCLUDE_DIRS}
)

target_link_libraries(camera_grpc_client PUBLIC
    ${PROTOBUF_LIBRARIES}
    ${GRPC_LIBRARIES}
    grpc++
    protobuf::libprotobuf
)

# INDI CCD driver exposing the CameraService over the INDI CCD interface.
add_executable(astro_mount_ccd
    astro_mount_ccd.cpp
)

target_link_directories(astro_mount_indi_driver PRIVATE
    ${INDI_LIBRARY_DIRS}
)

target_link_libraries(astro_mount_indi_driver
    mount_grpc_client
    indidriver
    ${INDI_LIBRARIES}
    ${LIBNOVA_LIBRARIES}
    ${LIBNOVA_LIBRARY}
    ${GRPCXX_PKG_LIBRARIES}
    sofa_static  # core/sidereal_time.h uses SOFA time-scale functions
    pthread
)

target_include_directories(astro_mount_indi_driver PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${INDI_INCLUDE_DIRS}
    ${LIBNOVA_INCLUDE_DIRS}
)

target_link_directories(astro_mount_ccd PRIVATE
    ${INDI_LIBRARY_DIRS}
)

target_link_libraries(astro_mount_ccd
    camera_grpc_client
    indidriver
    ${INDI_LIBRARIES}
    ${CFITSIO_LIBRARIES}
    ${GRPCXX_PKG_LIBRARIES}
    pthread
)

target_include_directories(astro_mount_ccd PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${INDI_INCLUDE_DIRS}
    ${CFITSIO_INCLUDE_DIRS}
)

# ============================================
# Unit tests for the INDI coordinate mapper
# ============================================

find_package(GTest QUIET)
if(GTest_FOUND)
    add_executable(test_indi_mapper
        test_indi_mapper.cpp
        IndiPropertyMapper.cpp
    )

    target_link_directories(test_indi_mapper PRIVATE
        ${INDI_LIBRARY_DIRS}
    )

    # NOTE: IndiPropertyMapper only uses header-only INDI enums and libnova,
    # so do NOT link 'indidriver' here — it defines its own main() and would
    # clash with GTest::gtest_main (the binary would run as an INDI driver
    # instead of the unit tests).
    target_link_libraries(test_indi_mapper
        mount_grpc_client
        ${LIBNOVA_LIBRARIES}
        ${LIBNOVA_LIBRARY}
        ${GRPCXX_PKG_LIBRARIES}
        sofa_static  # core/sidereal_time.h uses SOFA time-scale functions
        pthread
        GTest::gtest_main
    )

    target_include_directories(test_indi_mapper PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
        ${INDI_INCLUDE_DIRS}
        ${LIBNOVA_INCLUDE_DIRS}
    )

    add_test(NAME IndiMapperTest
        COMMAND test_indi_mapper)
endif()

# ============================================
# Install rules
# ============================================

# Main binary — must land in ${CMAKE_INSTALL_BINDIR} (= /usr/bin with the default
# prefix) so indiserver can exec it from the KStars GUI session.
install(TARGETS astro_mount_indi_driver astro_mount_ccd
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

# Driver metadata XML — kept alongside the standard INDI driver XML files.
install(FILES astro_mount_indi_driver.xml astro_mount_ccd.xml
    DESTINATION ${INDI_DATA_DIR}
)

# One-time registration of the <device> entry in the monolithic KStars driver
# list (/usr/share/indi/drivers.xml).  Runs at `cmake --install` time (as root)
# and is idempotent — it only inserts the block if it is missing.
set(INDI_REGISTER_SCRIPT ${CMAKE_CURRENT_BINARY_DIR}/register_driver.cmake)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/register_driver.cmake.in
               ${INDI_REGISTER_SCRIPT} @ONLY)
install(SCRIPT ${INDI_REGISTER_SCRIPT})
