cmake_minimum_required(VERSION 3.28)
project(tspp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(TSPP_WERROR "Treat warnings as errors" ON)
# M4 step 0: count order-dependent checker events per file (src/checker/census.hpp). Off in every preset.
option(TSPP_CENSUS "Compile in the M4 census counters" OFF)
if(TSPP_CENSUS)
  add_compile_definitions(TSPP_CENSUS)
endif()

include(cmake/Pin.cmake)
include(cmake/Dependencies.cmake)
include(cmake/Warnings.cmake)

# tspp_add_library(<name> SOURCES ... [DEPS ...]) makes static library tspp_<name>.
function(tspp_add_library name)
  cmake_parse_arguments(ARG "" "" "SOURCES;DEPS" ${ARGN})
  add_library(tspp_${name} STATIC ${ARG_SOURCES})
  target_include_directories(tspp_${name} PUBLIC ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(tspp_${name} PUBLIC ${ARG_DEPS} PRIVATE tspp_warnings)
endfunction()

enable_testing()
include(GoogleTest)

# tspp_add_test(<name> SOURCES ... [DEPS ...]) makes a GoogleTest executable registered with CTest.
function(tspp_add_test name)
  cmake_parse_arguments(ARG "" "" "SOURCES;DEPS" ${ARGN})
  add_executable(${name} ${ARG_SOURCES})
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/tests)
  target_link_libraries(${name} PRIVATE ${ARG_DEPS} GTest::gtest_main tspp_warnings)
  gtest_discover_tests(${name} DISCOVERY_TIMEOUT 60)
endfunction()

add_subdirectory(src)
add_subdirectory(tests)
add_subdirectory(tools/dump)
add_subdirectory(tools/conformance)
add_subdirectory(bench/micro)
add_subdirectory(bench/store)
