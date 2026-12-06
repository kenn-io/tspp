tspp_add_library(tsoptions SOURCES any.cpp commandlineoption.cpp commandlineparser.cpp declarations.gen.cpp diagnostics.cpp
                 enummaps.cpp
                 errors.cpp namemap.cpp options.gen.cpp parsedcommandline.cpp parsinghelpers.cpp showconfig.cpp
                 tsconfigparsing.cpp
                 DEPS tspp_module tspp_outputpaths tspp_parser tspp_vfs tspp_ast tspp_core tspp_gostd)
