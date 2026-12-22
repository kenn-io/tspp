tspp_add_library(driver SOURCES extendedconfigcache.cpp output.cpp statistics.cpp tsc.cpp DEPS tspp_compiler tspp_bundled tspp_tsoptions tspp_vfs)
add_executable(tspp main.cpp)
target_link_libraries(tspp PRIVATE tspp_driver TBB::tbb tspp_warnings)
target_compile_definitions(tspp PRIVATE TSPP_TS_COMMIT="${TSPP_TS_COMMIT}")
