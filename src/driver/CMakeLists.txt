tspp_add_library(driver SOURCES extendedconfigcache.cpp tsc.cpp DEPS tspp_tsoptions tspp_vfs)
add_executable(tspp main.cpp)
target_link_libraries(tspp PRIVATE tspp_driver tspp_warnings)
target_compile_definitions(tspp PRIVATE TSPP_TS_VERSION="${TSPP_TS_VERSION}" TSPP_TS_COMMIT="${TSPP_TS_COMMIT}")
