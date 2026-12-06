tspp_add_library(ast SOURCES kind.gen.cpp ast.cpp ast.gen.cpp deepclone.cpp diagnostic.cpp parseoptions.cpp precedence.cpp utilities.cpp visitor.cpp
  DEPS tspp_core tspp_diagnostics)
