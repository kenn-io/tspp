tspp_add_library(printer SOURCES emitcontext.cpp printer.cpp semicolon_writer.cpp textwriter.cpp utilities.cpp DEPS
                     tspp_scanner tspp_ast tspp_stringutil tspp_gostd tspp_core)
