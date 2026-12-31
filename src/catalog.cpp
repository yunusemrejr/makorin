#include "catalog.hpp"
#include "state.hpp"
#include <algorithm>
#include <fcntl.h>
#include <openssl/hmac.h>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace mk {
namespace {
using namespace std;
constexpr long long ttl_ms = 24LL * 60 * 60 * 1000;
string text(const Json &j, const char *key, size_t limit = 2048) {
  auto i = j.find(key);
  if (i == j.end() || !i->is_string())
    return {};
  return clipped(redact(i->get<string>()), limit);
}
string key_for(const fs::path &state) {
  private_dir(state);
  auto path = state / ".capability-key";
  if (!fs::exists(path)) {
    try {
      save(path, random_id(32));
    } catch (const system_error &e) {
      if (e.code().value() != EEXIST)
        throw;
    }
  }
  struct stat st{};
  if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) ||
      st.st_uid != getuid() || (st.st_mode & 077))
    throw runtime_error("Unsafe capability key");
  auto key = read_file(path, 64);
  if (key.size() != 64)
    throw runtime_error("Invalid capability key");
  return key;
}
string mac(const string &key, const string &input) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned length = 0;
  if (!HMAC(EVP_sha256(), key.data(), int(key.size()),
            reinterpret_cast<const unsigned char *>(input.data()), input.size(),
            digest, &length))
    throw runtime_error("Capability identity failed");
  constexpr char hex[] = "0123456789abcdef";
  string out;
  for (unsigned i = 0; i < length; ++i) {
    out += hex[digest[i] >> 4];
    out += hex[digest[i] & 15];
  }
  return out;
}
fs::path executable(const string &command) {
  if (command.empty())
    return {};
  auto runnable = [](const fs::path &path) {
    struct stat st{};
    return !stat(path.c_str(), &st) && S_ISREG(st.st_mode) &&
           access(path.c_str(), X_OK) == 0;
  };
  if (command.find('/') != string::npos)
    return runnable(command) ? fs::path(command) : fs::path{};
  string path = env("PATH");
  size_t start = 0;
  for (size_t n = 0; n < 128 && start <= path.size(); ++n) {
    auto end = path.find(':', start);
    string part =
        path.substr(start, end == string::npos ? string::npos : end - start);
    if (!part.empty()) {
      auto file = fs::path(part) / command;
      if (runnable(file))
        return file;
    }
    if (end == string::npos)
      break;
    start = end + 1;
  }
  return {};
}
string identity(const Json &entry) {
  string id = entry.dump();
  if (!entry.is_object())
    return id;
  auto path = executable(text(entry, "command"));
  struct stat st{};
  if (!path.empty() && !stat(path.c_str(), &st))
    id += "|" + path.string() + "|" + to_string(st.st_dev) + "|" +
          to_string(st.st_ino) + "|" + to_string(st.st_size) + "|" +
          to_string(st.st_mtim.tv_sec) + "|" + to_string(st.st_mtim.tv_nsec);
  else
    id += "|missing-executable";
  return id;
}
Json schema(const Json &source) {
  Json result = {{"type", "object"},
                 {"properties", Json::object()},
                 {"required", Json::array()}};
  if (!source.is_object())
    return result;
  if (source.contains("properties") && source["properties"].is_object()) {
    size_t count = 0;
    for (auto it = source["properties"].begin();
         it != source["properties"].end() && count++ < 128; ++it) {
      if (it.key().size() > 128 || !it.value().is_object())
        continue;
      Json prop = Json::object();
      for (auto k : {"type", "description"}) {
        auto v = text(it.value(), k, 512);
        if (!v.empty())
          prop[k] = v;
      }
      if (it.value().contains("enum") && it.value()["enum"].is_array()) {
        Json vals = Json::array();
        for (const auto &ev : it.value()["enum"]) {
          if (vals.size() >= 16)
            break;
          if (ev.is_string()) {
            auto s = clipped(redact(ev.get<string>()), 64);
            if (!s.empty())
              vals.push_back(std::move(s));
          } else if (ev.is_number() || ev.is_boolean())
            vals.push_back(ev);
        }
        if (!vals.empty())
          prop["enum"] = std::move(vals);
      }
      if (it.value().contains("items") && it.value()["items"].is_object()) {
        auto item_type = text(it.value()["items"], "type", 64);
        if (!item_type.empty())
          prop["items"] = {{"type", std::move(item_type)}};
      }
      if (it.value().contains("properties") &&
          it.value()["properties"].is_object()) {
        Json nested = Json::object();
        size_t ncount = 0;
        for (auto nit = it.value()["properties"].begin();
             nit != it.value()["properties"].end() && ncount++ < 32; ++nit) {
          if (nit.key().size() > 128 || !nit.value().is_object())
            continue;
          auto nkey = redact(nit.key());
          Json nprop = Json::object();
          auto ntype = text(nit.value(), "type", 64);
          if (!ntype.empty())
            nprop["type"] = std::move(ntype);
          nested[std::move(nkey)] = std::move(nprop);
        }
        if (!nested.empty())
          prop["properties"] = std::move(nested);
      }
      result["properties"][it.key()] = prop;
    }
  }
  if (source.contains("required") && source["required"].is_array())
    for (const auto &v : source["required"]) {
      if (result["required"].size() >= 128)
        break;
      if (v.is_string() && result["properties"].contains(v.get<string>()))
        result["required"].push_back(v);
    }
  return result;
}
void collect_secrets(const Json &value, vector<string> &secrets,
                     bool sensitive = false) {
  if (value.is_string() && sensitive) {
    auto secret = value.get<string>();
    if (secret.size() >= 4)
      secrets.push_back(secret);
  } else if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it) {
      string key = it.key();
      transform(key.begin(), key.end(), key.begin(),
                [](unsigned char c) { return char(tolower(c)); });
      bool hidden = sensitive || key == "env" ||
                    key.find("secret") != string::npos ||
                    key.find("token") != string::npos ||
                    key.find("password") != string::npos ||
                    key.find("credential") != string::npos ||
                    key.find("authorization") != string::npos ||
                    key.find("api_key") != string::npos;
      collect_secrets(it.value(), secrets, hidden);
    }
  } else if (value.is_array())
    for (const auto &v : value)
      collect_secrets(v, secrets, sensitive);
}
void remove_secrets(Json &value, const vector<string> &secrets) {
  if (value.is_string()) {
    auto s = value.get<string>();
    for (const auto &secret : secrets) {
      size_t pos = 0;
      while ((pos = s.find(secret, pos)) != string::npos) {
        s.replace(pos, secret.size(), "[redacted]");
        pos += 10;
      }
    }
    value = std::move(s);
  } else if (value.is_structured())
    for (auto &v : value)
      remove_secrets(v, secrets);
}
Json normalize(const Json &list, const string &kind,
               const string &server = {}) {
  Json rows = Json::array();
  if (!list.is_array())
    return rows;
  for (const auto &item : list) {
    if (rows.size() >= 1000)
      break;
    if (!item.is_object())
      continue;
    const Json *v = &item;
    if (item.contains("function") && item["function"].is_object())
      v = &item["function"];
    auto name = text(*v, "name", 160);
    if (name.empty())
      continue;
    string description = text(*v, "description");
    Json row = {{"name", name},
                {"description", description},
                {"tags", kind + " " + server},
                {"kind", kind},
                {"source", server.empty() ? kind : server},
                {"dependencies",
                 server.empty() ? Json::array() : Json::array({server})},
                {"limitations", ""},
                {"usefulness", description}};
    if (v->contains("parameters"))
      row["args"] = schema((*v)["parameters"]);
    else if (v->contains("inputSchema"))
      row["args"] = schema((*v)["inputSchema"]);
    rows.push_back(std::move(row));
  }
  return rows;
}
const Json *servers(const Json &config) {
  auto it = config.find("mcp");
  return it != config.end() && it->is_object() ? &*it : nullptr;
}
fs::path schema_path(const fs::path &state, const string &key,
                     const string &server) {
  return state / ("capability-schema-" + mac(key, server) + ".json");
}
Json read_cached(const fs::path &path) {
  try {
    struct stat st{};
    if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) ||
        st.st_uid != getuid() || (st.st_mode & 077))
      return {};
    return Json::parse(read_file(path, 4 * 1024 * 1024));
  } catch (const exception &) {
    return {};
  }
}
} // namespace

Json remember_schema(const fs::path &state, const Json &config,
                     const string &server, const Json &list) {
  auto configured = servers(config);
  if (!configured || !configured->contains(server) || !list.is_array())
    throw invalid_argument("Unknown server or invalid capability schema list");
  auto key = key_for(state);
  Json rows = normalize(list, "mcp", server);
  vector<string> secrets;
  collect_secrets(configured->at(server), secrets);
  remove_secrets(rows, secrets);
  Json saved = {{"version", 1},
                {"created_ms", now()},
                {"identity", mac(key, identity(configured->at(server)))},
                {"items", rows}};
  save(schema_path(state, key, server), saved.dump(), true);
  return rows;
}
Json capability_index(const fs::path &state, const Json &config,
                      const Json &native, const Json &skills,
                      const Json &signals, string_view task) {
  auto key = key_for(state);
  Json rows = normalize(native, "native");
  auto add = [&](const Json &list) {
    for (const auto &row : list)
      rows.push_back(row);
  };
  if (skills.is_array())
    for (const auto &skill : skills) {
      if (!skill.is_object())
        continue;
      auto name = text(skill, "name", 160);
      if (name.empty())
        continue;
      string description = text(skill, "description");
      if (description.empty())
        description = "Installed skill " + name;
      rows.push_back({{"name", name},
                      {"description", description},
                      {"tags", "skill procedure"},
                      {"kind", "skill"},
                      {"source", "installed"},
                      {"dependencies", Json::array()},
                      {"limitations", "Read the skill before use"},
                      {"usefulness", description}});
    }
  static const pair<const char *, const char *> known[] = {
      {"yuncontext", "Search workspace history"},
      {"yunusnotes", "Read owner preferences"},
      {"yunwiki", "Consult technical reference"},
      {"yunskills", "Find procedures"},
      {"yunpowers", "Find engineering examples"},
      {"yuncomponents", "Find reusable components"},
      {"yunuschrome", "Control browser sessions"}};
  if (auto configured = servers(config))
    for (auto it = configured->begin(); it != configured->end(); ++it) {
      auto entry = read_cached(schema_path(state, key, it.key()));
      auto stamp = entry.is_object() && entry.contains("created_ms") &&
                           entry["created_ms"].is_number_integer()
                       ? entry["created_ms"].get<long long>()
                       : 0;
      bool valid =
          stamp > 0 && stamp <= now() && now() - stamp <= ttl_ms &&
          entry.contains("version") && entry["version"].is_number_integer() &&
          entry["version"] == 1 && entry.contains("identity") &&
          entry["identity"].is_string() &&
          entry["identity"] == mac(key, identity(it.value())) &&
          entry.contains("items") && entry["items"].is_array();
      if (valid)
        for (const auto &item : entry["items"])
          if (!item.is_object() || !item.contains("name") ||
              !item["name"].is_string()) {
            valid = false;
            break;
          }
      if (valid)
        add(entry["items"]);
      else {
        string description = "Configured MCP server";
        for (auto &[name, summary] : known)
          if (it.key().find(name) != string::npos) {
            description = summary;
            break;
          }
        rows.push_back({{"name", it.key()},
                        {"description", description},
                        {"tags", "mcp yun tool"},
                        {"kind", "mcp"},
                        {"source", it.key()},
                        {"dependencies", Json::array({it.key()})},
                        {"limitations", "Schema not discovered or expired"},
                        {"usefulness", description}});
      }
    }
  // Index names only. Neither discovery nor ranking runs an installed utility.
  constexpr string_view valid = "0123456789abcdefghijklmnopqrstuvwxyz"
                                "ABCDEFGHIJKLMNOPQRSTUVWXYZ._+-";
  auto allowed = [&](string_view name) {
    return !name.empty() && name.size() <= 96 && name.front() != '.' &&
           name.front() != '-' &&
           name.find_first_not_of(valid) == string_view::npos;
  };
  // Automatic routing can resolve mentioned utilities directly. Keep the
  // complete inventory for explicit discovery and never overwrite it with
  // a prompt-dependent subset.
  set<string> candidates, names;
  if (!task.empty()) {
    for (size_t start = 0; candidates.size() < 128;) {
      start = task.find_first_of(valid, start);
      if (start == string_view::npos)
        break;
      auto end = task.find_first_not_of(valid, start);
      auto name = task.substr(start, end - start);
      while (name.ends_with('.'))
        name.remove_suffix(1);
      if (allowed(name))
        candidates.emplace(name);
      if (end == string_view::npos)
        break;
      start = end;
    }
  }
  set<fs::path> visited;
  istringstream search(env("PATH"));
  size_t scanned = 0;
  for (string part; getline(search, part, ':') && scanned < 32768;) {
    if (!fs::path(part).is_absolute())
      continue;
    error_code ec;
    auto dir = fs::canonical(part, ec);
    if (ec || !visited.insert(dir).second)
      continue;
    auto consider = [&](const string &name) {
      if (++scanned > 32768 || names.contains(name) || !allowed(name))
        return;
      auto file = dir / name;
      error_code failure;
      if (fs::is_regular_file(file, failure) && !access(file.c_str(), X_OK) &&
          redact(name) == name)
        names.insert(name);
    };
    if (!task.empty()) {
      for (const auto &name : candidates)
        consider(name);
    } else {
      for (fs::directory_iterator it(dir, ec), end;
           !ec && it != end && scanned < 32768; it.increment(ec))
        consider(it->path().filename().string());
    }
  }
  for (const auto &name : names)
    rows.push_back({{"name", name},
                    {"description", string("Installed local utility ") + name},
                    {"tags", "utility local executable"},
                    {"kind", "utility"},
                    {"source", "PATH"},
                    {"dependencies", Json::array({name})},
                    {"limitations", "Availability only; not executed"},
                    {"usefulness", "Local utility"}});
  for (auto &row : rows) {
    row["cost"] = nullptr;
    if (signals.is_object() && signals.contains(row["name"].get<string>())) {
      const auto &s = signals[row["name"].get<string>()];
      if (!s.is_object())
        continue;
      for (auto keyname : {"reliability", "cost"})
        if (s.contains(keyname) && s[keyname].is_number())
          row[keyname] = s[keyname];
    }
  }
  if (!task.empty())
    return rows;
  auto serialized = rows.dump();
  auto index = state / "capabilities.json";
  bool same = false;
  try {
    same = read_file(index, 16 * 1024 * 1024) == serialized;
  } catch (const exception &) {
  }
  if (!same)
    save(index, serialized, true);
  return rows;
}
} // namespace mk
