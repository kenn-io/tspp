# The M4a workload: a synthetic program driven through the serial reference, private stores and the shared store.
add_library(tspp_store_workload STATIC workload.cpp executors.cpp report.cpp)
target_include_directories(tspp_store_workload PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(tspp_store_workload PUBLIC tspp_store PRIVATE tspp_warnings)

add_executable(store-sim main.cpp)
target_link_libraries(store-sim PRIVATE tspp_store_workload tspp_warnings)
