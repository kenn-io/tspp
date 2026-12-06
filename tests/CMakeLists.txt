tspp_add_test(driver_test SOURCES driver/version_test.cpp)
target_compile_definitions(driver_test PRIVATE TSPP_BINARY="$<TARGET_FILE:tspp>"
  TSPP_TS_VERSION="${TSPP_TS_VERSION}" TSPP_TS_COMMIT="${TSPP_TS_COMMIT}")
add_dependencies(driver_test tspp)

tspp_add_test(core_test SOURCES core/core_test.cpp core/text_test.cpp core/flags_test.cpp core/spelling_test.cpp core/arena_test.cpp DEPS tspp_core)
tspp_add_test(gostd_test SOURCES gostd/utf8_test.cpp DEPS tspp_gostd)
tspp_add_test(stringutil_test SOURCES stringutil/util_test.cpp DEPS tspp_stringutil)
tspp_add_test(jsnum_test SOURCES jsnum/string_test.cpp jsnum/pseudobigint_test.cpp DEPS tspp_jsnum)
tspp_add_test(ast_test SOURCES ast/kind_test.cpp DEPS tspp_ast)
tspp_add_test(diagnostics_test SOURCES diagnostics/format_test.cpp DEPS tspp_diagnostics)
tspp_add_test(scanner_test SOURCES scanner/scanner_test.cpp DEPS tspp_scanner)
tspp_add_test(ast_factory_test SOURCES ast/factory_test.cpp ast/visitor_test.cpp DEPS tspp_ast)
tspp_add_test(parser_test SOURCES parser/parser_test.cpp DEPS tspp_parser)
