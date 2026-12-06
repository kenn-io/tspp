tspp_add_library(ast SOURCES kind.gen.cpp ast.cpp ast.gen.cpp diagnostic.cpp utilities.cpp
  DEPS tspp_core tspp_diagnostics)
