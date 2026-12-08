add_executable(tspp-dump dump.cpp astdump.cpp astdump.gen.cpp programdump.cpp)
target_include_directories(tspp-dump PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(tspp-dump PRIVATE tspp_driver tspp_astnav tspp_binder tspp_parser tspp_scanner TBB::tbb tspp_warnings)
