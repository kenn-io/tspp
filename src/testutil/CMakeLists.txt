tspp_add_library(testutil_baseline SOURCES baseline/baseline.cpp DEPS tspp_repo tspp_core)
tspp_add_library(testutil_harnessutil SOURCES harnessutil/harnessutil.cpp
                 DEPS tspp_ls tspp_compiler tspp_bundled tspp_parser tspp_tsoptions tspp_vfs tspp_repo tspp_gostd tspp_core)
tspp_add_library(testutil_tsbaseline SOURCES tsbaseline/error_baseline.cpp tsbaseline/util.cpp
                 DEPS tspp_testutil_harnessutil tspp_testutil_baseline tspp_diagnosticwriter tspp_gostd tspp_core)
