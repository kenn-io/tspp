add_executable(tspp-dump dump.cpp)
target_link_libraries(tspp-dump PRIVATE tspp_scanner TBB::tbb tspp_warnings)
