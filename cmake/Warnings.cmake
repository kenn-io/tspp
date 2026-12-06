add_library(tspp_warnings INTERFACE)
target_compile_options(tspp_warnings INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wimplicit-fallthrough
  $<$<BOOL:${TSPP_WERROR}>:-Werror>)
