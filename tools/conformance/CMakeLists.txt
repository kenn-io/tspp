add_executable(tspp-conformance main.cpp)
target_link_libraries(tspp-conformance PRIVATE tspp_testrunner TBB::tbb tspp_warnings)
