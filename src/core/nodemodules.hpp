#pragma once

// Port of tsc/internal/core/nodemodules.go (the parts ported so far).

#include <string_view>

namespace tspp::core {

// require('module').builtinModules.filter(x => !x.match(/^(?:_|node:)/))
bool isUnprefixedNodeCoreModule(std::string_view moduleName);

// require('module').builtinModules.filter(x => x.startsWith('node:'))
bool isExclusivelyPrefixedNodeCoreModule(std::string_view moduleName);

}  // namespace tspp::core
