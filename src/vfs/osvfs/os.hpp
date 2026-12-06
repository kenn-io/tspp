#pragma once

// Port of tsc/internal/vfs/osvfs/os.go: the OS file system. Linux only, as tspp is.

#include <string_view>

#include "vfs/vfs.hpp"

namespace tspp::vfs::osvfs {

// The process-wide OS file system (Go osvfs.FS()).
FS& fs();

// Go nativepath.IsNetworkPath: UNC, Win32 device and NT object paths, which tsgo never accesses on any platform.
bool isNetworkPath(std::string_view path);

}  // namespace tspp::vfs::osvfs
