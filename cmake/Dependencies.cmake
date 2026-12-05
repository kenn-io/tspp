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

FetchContent_Declare(mimalloc
  URL https://github.com/microsoft/mimalloc/archive/refs/tags/v3.6.1.tar.gz
  URL_HASH SHA256=2672e6a99d4579fb4bb32d9de0d63aa424ce600d31fbfaf06eb74d940d2e07a6
  SYSTEM)
set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(MI_BUILD_OBJECT OFF CACHE BOOL "" FORCE)
set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(MI_OVERRIDE OFF CACHE BOOL "" FORCE)

FetchContent_Declare(unordered_dense
  URL https://github.com/martinus/unordered_dense/archive/refs/tags/v5.3.2.tar.gz
  URL_HASH SHA256=b406f056813da38755b4ad3366b58a8a2a4d2fa6b4a0448722800e4a675fcd03
  SYSTEM)

FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.tar.gz
  URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
  SYSTEM)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)

FetchContent_Declare(benchmark
  URL https://github.com/google/benchmark/archive/refs/tags/v1.10.0.tar.gz
  URL_HASH SHA256=acc5c7c0fbed855c4aaa2d7c3c36fb82b0c15c28f4e151e3f679c2fc0aa404af
  SYSTEM)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(tbb mimalloc unordered_dense googletest benchmark)
