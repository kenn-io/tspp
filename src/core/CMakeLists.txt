tspp_add_library(core SOURCES core.cpp arena.cpp compileroptions.cpp nodemodules.cpp stack.cpp DEPS tspp_stringutil tspp_gostd mimalloc-static unordered_dense::unordered_dense)
target_compile_definitions(tspp_core PUBLIC TSPP_TS_VERSION="${TSPP_TS_VERSION}")
