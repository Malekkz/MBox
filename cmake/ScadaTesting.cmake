# The unit test framework: GoogleTest (docs/decisions.md, D-10).
#
# It is built from source inside this build tree, never taken from the
# machine, so that it is compiled with the same sanitizer and architecture as
# the code under test.
#
# The archive is downloaded at configure time and checked against the hash
# below. To build without network access, unpack the same release somewhere
# and pass -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=<directory>.
#
# The download is scada_download's, with retries from the release URL, and
# FetchContent unpacks the downloaded file: a GitHub release asset can
# answer a single attempt with an expired redirect (HTTP 618), which
# failed whole CI jobs before any code built (D-206). The archive goes to
# <build>/_downloads, or to the directory the environment variable
# SCADA_DOWNLOAD_DIR names: CI caches that directory between runs (#247),
# and an archive already there with the hash is used without a download.

include(FetchContent)
include(ScadaDownload)

if(POLICY CMP0135)
  # Give extracted files the time of extraction, not the time in the archive.
  cmake_policy(SET CMP0135 NEW)
endif()

# The version comes from the dependency list, so that the licence report and
# the bill of materials cannot name another one. The hash below belongs to it.
scada_dependency_version(SCADA_GOOGLETEST_VERSION googletest)

set(scada_gtest_sha256
  65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c)
set(scada_download_dir "${CMAKE_BINARY_DIR}/_downloads")
if(NOT "$ENV{SCADA_DOWNLOAD_DIR}" STREQUAL "")
  set(scada_download_dir "$ENV{SCADA_DOWNLOAD_DIR}")
endif()
set(scada_gtest_archive
  "${scada_download_dir}/googletest-${SCADA_GOOGLETEST_VERSION}.tar.gz")
if(NOT FETCHCONTENT_SOURCE_DIR_GOOGLETEST)
  scada_download(
    URL "https://github.com/google/googletest/releases/download/v${SCADA_GOOGLETEST_VERSION}/googletest-${SCADA_GOOGLETEST_VERSION}.tar.gz"
    FILE "${scada_gtest_archive}"
    SHA256 ${scada_gtest_sha256})
endif()

FetchContent_Declare(googletest
  URL "${scada_gtest_archive}"
  URL_HASH SHA256=${scada_gtest_sha256})

set(BUILD_GMOCK OFF CACHE BOOL "GoogleMock is not used" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "Test code is not installed" FORCE)

FetchContent_MakeAvailable(googletest)

# Our warning policy is for our code. Treating the framework's headers as
# system headers keeps its macros from failing our -Werror build.
foreach(target IN ITEMS gtest gtest_main)
  get_target_property(scada_gtest_includes ${target}
    INTERFACE_INCLUDE_DIRECTORIES)
  set_target_properties(${target} PROPERTIES
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${scada_gtest_includes}")
endforeach()
