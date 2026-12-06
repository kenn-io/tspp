tspp_add_library(module SOURCES cache.cpp resolver.cpp types.cpp util.cpp
                 DEPS tspp_packagejson tspp_semver tspp_vfs tspp_ast tspp_tspath tspp_core)
