#include "catalog.hpp"
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

using namespace mk;
using namespace std;
namespace {
bool has(const Json &rows, const string &name) {
  for (const auto &v : rows)
    if (v.value("name", "") == name)
      return true;
  return false;
}
struct Temp {
  string path = "/tmp/makorin-catalog-XXXXXX";
  Temp() {
    if (!mkdtemp(path.data()))
      throw runtime_error("catalog temp directory");
  }
  ~Temp() {
    error_code ec;
    fs::remove_all(path, ec);
  }
};
} // namespace
void test_catalog() {
  Temp temp;
  fs::path root = temp.path;
  auto executable = root / "server";
  save(executable, "fixture");
  if (chmod(executable.c_str(), 0700))
    throw runtime_error("catalog fixture executable");
  Json config = {{"mcp",
                  {{"yunwiki",
                    {{"command", executable.string()},
                     {"env", {{"API_TOKEN", "secret-fixture-value"}}}}}}}};
  Json native =
      Json::array({{{"type", "function"},
                    {"function",
                     {{"name", "read"},
                      {"description", "Read files"},
                      {"parameters",
                       {{"properties", {{"path", {{"type", "string"}}}}}}}}}}});
  Json skills = Json::array({{{"name", "coding"}}});
  Json discovery = Json::array(
      {{{"name", "wiki-search"},
        {"description", "Search secret-fixture-value technical references"},
        {"inputSchema",
         {{"properties",
           {{"query",
             {{"type", "string"}, {"default", "secret-fixture-value"}}}}},
          {"required", Json::array({"query"})}}}}});
  auto rows = remember_schema(root, config, "yunwiki", discovery);
  if (rows.dump().find("secret-fixture-value") != string::npos ||
      rows[0]["args"].dump().find("default") != string::npos)
    throw runtime_error("Capability schema retained a secret or default");
  auto index = capability_index(root, config, native, skills, Json::object());
  if (!has(index, "read") || !has(index, "coding") ||
      !has(index, "wiki-search"))
    throw runtime_error("Capability inventory is incomplete");
  auto snapshot = read_file(root / "capabilities.json");
  auto scoped = capability_index(root, config, native, skills, Json::object(),
                                 "Inspect with git.");
  if (!has(scoped, "git") || has(scoped, "chmod") ||
      !has(scoped, "wiki-search") ||
      snapshot != read_file(root / "capabilities.json"))
    throw runtime_error(
        "Automatic lookup lost a named utility or replaced the full index");
  struct stat st{};
  if (stat((root / "capabilities.json").c_str(), &st) || (st.st_mode & 077))
    throw runtime_error("Capability index is not private");
  if (read_file(root / "capabilities.json").find("secret-fixture-value") !=
      string::npos)
    throw runtime_error("Capability index contains a configured secret");
  Json changed = config;
  changed["mcp"]["yunwiki"]["env"]["API_TOKEN"] = "another-secret";
  if (has(capability_index(root, changed, native, skills, Json::object()),
          "wiki-search"))
    throw runtime_error(
        "Capability cache survived changed server configuration");
  save(executable, "fixture changed", true);
  if (chmod(executable.c_str(), 0700))
    throw runtime_error("catalog fixture executable");
  if (has(capability_index(root, config, native, skills, Json::object()),
          "wiki-search"))
    throw runtime_error("Capability cache survived changed executable");
  // Corrupt cached schema files must yield a clean cache miss without throwing.
  remember_schema(root, config, "yunwiki", discovery);
  for (const auto &entry : fs::directory_iterator(root)) {
    if (entry.path().filename().string().starts_with("capability-schema-")) {
      auto cached = Json::parse(read_file(entry.path()));
      cached["version"] = "1";
      save(entry.path(), cached.dump(), true);
    }
  }
  if (has(capability_index(root, config, native, skills, Json::object()),
          "wiki-search"))
    throw runtime_error("Corrupt capability cache version was accepted");
  remember_schema(root, config, "yunwiki", discovery);
  for (const auto &entry : fs::directory_iterator(root)) {
    if (entry.path().filename().string().starts_with("capability-schema-")) {
      auto cached = Json::parse(read_file(entry.path()));
      cached["items"] = Json::array({Json{{"description", "missing name"}}});
      save(entry.path(), cached.dump(), true);
    }
  }
  if (has(capability_index(root, config, native, skills, Json::object()),
          "wiki-search"))
    throw runtime_error("Corrupt capability cache item was accepted");
  // Concise enum, items.type, and nested properties keys are preserved.
  Json rich_discovery = Json::array(
      {{{"name", "rich-tool"},
        {"description", "Rich schema test"},
        {"inputSchema",
         {{"properties",
           {{"mode",
             {{"type", "string"}, {"enum", Json::array({"fast", "deep"})}}},
            {"tags",
             {{"type", "array"}, {"items", {{"type", "string"}}}}},
            {"opts",
             {{"type", "object"},
              {"properties", {{"limit", {{"type", "integer"}}}}}}}}}}}}});
  auto rich_rows = remember_schema(root, config, "yunwiki", rich_discovery);
  const auto &props = rich_rows[0]["args"]["properties"];
  if (props["mode"]["enum"] != Json::array({"fast", "deep"}) ||
      props["tags"]["items"]["type"] != "string" ||
      props["opts"]["properties"]["limit"]["type"] != "integer")
    throw runtime_error("Capability schema lost enum, items.type, or nested keys");
}
