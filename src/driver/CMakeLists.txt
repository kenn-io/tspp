add_executable(tspp main.cpp)
target_link_libraries(tspp PRIVATE tspp_warnings)
target_compile_definitions(tspp PRIVATE TSPP_TS_VERSION="${TSPP_TS_VERSION}" TSPP_TS_COMMIT="${TSPP_TS_COMMIT}")
