tspp_add_library(testrunner SOURCES compiler_runner.cpp options.gen.cpp test_case_parser.cpp
                 DEPS tspp_testutil_tsbaseline tspp_testutil_harnessutil tspp_parser tspp_tsoptions tspp_vfs
                      tspp_gostd tspp_core)
