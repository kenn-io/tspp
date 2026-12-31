include(FetchContent)

set(FETCHCONTENT_QUIET ON)

FetchContent_Declare(tbb
  URL https://github.com/uxlfoundation/oneTBB/archive/refs/tags/v2023.2.0.tar.gz
  URL_HASH SHA256=80cb62e62defeee67ea1885a6f72d97ac81404f8fde9cded62fb51524808a30c
  SYSTEM)
set(TBB_TEST OFF CACHE BOOL "" FORCE)
set(TBB_EXAMPLES OFF CACHE BOOL "" FORCE)
set(TBB_STRICT OFF CACHE BOOL "" FORCE)
set(TBBMALLOC_BUILD OFF CACHE BOOL "" FORCE)
set(TBB_INSTALL OFF CACHE BOOL "" FORCE)
set(TBB_ENABLE_IPO OFF CACHE BOOL "" FORCE)
# The thread composability manager needs hwloc, and tspp runs a single TBB arena per process.
set(TCM_BUILD OFF CACHE BOOL "" FORCE)

string(TOUPPER "${CMAKE_BUILD_TYPE}" _tspp_build_type_uc)
set(_tspp_sanitizer_flags
  "${CMAKE_CXX_FLAGS} ${CMAKE_C_FLAGS} ${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_CXX_FLAGS_${_tspp_build_type_uc}} ${CMAKE_C_FLAGS_${_tspp_build_type_uc}} ${CMAKE_EXE_LINKER_FLAGS_${_tspp_build_type_uc}}")
set(TSPP_HAS_ASAN OFF)
if(_tspp_sanitizer_flags MATCHES "-fsanitize=([^ \t]*,)?address([, \t]|$)")
  set(TSPP_HAS_ASAN ON)
endif()

if(TSPP_HAS_ASAN)
  set(_tspp_default_allocator "system")
else()
  set(_tspp_default_allocator "mimalloc")
endif()
set(TSPP_ALLOCATOR "${_tspp_default_allocator}" CACHE STRING "Global allocator: mimalloc or system")
set_property(CACHE TSPP_ALLOCATOR PROPERTY STRINGS "mimalloc" "system")

set(_tspp_fetch_deps tbb unordered_dense googletest benchmark)
if(TSPP_ALLOCATOR STREQUAL "mimalloc" AND NOT TSPP_HAS_ASAN)
  FetchContent_Declare(mimalloc
    URL https://github.com/microsoft/mimalloc/releases/download/v3.6.1/mimalloc-v3.6.1-source.tar.gz
    URL_HASH SHA256=7321fbe8e3d2bb447cba127603c44450db0d8ef35e8240bb4a56a7455eba0a68
    SYSTEM)
  set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(MI_BUILD_OBJECT ON CACHE BOOL "" FORCE)
  set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(MI_OVERRIDE ON CACHE BOOL "" FORCE)
  # By default each thread keeps a 4 MiB page for every block size it uses between 64 and 512 KiB. With many threads
  # most of that space is never used, and Linux still backs it with huge pages. Allocate such blocks one by one.
  set(MI_EXTRA_CPPDEFS "MI_ENABLE_LARGE_PAGES=0" CACHE STRING "" FORCE)
  list(APPEND _tspp_fetch_deps mimalloc)
endif()

FetchContent_Declare(unordered_dense
  URL https://github.com/martinus/unordered_dense/archive/refs/tags/v5.3.2.tar.gz
  URL_HASH SHA256=b406f056813da38755b4ad3366b58a8a2a4d2fa6b4a0448722800e4a675fcd03
  SYSTEM)

FetchContent_Declare(googletest
  URL https://github.com/google/googletest/releases/download/v1.18.0/googletest-1.18.0.tar.gz
  URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
  SYSTEM)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)

FetchContent_Declare(benchmark
  URL https://github.com/google/benchmark/archive/refs/tags/v1.10.0.tar.gz
  URL_HASH SHA256=acc5c7c0fbed855c4aaa2d7c3c36fb82b0c15c28f4e151e3f679c2fc0aa404af
  SYSTEM)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(${_tspp_fetch_deps})
