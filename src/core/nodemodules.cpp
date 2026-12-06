// Port of tsc/internal/core/nodemodules.go. Go keeps these as map[string]bool; sorted arrays answer the same
// membership questions.

#include "core/nodemodules.hpp"

#include <algorithm>
#include <array>

namespace tspp::core {

namespace {

constexpr std::array<std::string_view, 54> unprefixedNodeCoreModules = {
    "assert",
    "assert/strict",
    "async_hooks",
    "buffer",
    "child_process",
    "cluster",
    "console",
    "constants",
    "crypto",
    "dgram",
    "diagnostics_channel",
    "dns",
    "dns/promises",
    "domain",
    "events",
    "fs",
    "fs/promises",
    "http",
    "http2",
    "https",
    "inspector",
    "inspector/promises",
    "module",
    "net",
    "os",
    "path",
    "path/posix",
    "path/win32",
    "perf_hooks",
    "process",
    "punycode",
    "querystring",
    "readline",
    "readline/promises",
    "repl",
    "stream",
    "stream/consumers",
    "stream/promises",
    "stream/web",
    "string_decoder",
    "sys",
    "timers",
    "timers/promises",
    "tls",
    "trace_events",
    "tty",
    "url",
    "util",
    "util/types",
    "v8",
    "vm",
    "wasi",
    "worker_threads",
    "zlib",
};

constexpr std::array<std::string_view, 5> exclusivelyPrefixedNodeCoreModules = {
    "node:quic", "node:sea", "node:sqlite", "node:test", "node:test/reporters",
};

template <size_t N>
bool contains(const std::array<std::string_view, N>& sorted, std::string_view name) {
  return std::binary_search(sorted.begin(), sorted.end(), name);
}

}  // namespace

bool isUnprefixedNodeCoreModule(std::string_view moduleName) { return contains(unprefixedNodeCoreModules, moduleName); }

bool isExclusivelyPrefixedNodeCoreModule(std::string_view moduleName) {
  return contains(exclusivelyPrefixedNodeCoreModules, moduleName);
}

}  // namespace tspp::core
