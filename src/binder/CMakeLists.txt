tspp_add_library(binder SOURCES binder_1.cpp binder_2.cpp binder_3.cpp binder_4.cpp nameresolver.cpp
  DEPS tspp_parser tspp_scanner tspp_ast tspp_tspath tspp_diagnostics tspp_core)
