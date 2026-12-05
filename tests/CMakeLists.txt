tspp_add_test(driver_test SOURCES driver/version_test.cpp)
target_compile_definitions(driver_test PRIVATE TSPP_BINARY="$<TARGET_FILE:tspp>"
  TSPP_TS_VERSION="${TSPP_TS_VERSION}" TSPP_TS_COMMIT="${TSPP_TS_COMMIT}")
add_dependencies(driver_test tspp)

tspp_add_test(core_test SOURCES core/core_test.cpp core/text_test.cpp core/flags_test.cpp DEPS tspp_core)
tspp_add_test(gostd_test SOURCES gostd/utf8_test.cpp DEPS tspp_gostd)
tspp_add_test(stringutil_test SOURCES stringutil/util_test.cpp DEPS tspp_stringutil)
tspp_add_test(jsnum_test SOURCES jsnum/string_test.cpp jsnum/pseudobigint_test.cpp DEPS tspp_jsnum)
