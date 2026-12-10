tspp_add_library(bundled SOURCES bundled.cpp libs.gen.cpp DEPS tspp_vfs tspp_tspath tspp_core)
# libs.gen.cpp embeds the lib files tsgo bundles, from the pinned ts-ref checkout (scripts/ts-ref.sh setup).
set(TSPP_BUNDLED_LIBS_DIR ${PROJECT_SOURCE_DIR}/ts-ref/tsc/internal/bundled/libs)
if(NOT EXISTS ${TSPP_BUNDLED_LIBS_DIR}/lib.d.ts)
  message(FATAL_ERROR "bundled libs not found in ${TSPP_BUNDLED_LIBS_DIR}; run scripts/ts-ref.sh setup")
endif()
set_source_files_properties(libs.gen.cpp PROPERTIES
  COMPILE_OPTIONS "--embed-dir=${TSPP_BUNDLED_LIBS_DIR};$<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-c23-extensions>;$<$<CXX_COMPILER_ID:GNU>:-Wno-c++26-extensions>"
  OBJECT_DEPENDS "${TSPP_BUNDLED_LIBS_DIR}/lib.d.ts")
