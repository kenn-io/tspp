tspp_add_library(vfs SOURCES internal/internal.cpp osvfs/os.cpp cachedvfs/cachedvfs.cpp vfsmatch/prefetch.cpp vfsmatch/vfsmatch.cpp
                 vfstest/vfstest.cpp
                 DEPS tspp_tspath tspp_core tspp_gostd TBB::tbb)
