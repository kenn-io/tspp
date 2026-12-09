tspp_add_library(ls SOURCES languageservice.cpp utilities.cpp format.cpp definition.cpp jsdoc.cpp hover.cpp
                 signaturehelp.cpp inlay_hints.cpp
                 DEPS tspp_compiler tspp_checker tspp_astnav tspp_printer tspp_scanner tspp_ast tspp_core)
