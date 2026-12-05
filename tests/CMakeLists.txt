tspp_add_test(driver_test SOURCES driver/version_test.cpp)
target_compile_definitions(driver_test PRIVATE TSPP_BINARY="$<TARGET_FILE:tspp>"
  TSPP_TS_VERSION="${TSPP_TS_VERSION}" TSPP_TS_COMMIT="${TSPP_TS_COMMIT}")
add_dependencies(driver_test tspp)
