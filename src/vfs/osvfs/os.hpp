#pragma once

// Port of tsc/internal/vfs/osvfs/os.go: the OS file system. Linux only, as tspp is.

#include "vfs/vfs.hpp"

namespace tspp::vfs::osvfs {

// The process-wide OS file system (Go osvfs.FS()).
FS& fs();

}  // namespace tspp::vfs::osvfs
