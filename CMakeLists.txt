cmake_minimum_required(VERSION 3.25)
project(nhttp VERSION 0.1.0 LANGUAGES CXX)
include(GNUInstallDirs)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
  message(FATAL_ERROR "nhttp needs GCC 16 or later, found ${CMAKE_CXX_COMPILER_VERSION}. "
                      "Select another compiler with -DCMAKE_CXX_COMPILER=g++-16")
endif()

find_package(CURL 7.85 REQUIRED)

# Header-only: linking to nhttp::nhttp sets the include path and the compiler flag, and links libcurl.
add_library(nhttp INTERFACE)
add_library(nhttp::nhttp ALIAS nhttp)
target_include_directories(nhttp INTERFACE $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
                                           $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
# -std is passed directly because older CMake versions do not know cxx_std_26 for GCC.
target_compile_options(nhttp INTERFACE -std=c++26)
target_link_libraries(nhttp INTERFACE CURL::libcurl)

# "cmake --install" puts the header and the files for find_package(nhttp) in place.
option(NHTTP_INSTALL "Install nhttp" ${PROJECT_IS_TOP_LEVEL})
if(NHTTP_INSTALL)
  include(CMakePackageConfigHelpers)
  set(NHTTP_CMAKE_DIR ${CMAKE_INSTALL_DATADIR}/cmake/nhttp)
  write_basic_package_version_file(nhttpConfigVersion.cmake COMPATIBILITY SameMinorVersion ARCH_INDEPENDENT)
  install(TARGETS nhttp EXPORT nhttp)
  install(EXPORT nhttp NAMESPACE nhttp:: FILE nhttpTargets.cmake DESTINATION ${NHTTP_CMAKE_DIR})
  install(FILES include/nhttp.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
  install(FILES cmake/nhttpConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/nhttpConfigVersion.cmake
          DESTINATION ${NHTTP_CMAKE_DIR})
endif()

option(NHTTP_BUILD_TESTS "Build the nhttp tests" ${PROJECT_IS_TOP_LEVEL})
if(NHTTP_BUILD_TESTS)
  enable_testing()

  # Uses an installed GoogleTest if there is one, and downloads it otherwise.
  include(FetchContent)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.tar.gz
    URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
    FIND_PACKAGE_ARGS NAMES GTest)
  set(INSTALL_GTEST OFF)
  set(BUILD_GMOCK OFF)
  FetchContent_MakeAvailable(googletest)
  include(GoogleTest)

  add_executable(nhttp_test tests/nhttp_test.cpp)
  target_link_libraries(nhttp_test PRIVATE nhttp::nhttp GTest::gtest)
  target_compile_options(nhttp_test PRIVATE -Wall -Wextra)
  gtest_discover_tests(nhttp_test)
endif()

# Developer targets: "format" rewrites the sources, "format-check" only fails if they need formatting.
if(PROJECT_IS_TOP_LEVEL)
  find_program(CLANG_FORMAT clang-format)
  if(CLANG_FORMAT)
    file(GLOB NHTTP_SOURCES CONFIGURE_DEPENDS include/*.hpp tests/*.cpp tests/find_package/*.cpp)
    add_custom_target(format COMMAND ${CLANG_FORMAT} -i ${NHTTP_SOURCES})
    add_custom_target(format-check COMMAND ${CLANG_FORMAT} --dry-run -Werror ${NHTTP_SOURCES})
  endif()
endif()
