tspp_add_library(tsoptions SOURCES any.cpp commandlineoption.cpp commandlineparser.cpp declarations.gen.cpp diagnostics.cpp
                 errors.cpp namemap.cpp options.gen.cpp parsedcommandline.cpp parsinghelpers.cpp showconfig.cpp
                 tsconfigparsing.cpp
                 DEPS tspp_parser tspp_vfs tspp_ast tspp_core tspp_gostd)
