#include "modulespecifiers/internal.hpp"

#include <gtest/gtest.h>

namespace tspp::modulespecifiers {
namespace {

using namespace tspath;
using Ending = ModuleSpecifierEnding;

struct TestHost final : ModuleSpecifierGenerationHost {
  symlinks::KnownSymlinks links{caseSensitive};
  mutable std::vector<RootedFilePath> probes;
  RootedDirectoryPath baseDirectory() const override { return RootedDirectoryPath("/wrong"); }
  RootedDirectoryPath commonSourceDirectory() override { return baseDirectory(); }
  CaseSensitivity caseSensitivity() const override { return caseSensitive; }
  const symlinks::KnownSymlinks& getSymlinkCache() override { return links; }
  RootedDirectoryPath getGlobalTypingsCacheLocation() const override { return {}; }
  RootedFilePath getSourceOfProjectReferenceIfOutputIncluded(const RootedFilePath& name,
                                                             const PathKey&) const override {
    return name;
  }
  tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromSource(const PathKey&) const override {
    return nullptr;
  }
  std::span<const RootedFilePath> getRedirectTargets(const PathKey&) const override { return {}; }
  bool fileExists(const RootedFilePath& path) const override {
    probes.push_back(path);
    return path.asString() == "/project/src/lib.ts";
  }
  RootedDirectoryPath getNearestAncestorDirectoryWithPackageJson(const RootedDirectoryPath&) const override {
    return {};
  }
  packagejson::InfoCacheEntryPtr getPackageJsonInfo(const RootedFilePath&) const override { return {}; }
  core::ModuleKind getDefaultResolutionModeForFile(ast::SourceFile*) const override { return core::ModuleKind::None; }
  core::ModuleKind getModeForUsageLocation(ast::SourceFile*, ast::Node*) const override {
    return core::ModuleKind::None;
  }
  module::ResolvedModulePtr getResolvedModuleFromModuleSpecifier(ast::SourceFile*, ast::Node*) const override {
    return {};
  }
};

TEST(ModuleSpecifiers, GetNodeModulePathParts) {
  struct Case {
    const char* file;
    const char* root;
    const char* directory;
    const char* package;
    const char* relative;
    bool nested;
  };
  for (auto c :
       {Case{"/workspace/node_modules/pkg/lib/index.d.ts", "/workspace", "/workspace/node_modules/pkg", "pkg",
             "lib/index.d.ts", false},
        Case{"/node_modules/@scope/pkg/index.d.ts", "/", "/node_modules/@scope/pkg", "@scope/pkg", "index.d.ts", false},
        Case{"c:/node_modules/pkg/index.d.ts", "c:/", "c:/node_modules/pkg", "pkg", "index.d.ts", false},
        Case{"/workspace/node_modules/pkg/node_modules/@scope/dep/index.d.ts", "/workspace",
             "/workspace/node_modules/pkg/node_modules/@scope/dep", "@scope/dep", "index.d.ts", true}}) {
    SCOPED_TRACE(c.file);
    auto parts = getNodeModulePathParts(RootedFilePath(c.file));
    ASSERT_TRUE(parts);
    EXPECT_EQ(parts->topLevelNodeModulesSearchRoot.asString(), c.root);
    EXPECT_EQ(parts->topLevelNodeModulesDirectory, RootedDirectoryPath(c.root).resolveDirectory("node_modules"));
    EXPECT_EQ(parts->packageRootDirectory.asString(), c.directory);
    EXPECT_EQ(parts->packageName, c.package);
    EXPECT_EQ(parts->packageRelativePath.asString(), c.relative);
    EXPECT_EQ(parts->hasNestedNodeModules, c.nested);
    EXPECT_FALSE(parts->isDirectNodeModulesFile);
  }
  EXPECT_FALSE(getNodeModulePathParts(RootedFilePath("/workspace/src/index.ts")));
  for (auto name : {"pkg", "@scope"}) {
    auto parts = getNodeModulePathParts(RootedDirectoryPath("/workspace/node_modules").resolveFile(name));
    ASSERT_TRUE(parts);
    EXPECT_TRUE(parts->isDirectNodeModulesFile);
    EXPECT_EQ(parts->packageName, name);
  }
}

TEST(ModuleSpecifiers, GetEachFileNameOfModule) {
  TestHost host;
  RootedFilePath importing("/project/src/main.ts");
  for (auto name : {"/project/lib/utils.ts", "/project/node_modules/.pnpm/file.ts"}) {
    for (bool prefer : {false, true}) {
      auto paths = getEachFileNameOfModule(importing, RootedFilePath(name), host, prefer);
      ASSERT_EQ(paths.size(), 1U);
      EXPECT_EQ(paths[0].fileName.asString(), name);
    }
  }
  host.links.processResolution(RootedFilePath("/project/symlink/index.ts"), RootedFilePath("/real/path/index.ts"));
  auto paths = getEachFileNameOfModule(importing, RootedFilePath("/real/path/file.ts"), host, true);
  ASSERT_EQ(paths.size(), 2U);
  EXPECT_EQ(paths.front().fileName.asString(), "/project/symlink/file.ts");
}

TEST(ModuleSpecifiers, ModuleSpecifierContainsNodeModules) {
  for (auto name : {"/project/node_modules/lodash/index.js", "/project/packages/node_modules/pkg/file.js"}) {
    EXPECT_TRUE(moduleSpecifierContainsNodeModules(ModuleSpecifier(name)));
  }
  for (auto name : {"/project/src/utils.ts", ""}) {
    EXPECT_FALSE(moduleSpecifierContainsNodeModules(ModuleSpecifier(name)));
  }
}

TEST(ModuleSpecifiers, IsPackageMainFilePreservesDirectoryIntent) {
  RootedDirectoryPath root("/project/node_modules/pkg");
  EXPECT_FALSE(isPackageMainFile(root.resolveFile("types.d.ts"), root, "./types/", "", caseSensitive));
  EXPECT_TRUE(isPackageMainFile(root.resolveFile("types/index.d.ts"), root, "./types/", "", caseSensitive));
  EXPECT_TRUE(isPackageMainFile(root.resolveFile("types.d.ts"), root, "./types", "", caseSensitive));
}

TEST(ModuleSpecifiers, ContainsIgnoredPath) {
  EXPECT_TRUE(containsIgnoredPath(RootedFilePath("/project/node_modules/.pnpm/file.ts")));
  EXPECT_FALSE(containsIgnoredPath(RootedFilePath("/project/src/file.ts")));
}

TEST(ModuleSpecifiers, TryGetRealFileNameForNonJSDeclarationFileName) {
  EXPECT_EQ(tryGetRealFileNameForNonJSDeclarationFileName("/project/foo.d.json.ts"), "/project/foo.json");
  EXPECT_EQ(tryGetRealFileNameForNonJSDeclarationFileName("/project/foo.module.d.css.ts"), "/project/foo.module.css");
  EXPECT_EQ(tryGetRealFileNameForNonJSDeclarationFileName("/project/foo.d.ts"), "");
}

TEST(ModuleSpecifiers, ProcessEndingChecksRootedFilePath) {
  TestHost host;
  EXPECT_EQ(processEnding(ModuleSpecifier("./lib/index.ts"), RootedFilePath("/project/src/lib/index.ts"),
                          {Ending::Minimal}, {}, host)
                .asString(),
            "./lib/index");
  EXPECT_NE(std::ranges::find(host.probes, RootedFilePath("/project/src/lib.ts")), host.probes.end());
}

TEST(ModuleSpecifiers, IsPathRelativeToParent) {
  for (auto p : {"..", "../sibling.ts"}) {
    EXPECT_TRUE(RelativePath(p).isParentRelative());
  }
  for (auto p : {"..foo.ts", "child/..foo.ts"}) {
    EXPECT_FALSE(RelativePath(p).isParentRelative());
  }
}

TEST(ModuleSpecifiers, TryGetModuleNameFromExportsOrImports) {
  TestHost host;
  packagejson::JSONValue target;
  target.type = packagejson::JSONValueType::String;
  target.value = std::string("./dist/internal/");
  RootedDirectoryPath root("/pkg");
  auto match = [&](std::string_view file, std::string_view key, MatchingMode mode, bool imports) {
    return tryGetModuleNameFromExportsOrImports({}, host, root.resolveFile(file), root, key, target, {}, mode, imports,
                                                false);
  };
  EXPECT_FALSE(match("dist/internal/file.ts", "#internal/", MatchingMode::Directory, true).empty());
  EXPECT_TRUE(match("dist/internal/file.ts", "#internal", MatchingMode::Exact, true).empty());
  target.value = std::string("./src/things/*/index.js");
  EXPECT_EQ(match("src/things/thing1/index.ts", "./src/things/*", MatchingMode::Pattern, false), "./src/things/thing1");
  EXPECT_TRUE(match("src/things/index.ts", "./src/things/*", MatchingMode::Pattern, false).empty());
}
}  // namespace
}  // namespace tspp::modulespecifiers
