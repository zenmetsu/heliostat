cmake_minimum_required(VERSION 3.16)
project(heliostat LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PNG REQUIRED)
find_package(TIFF REQUIRED)
find_package(Threads REQUIRED)

# cfitsio has no CMake module of its own: try pkg-config, then a plain search
# (vcpkg and hand-built installs).
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
  pkg_check_modules(CFITSIO QUIET IMPORTED_TARGET cfitsio)
endif()
if(NOT CFITSIO_FOUND)
  find_path(CFITSIO_INCLUDE_DIR fitsio.h PATH_SUFFIXES cfitsio)
  find_library(CFITSIO_LIBRARY NAMES cfitsio)
  if(NOT CFITSIO_INCLUDE_DIR OR NOT CFITSIO_LIBRARY)
    message(FATAL_ERROR "cfitsio not found; install its development files (see README.md)")
  endif()
  add_library(PkgConfig::CFITSIO UNKNOWN IMPORTED)
  set_target_properties(PkgConfig::CFITSIO PROPERTIES
    IMPORTED_LOCATION "${CFITSIO_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${CFITSIO_INCLUDE_DIR}")
endif()

add_executable(heliostat main.cpp)
target_compile_features(heliostat PRIVATE cxx_std_20)
target_link_libraries(heliostat PRIVATE PNG::PNG TIFF::TIFF PkgConfig::CFITSIO Threads::Threads)
if(MSVC)
  target_compile_options(heliostat PRIVATE /W3 /permissive- /utf-8)
  target_compile_definitions(heliostat PRIVATE _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
  target_compile_options(heliostat PRIVATE -Wall -Wextra)
endif()

install(TARGETS heliostat RUNTIME DESTINATION bin)
