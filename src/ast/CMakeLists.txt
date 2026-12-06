tspp_add_library(ast SOURCES kind.gen.cpp ast.cpp ast.gen.cpp deepclone.cpp diagnostic.cpp flow.cpp parseoptions.cpp precedence.cpp symbol.cpp utilities.cpp visitor.cpp
  DEPS tspp_core tspp_tspath tspp_diagnostics)
