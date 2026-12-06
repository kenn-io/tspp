add_executable(scanner_bench scanner_bench.cpp)
target_link_libraries(scanner_bench PRIVATE tspp_scanner benchmark::benchmark tspp_warnings)
target_compile_definitions(scanner_bench PRIVATE TSPP_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
