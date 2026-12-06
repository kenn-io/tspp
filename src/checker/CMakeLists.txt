tspp_add_library(checker SOURCES checker_1.cpp grammarchecks.cpp mapper.cpp types.cpp utilities.cpp
                 DEPS tspp_binder tspp_scanner tspp_ast tspp_diagnostics tspp_jsnum tspp_stringutil tspp_module
                      tspp_tsoptions tspp_tspath tspp_core)
