tspp_add_library(declarations SOURCES diagnostics.cpp transform.cpp
                 DEPS tspp_checker tspp_scanner tspp_ast tspp_diagnostics tspp_core)
