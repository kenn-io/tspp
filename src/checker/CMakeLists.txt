tspp_add_library(checker SOURCES census.cpp checker_1.cpp checker_2.cpp checker_3.cpp checker_4.cpp checker_5.cpp checker_store.cpp flow.cpp grammarchecks.cpp inference.cpp
                 mapper.cpp prelude.cpp printer.cpp relater.cpp types.cpp utilities.cpp jsdoc.cpp jsx.cpp symbolaccessibility.cpp emitsupport.cpp emitresolver.cpp services.cpp
                 nodebuilder.cpp nodebuilderimpl_1.cpp nodebuilderimpl_2.cpp nodebuilderimpl_3.cpp nodebuilderimpl_4.cpp
                 nodebuilderimpl_5.cpp nodebuilderscopes.cpp nodecopy.cpp pseudotypenodebuilder.cpp symboltracker.cpp tagfilter.cpp
                 DEPS tspp_binder tspp_parser tspp_evaluator tspp_pseudochecker tspp_printer tspp_scanner tspp_ast tspp_diagnostics tspp_jsnum tspp_store tspp_stringutil
                      tspp_modulespecifiers tspp_module tspp_tsoptions tspp_tspath tspp_core)
