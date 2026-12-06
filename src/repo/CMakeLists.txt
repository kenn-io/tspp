tspp_add_library(repo SOURCES repo.cpp)
target_compile_definitions(tspp_repo PRIVATE TSPP_TS_REF_ROOT="${PROJECT_SOURCE_DIR}/ts-ref/tsc")
