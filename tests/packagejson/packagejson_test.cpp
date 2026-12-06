#include "packagejson/packagejson.hpp"

#include <gtest/gtest.h>

namespace tspp::packagejson {
namespace {

TEST(PackageJsonTest, FieldsKeepWhatTheJSONHad) {
  Fields fields;
  ASSERT_TRUE(parse(R"({"name": "pkg", "main": 5, "types": null, "type": "module",
                        "dependencies": {"a": "1", "a": "2"}, "peerDependencies": {"b": "1"}})",
                    fields));
  EXPECT_EQ(fields.name.value, "pkg");
  EXPECT_TRUE(fields.main.isPresent());
  EXPECT_FALSE(fields.main.isValid());
  EXPECT_EQ(fields.main.actualJSONType, "number");
  EXPECT_TRUE(fields.types.null);
  EXPECT_FALSE(fields.typings.isPresent());
  // A duplicate name inside a typed field makes the field invalid, without failing the whole file.
  EXPECT_TRUE(fields.dependencies.isPresent());
  EXPECT_FALSE(fields.dependencies.isValid());
  EXPECT_TRUE(fields.peerDependencies.isValid());
}

TEST(PackageJsonTest, InvalidJSONFails) {
  Fields fields;
  EXPECT_FALSE(parse("{\"name\": \"pkg\",}", fields));
  EXPECT_FALSE(parse("[]", fields));
  EXPECT_TRUE(parse("null", fields));
}

TEST(PackageJsonTest, ExportsObjectKinds) {
  Fields fields;
  ASSERT_TRUE(parse(R"({"exports": {".": "./a.js", "./b": "./b.js"}, "imports": {"#x": "./x.js"}})", fields));
  EXPECT_TRUE(fields.exports.isSubpaths());
  EXPECT_TRUE(fields.imports.isImports());
  ASSERT_TRUE(parse(R"({"exports": {"import": "./a.mjs", "require": "./a.cjs"}})", fields));
  EXPECT_TRUE(fields.exports.isConditions());
  ASSERT_TRUE(parse(R"({"exports": {".": "./a.js", "import": "./a.mjs"}})", fields));
  EXPECT_FALSE(fields.exports.isSubpaths());
  EXPECT_FALSE(fields.exports.isConditions());
}

TEST(PackageJsonTest, TypesVersionsMatchTheCompilerVersion) {
  PackageJson pkg;
  ASSERT_TRUE(parse(R"({"typesVersions": {"<4.0": {"*": ["old/*"]}, ">=4.0": {"*": ["ts4/*"], "x": 1}}})", pkg.fields));
  const VersionPaths& versionPaths = pkg.getVersionPaths(nullptr);
  ASSERT_TRUE(versionPaths.exists());
  EXPECT_EQ(versionPaths.version, ">=4.0");
  auto paths = versionPaths.getPaths();
  ASSERT_EQ(paths->size(), 1u);
  EXPECT_EQ(paths->valueAt("*")[0], "ts4/*");
}

}  // namespace
}  // namespace tspp::packagejson
