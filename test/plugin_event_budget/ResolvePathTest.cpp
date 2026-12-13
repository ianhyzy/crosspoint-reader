#include <ArduinoJson.h>
#include <gtest/gtest.h>

#include "util/PluginHttp.h"

namespace {
std::string resolve(const char* json, const char* path) {
  JsonDocument doc;
  deserializeJson(doc, json);
  return pluginhttp::variantToString(pluginhttp::resolvePath(doc.as<JsonVariantConst>(), path));
}

constexpr char kBook[] = R"({"files":[{"format":"azw3","downloadUrl":"/f/1"},{"format":"epub","downloadUrl":"/f/2"},)"
                         R"({"format":"epub","downloadUrl":"/f/3"}]})";
}  // namespace

TEST(PluginResolvePath, MatchPicksFirstMatchingElement) {
  EXPECT_EQ(resolve(kBook, "files[format=epub].downloadUrl"), "/f/2");
  EXPECT_EQ(resolve(kBook, "files.0.downloadUrl"), "/f/1");
}

TEST(PluginResolvePath, MatchWithoutResultIsEmpty) {
  EXPECT_EQ(resolve(kBook, "files[format=pdf].downloadUrl"), "");
  EXPECT_EQ(resolve(kBook, "missing[format=epub].downloadUrl"), "");
  EXPECT_EQ(resolve(R"({"files":{"format":"epub"}})", "files[format=epub]"), "");
}

TEST(PluginResolvePath, MatchOnRootArrayAndNumbers) {
  EXPECT_EQ(resolve(R"([{"id":7,"name":"a"},{"id":8,"name":"b"}])", "[id=8].name"), "b");
}
