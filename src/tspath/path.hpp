#pragma once

// Port of tsc/internal/tspath (path.go, extension.go, dynamic.go): the functions ported so far.

#include <cstdint>
#include <string>
#include <string_view>

namespace tspp::tspath {

// dynamic.go
inline constexpr std::string_view dynamicURIFileNamePrefix = "^/~ts-uri~/";

// path.go
inline constexpr char directorySeparator = '/';
bool isRootedDiskPath(std::string_view path);
bool hasTrailingDirectorySeparator(std::string_view path);
bool isVolumeCharacter(char ch);
int32_t getEncodedRootLength(std::string_view path);
int32_t getRootLength(std::string_view path);
std::string normalizeSlashes(std::string_view path);
std::string_view removeTrailingDirectorySeparator(std::string_view path);
std::string_view getBaseFileNameFromNormalized(std::string_view path);
bool pathIsRelative(std::string_view path);
bool isExternalModuleNameRelative(std::string_view moduleName);

// extension.go
inline constexpr std::string_view extensionTs = ".ts";
inline constexpr std::string_view extensionDts = ".d.ts";
inline constexpr std::string_view extensionDmts = ".d.mts";
inline constexpr std::string_view extensionDcts = ".d.cts";
bool isDeclarationFileName(std::string_view fileName);
std::string getDeclarationFileExtension(std::string_view fileName);

}  // namespace tspp::tspath
