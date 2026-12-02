cmake_minimum_required(VERSION 3.24)
project(oesx_pricer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# databento-cpp (pin GIT_TAG to a release for reproducible builds)
include(FetchContent)
FetchContent_Declare(
  databento
  GIT_REPOSITORY https://github.com/databento/databento-cpp
  GIT_TAG        HEAD
)
FetchContent_MakeAvailable(databento)

# KX C API: place k.h and your platform's c.o (e.g. l64/c.o) in ./kx
set(KX_DIR ${CMAKE_SOURCE_DIR}/kx)
if(NOT EXISTS ${KX_DIR}/k.h OR NOT EXISTS ${KX_DIR}/c.o)
  message(FATAL_ERROR "Missing kx/k.h or kx/c.o. Download them from https://github.com/KxSystems/kdb")
endif()

add_executable(oesx_pricer main.cpp ${KX_DIR}/c.o)
target_include_directories(oesx_pricer PRIVATE ${KX_DIR})
target_link_libraries(oesx_pricer PRIVATE databento::databento pthread)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(oesx_pricer PRIVATE -Wall -Wextra)
endif()
