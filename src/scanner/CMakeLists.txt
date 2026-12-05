tspp_add_library(scanner SOURCES scanner.cpp regexp.cpp utilities.cpp unicodeproperties.gen.cpp
  DEPS tspp_ast tspp_diagnostics tspp_jsnum tspp_stringutil tspp_core tspp_gostd)
