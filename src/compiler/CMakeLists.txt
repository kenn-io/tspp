tspp_add_library(compiler SOURCES fileInclude.cpp fileloader.cpp filesparser.cpp host.cpp includeprocessor.cpp
                 program.cpp projectreferencefilemapper.cpp projectreferenceparser.cpp
                 DEPS tspp_tsoptions tspp_module tspp_parser tspp_outputpaths tspp_vfs tspp_ast tspp_core TBB::tbb)
