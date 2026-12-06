add_library(tspp_warnings INTERFACE)
target_compile_options(tspp_warnings INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wimplicit-fallthrough
  # Designated initializers leave unnamed fields at their defaults on purpose, as Go struct literals do.
  $<$<CXX_COMPILER_ID:Clang>:-Wno-missing-designated-field-initializers>
  $<$<CXX_COMPILER_ID:GNU>:-Wno-missing-field-initializers>
  $<$<BOOL:${TSPP_WERROR}>:-Werror>)
