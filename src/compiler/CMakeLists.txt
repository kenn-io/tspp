tspp_add_library(compiler SOURCES checkerpool.cpp emitter.cpp fileInclude.cpp fileloader.cpp filesparser.cpp host.cpp includeprocessor.cpp
                 processingDiagnostic.cpp program.cpp projectreferencefilemapper.cpp projectreferenceparser.cpp
                 DEPS tspp_checker tspp_declarations tspp_tsoptions tspp_module tspp_binder tspp_parser tspp_outputpaths tspp_vfs tspp_ast
                      tspp_core TBB::tbb)
