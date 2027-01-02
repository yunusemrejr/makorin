#include "inspect.hpp"
#include "actions.hpp"
#include "protected.hpp"
#include "state.hpp"
#include <algorithm>
#include <cctype>
#include <regex>
#include <set>
#include <stdexcept>

namespace mk {
namespace {
constexpr size_t max_files = 500, max_bytes = 4 * 1024 * 1024;
struct File {
  std::string path, text;
};
bool ident(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}
bool word_at(const std::string &s, size_t p, const std::string &w) {
  return s.compare(p, w.size(), w) == 0 && (p == 0 || !ident(s[p - 1])) &&
         (p + w.size() == s.size() || !ident(s[p + w.size()]));
}
bool source(const fs::path &p) {
  static const std::set<std::string> ext = {
      ".c",  ".cc", ".cpp", ".cxx", ".h",   ".hh", ".hpp", ".py",
      ".rs", ".js", ".ts",  ".tsx", ".jsx", ".go", ".java"};
  return ext.count(p.extension().string());
}
std::vector<std::string> paths(const fs::path &root, const Json &a) {
  std::vector<std::string> result;
  if (a.contains("paths")) {
    if (!a.at("paths").is_array() || a.at("paths").size() > max_files)
      throw std::invalid_argument("paths must be an array of at most 500 files");
    for (const auto &p : a.at("paths")) {
      if (!p.is_string())
        throw std::invalid_argument("paths entries must be strings");
      result.push_back(p.get<std::string>());
    }
  } else if (a.contains("path")) {
    if (!a.at("path").is_string())
      throw std::invalid_argument("path must be a string");
    result.push_back(a.at("path").get<std::string>());
  } else {
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::none, ec),
        end;
    if (ec)
      throw std::runtime_error("cannot inspect workspace");
    size_t visited = 0;
    for (; it != end; it.increment(ec)) {
      if (ec)
        throw std::runtime_error("cannot enumerate workspace");
      if (++visited > 20000)
        throw std::runtime_error(
            "workspace enumeration limit exceeded; supply paths");
      auto rel = it->path().lexically_relative(root);
      auto st = it->symlink_status(ec);
      if (ec)
        throw std::runtime_error("cannot inspect workspace path");
      auto name = it->path().filename().string();
      if (fs::is_symlink(st) || protected_path(rel) ||
          (fs::is_directory(st) &&
           (name == ".git" || name == "node_modules" || name == "build" ||
            name == "target"))) {
        it.disable_recursion_pending();
        continue;
      }
      if (fs::is_regular_file(st) && source(rel)) {
        if (result.size() == max_files)
          throw std::runtime_error(
              "workspace has too many source files; supply paths");
        result.push_back(rel.generic_string());
      }
    }
    if (ec)
      throw std::runtime_error("cannot enumerate workspace");
  }
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}
// An explicit selection must be fully readable. A workspace survey skips
// oversized, binary or hard-linked files and names them instead of failing.
std::vector<File> files(const fs::path &root, const Json &a, bool survey,
                        Json &skipped) {
  std::vector<File> result;
  size_t bytes = 0;
  for (auto &p : paths(root, a)) {
    std::string text;
    try {
      text = read_workspace_text(root, p);
    } catch (const std::runtime_error &) {
      if (!survey)
        throw;
      skipped.push_back(p);
      continue;
    }
    bytes += text.size();
    if (bytes > max_bytes)
      throw std::runtime_error(
          "inspection byte limit exceeded; supply fewer paths");
    result.push_back({p, std::move(text)});
  }
  return result;
}
std::string quote(const std::string &s) {
  std::string out = "'";
  for (char c : s) {
    if (c == '\'')
      out += "'\\''";
    else
      out += c;
  }
  return out + "'";
}
Json paged(const std::string &op, const Json &a, const Json &all,
           const char *method) {
  int offset = a.value("offset", 0), limit = a.value("limit", 50);
  if (offset < 0 || limit < 1 || limit > 200)
    throw std::runtime_error("invalid inspection offset or limit");
  Json page = Json::array();
  size_t i = static_cast<size_t>(offset);
  size_t bytes = 0;
  for (; i < all.size() && page.size() < static_cast<size_t>(limit); ++i) {
    auto size = dump(all[i]).size();
    if (size > 60000)
      throw std::runtime_error(
          "inspection result exceeds output limit; narrow the request");
    if (bytes + size > 60000)
      break;
    bytes += size;
    page.push_back(all[i]);
  }
  return {{"op", op},
          {"method", method},
          {"results", page},
          {"next_offset", i < all.size() ? Json(i) : Json(nullptr)},
          {"truncated", i < all.size()}};
}
} // namespace
Json inspect_code(const fs::path &root, const Json &a) {
  if (!a.is_object())
    throw std::invalid_argument("inspection arguments must be an object");
  if (!a.contains("op") || !a.at("op").is_string())
    throw std::invalid_argument("op must be a string");
  const auto op = a.at("op").get<std::string>();
  if (op == "ast" || op == "ast_calls" || op == "ast_transform") {
    if (!a.contains("path") || !a.at("path").is_string())
      throw std::invalid_argument("path must be a string");
    const auto p = a.at("path").get<std::string>();
    auto text = read_workspace_text(root, p);
    auto ext = fs::path(p).extension().string();
    if (ext != ".c" && ext != ".cc" && ext != ".cpp" && ext != ".cxx")
      throw std::runtime_error(
          "AST inspection supports C and C++ source files");
    std::string target = a.value("symbol", std::string());
    std::string filter_flag;
    if (op == "ast" && !target.empty() &&
        std::all_of(target.begin(), target.end(), ident))
      filter_flag = " -Xclang -ast-dump-filter=" + quote(target);
    auto r = shell(
        root,
        "clang -fsyntax-only -Xclang -ast-dump=json" + filter_flag + " -- " +
            quote(p),
        20);
    if (r.at("code") != 0)
      throw std::runtime_error("sandboxed clang failed: " +
                               r.at("stderr").get<std::string>());
    const auto stdout_str = r.at("stdout").get<std::string>();
    if (!filter_flag.empty() && trim(stdout_str).empty())
      return paged(op, a, Json::array(), "clang-ast");
    std::vector<Json> roots;
    if (!filter_flag.empty()) {
      std::istringstream stream(stdout_str);
      while (stream >> std::ws && !stream.eof()) {
        Json obj;
        try {
          stream >> obj;
        } catch (const std::exception &) {
          roots.clear();
          break;
        }
        if (!obj.is_object()) {
          roots.clear();
          break;
        }
        roots.push_back(std::move(obj));
      }
    } else {
      auto ast = Json::parse(stdout_str, nullptr, false);
      if (!ast.is_discarded())
        roots.push_back(std::move(ast));
    }
    if (roots.empty())
      throw std::runtime_error(
          "clang AST is invalid or exceeds sandbox output limit");
    Json found = Json::array();
    bool overflow = false;
    auto location = [&](const Json &loc, const std::string &name) -> size_t {
      if (!loc.is_object() || loc.contains("includedFrom") ||
          loc.contains("spellingLoc") || loc.contains("expansionLoc") ||
          !loc.contains("offset") || !loc["offset"].is_number_unsigned() ||
          !loc.contains("tokLen") || !loc["tokLen"].is_number_unsigned())
        return std::string::npos;
      if (loc.contains("file") && loc["file"].is_string() &&
          loc["file"].get<std::string>() != p &&
          loc["file"].get<std::string>() != "/work/" + p)
        return std::string::npos;
      size_t at = loc["offset"].get<size_t>();
      if (loc["tokLen"].get<size_t>() != name.size() || at > text.size() ||
          text.size() - at < name.size() ||
          text.compare(at, name.size(), name) != 0 || !word_at(text, at, name))
        return std::string::npos;
      return at;
    };
    std::string replacement = a.value("replacement", std::string());
    if (op == "ast_transform" &&
        (target.empty() || replacement.empty() || target.size() > 128 ||
         replacement.size() > 128 ||
         !std::all_of(target.begin(), target.end(), ident) ||
         !std::all_of(replacement.begin(), replacement.end(), ident) ||
         std::isdigit(static_cast<unsigned char>(replacement[0]))))
      throw std::runtime_error("invalid declaration rename identifiers");
    std::string declaration_id;
    std::vector<size_t> edits;
    int declarations = 0;
    auto str_field = [](const Json &obj, const char *key) -> std::string {
      auto it = obj.find(key);
      return it != obj.end() && it->is_string() ? it->get<std::string>()
                                                : std::string{};
    };
    auto collect = [&](auto &&self, const Json &node, int depth,
                       const std::string &caller) -> void {
      if (depth > 128 || !node.is_object()) {
        if (depth > 128)
          overflow = true;
        return;
      }
      auto kind = str_field(node, "kind");
      auto name = str_field(node, "name");
      std::string current = caller;
      if (kind == "FunctionDecl" && !name.empty() && node.contains("loc") &&
          location(node["loc"], name) != std::string::npos) {
        current = name;
        if (op == "ast_transform" && name == target) {
          ++declarations;
          declaration_id = str_field(node, "id");
          edits.push_back(location(node["loc"], name));
          if (node.contains("previousDecl") ||
              str_field(node, "storageClass") != "static")
            declarations++;
        }
      }
      if (op == "ast" && node.contains("kind") && node.contains("name") &&
          node.contains("loc") && (target.empty() || name == target) &&
          location(node["loc"], name) != std::string::npos)
        found.push_back(
            {{"kind", kind}, {"name", name}, {"location", node["loc"]}});
      if (op == "ast_calls" && kind == "CallExpr" && !current.empty() &&
          node.contains("inner") && node["inner"].is_array() &&
          !node["inner"].empty()) {
        // Only the callee expression, never references in argument expressions.
        auto callee = [&](auto &&find, const Json &n, int d) -> std::string {
          if (d > 32 || !n.is_object())
            return {};
          if (str_field(n, "kind") == "DeclRefExpr" &&
              n.contains("referencedDecl") && n["referencedDecl"].is_object() &&
              str_field(n["referencedDecl"], "kind") == "FunctionDecl")
            return str_field(n["referencedDecl"], "name");
          if (n.contains("inner") && n["inner"].is_array())
            for (const auto &child : n["inner"]) {
              auto v = find(find, child, d + 1);
              if (!v.empty())
                return v;
            }
          return {};
        };
        auto called = callee(callee, node["inner"][0], 0);
        if (!called.empty())
          found.push_back(
              {{"caller", current}, {"callee", called}, {"path", p}});
      }
      if (found.size() > 10000) {
        overflow = true;
        return;
      }
      if (node.contains("inner") && node["inner"].is_array())
        for (const auto &child : node["inner"])
          self(self, child, depth + 1, current);
    };
    for (const auto &ast : roots)
      collect(collect, ast, 0, {});
    if (overflow)
      throw std::runtime_error("AST inspection limit exceeded");
    if (op == "ast_transform") {
      if (declarations != 1 || declaration_id.empty())
        throw std::runtime_error(
            "rename requires exactly one non-redeclared static function");
      for (size_t pos = text.find(replacement); pos != std::string::npos;
           pos = text.find(replacement, pos + 1))
        if (word_at(text, pos, replacement))
          throw std::runtime_error(
              "replacement identifier already exists in file");
      auto refs = [&](auto &&self, const Json &node, int depth) -> void {
        if (depth > 128 || !node.is_object())
          return;
        if (str_field(node, "kind") == "DeclRefExpr" &&
            node.contains("referencedDecl") &&
            node["referencedDecl"].is_object() &&
            str_field(node["referencedDecl"], "id") == declaration_id) {
          if (!node.contains("range") || !node["range"].is_object() ||
              !node["range"].contains("begin"))
            throw std::runtime_error("reference lacks location");
          auto at = location(node["range"]["begin"], target);
          if (at == std::string::npos)
            throw std::runtime_error("reference cannot be safely rewritten");
          edits.push_back(at);
        }
        if (node.contains("inner") && node["inner"].is_array())
          for (const auto &child : node["inner"])
            self(self, child, depth + 1);
      };
      refs(refs, roots.front(), 0);
      std::sort(edits.begin(), edits.end());
      if (std::adjacent_find(edits.begin(), edits.end()) != edits.end())
        throw std::runtime_error("overlapping AST locations");
      for (size_t pos = text.find(target); pos != std::string::npos;
           pos = text.find(target, pos + 1))
        if (word_at(text, pos, target) &&
            !std::binary_search(edits.begin(), edits.end(), pos))
          throw std::runtime_error(
              "unresolved textual occurrence of declaration name");
      static const std::set<std::string> keywords = {"alignas",
                                                     "alignof",
                                                     "and",
                                                     "and_eq",
                                                     "asm",
                                                     "auto",
                                                     "bitand",
                                                     "bitor",
                                                     "bool",
                                                     "break",
                                                     "case",
                                                     "catch",
                                                     "char",
                                                     "char8_t",
                                                     "char16_t",
                                                     "char32_t",
                                                     "class",
                                                     "compl",
                                                     "concept",
                                                     "const",
                                                     "consteval",
                                                     "constexpr",
                                                     "constinit",
                                                     "const_cast",
                                                     "continue",
                                                     "co_await",
                                                     "co_return",
                                                     "co_yield",
                                                     "decltype",
                                                     "default",
                                                     "delete",
                                                     "do",
                                                     "double",
                                                     "dynamic_cast",
                                                     "else",
                                                     "enum",
                                                     "explicit",
                                                     "export",
                                                     "extern",
                                                     "false",
                                                     "float",
                                                     "for",
                                                     "friend",
                                                     "goto",
                                                     "if",
                                                     "inline",
                                                     "int",
                                                     "long",
                                                     "mutable",
                                                     "namespace",
                                                     "new",
                                                     "noexcept",
                                                     "not",
                                                     "not_eq",
                                                     "nullptr",
                                                     "operator",
                                                     "or",
                                                     "or_eq",
                                                     "private",
                                                     "protected",
                                                     "public",
                                                     "register",
                                                     "reinterpret_cast",
                                                     "requires",
                                                     "return",
                                                     "short",
                                                     "signed",
                                                     "sizeof",
                                                     "static",
                                                     "static_assert",
                                                     "static_cast",
                                                     "struct",
                                                     "switch",
                                                     "template",
                                                     "this",
                                                     "thread_local",
                                                     "throw",
                                                     "true",
                                                     "try",
                                                     "typedef",
                                                     "typeid",
                                                     "typename",
                                                     "union",
                                                     "unsigned",
                                                     "using",
                                                     "virtual",
                                                     "void",
                                                     "volatile",
                                                     "wchar_t",
                                                     "while",
                                                     "xor",
                                                     "xor_eq",
                                                     "_Alignas",
                                                     "_Alignof",
                                                     "_Atomic",
                                                     "_Bool",
                                                     "_Complex",
                                                     "_Generic",
                                                     "_Imaginary",
                                                     "_Noreturn",
                                                     "_Static_assert",
                                                     "_Thread_local",
                                                     "restrict"};
      if (keywords.count(replacement))
        throw std::runtime_error("replacement is a language keyword");
      auto after = text;
      for (auto it = edits.rbegin(); it != edits.rend(); ++it)
        after.replace(*it, target.size(), replacement);
      found.push_back({{"path", p},
                       {"before", text},
                       {"after", after},
                       {"whole_file", true},
                       {"expect_empty", false},
                       {"occurrences", edits.size()}});
    }
    return paged(op, a, found, "clang-ast");
  }
  const bool survey = !a.contains("paths") && !a.contains("path");
  Json skipped = Json::array();
  auto fs = files(root, a, survey, skipped);
  Json found = Json::array();
  if (op == "read")
    for (const auto &f : fs)
      found.push_back({{"path", f.path}, {"content", f.text}});
  else if (op == "compare") {
    if (fs.size() != 2)
      throw std::runtime_error("compare requires exactly two distinct paths");
    found.push_back({{"left", fs[0].path},
                     {"right", fs[1].path},
                     {"equal", fs[0].text == fs[1].text},
                     {"left_bytes", fs[0].text.size()},
                     {"right_bytes", fs[1].text.size()}});
  } else if (op == "duplicates") {
    std::map<std::string_view, std::string> first;
    for (const auto &file : fs) {
      auto [it, inserted] = first.emplace(file.text, file.path);
      if (!inserted)
        found.push_back({{"left", it->second},
                         {"right", file.path},
                         {"bytes", file.text.size()}});
    }
  } else if (op == "transform") {
    if (fs.size() != 1)
      throw std::runtime_error("transform requires one path");
    if (!a.contains("before") || !a.at("before").is_string() ||
        !a.contains("after") || !a.at("after").is_string())
      throw std::invalid_argument("before and after must be strings");
    auto before = a.at("before").get<std::string>(),
         after = a.at("after").get<std::string>();
    if (before.empty() || after.size() > 65536 || before.size() > 65536)
      throw std::runtime_error("invalid transformation size");
    auto p = fs[0].text.find(before);
    if (p == std::string::npos ||
        fs[0].text.find(before, p + 1) != std::string::npos)
      throw std::runtime_error("transformation must match exactly once");
    found.push_back(
        {{"path", fs[0].path}, {"before", before}, {"after", after}});
  } else if (op == "references" || op == "callers" || op == "impact" ||
             op == "callees" || op == "symbols" || op == "dependencies") {
    std::string symbol;
    if (op == "references" || op == "callers" || op == "impact") {
      if (!a.contains("symbol") || !a.at("symbol").is_string())
        throw std::invalid_argument("symbol must be a string");
      symbol = a.at("symbol").get<std::string>();
      if (symbol.empty() || symbol.size() > 128 ||
          !std::all_of(symbol.begin(), symbol.end(), ident))
        throw std::runtime_error("symbol must be an identifier");
    }
    auto match_definition = [](std::string_view line, std::string &name) -> bool {
      auto is_ws = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' ||
               c == '\f';
      };
      auto is_type_char = [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == ':' || c == '*' ||
               c == '&' || c == '<' || c == '>';
      };
      auto is_ident_char = [](unsigned char c) {
        return std::isalnum(c) || c == '_';
      };
      const size_t n = line.size();
      size_t i = 0;
      while (i < n && is_ws(static_cast<unsigned char>(line[i])))
        ++i;
      size_t token_count = 0, last_start = 0, last_end = 0;
      while (i < n) {
        const size_t start = i;
        while (i < n && is_type_char(static_cast<unsigned char>(line[i])))
          ++i;
        if (i == start)
          return false;
        last_start = start;
        last_end = i;
        ++token_count;
        while (i < n && is_ws(static_cast<unsigned char>(line[i])))
          ++i;
        if (i < n && line[i] == '(')
          break;
      }
      if (token_count < 2 || i >= n || line[i] != '(')
        return false;
      const auto last = line.substr(last_start, last_end - last_start);
      for (char c : last)
        if (!is_ident_char(static_cast<unsigned char>(c)))
          return false;
      ++i; // skip '('
      size_t close_paren = std::string_view::npos;
      while (i < n) {
        if (line[i] == ';')
          return false;
        if (line[i] == '{')
          break;
        if (line[i] == ')')
          close_paren = i;
        ++i;
      }
      if (i >= n || line[i] != '{' || close_paren == std::string_view::npos)
        return false;
      size_t p = close_paren + 1;
      while (p < i && is_ws(static_cast<unsigned char>(line[p])))
        ++p;
      if (p < i) {
        const auto tail = line.substr(p, i - p);
        if (!tail.starts_with("const") ||
            (tail.size() > 5 && !is_ws(static_cast<unsigned char>(tail[5]))))
          return false;
        p += 5;
        while (p < i && is_ws(static_cast<unsigned char>(line[p])))
          ++p;
        if (p != i)
          return false;
      }
      name = std::string(last);
      return true;
    };
    static const std::regex pydef(R"(^\s*(?:async\s+)?(?:def|class)\s+(\w+))");
    static const std::regex dep(
        R"(^\s*(?:#\s*include\s*[<\"][^>\"]+[>\"]|(?:import|from|use)\s+[^;]+))");
    static const std::regex call(R"(\b([A-Za-z_]\w*)\s*\()");
    for (const auto &f : fs) {
      size_t pos = 0;
      int line = 1;
      bool regex_skipped = false;
      auto record_regex_skip = [&]() {
        if (!regex_skipped) {
          regex_skipped = true;
          skipped.push_back(f.path + " (line exceeds regex limit)");
        }
      };
      while (pos < f.text.size()) {
        auto end = f.text.find('\n', pos);
        if (end == std::string::npos)
          end = f.text.size();
        if (end - pos > 16384) {
          if (!survey)
            throw std::runtime_error(
                "source line too long for lexical inspection");
          if (!regex_skipped)
            skipped.push_back(f.path); // minified or generated
          break;
        }
        auto text = f.text.substr(pos, end - pos);
        std::smatch m;
        std::string sym_name;
        bool match = false;
        constexpr size_t max_regex_line = 10000;
        const bool allow_regex = text.size() <= max_regex_line;
        if (op == "callees") {
          if (allow_regex) {
            for (std::sregex_iterator it(text.begin(), text.end(), call), end;
                 it != end; ++it) {
              Json row = {{"path", f.path},
                          {"line", line},
                          {"text", clipped(text, 500)},
                          {"name", (*it)[1].str()}};
              found.push_back(std::move(row));
              if (found.size() >= 10000)
                throw std::runtime_error("too many matches; narrow the paths");
            }
          } else {
            record_regex_skip();
          }
          pos = end + 1;
          ++line;
          continue;
        }
        if (op == "symbols") {
          if (match_definition(text, sym_name)) {
            match = true;
          } else if (!allow_regex) {
            record_regex_skip();
          } else if (std::regex_search(text, m, pydef)) {
            match = true;
            if (m.size() > 1)
              sym_name = m[1].str();
          }
        }
        else if (op == "dependencies") {
          if (!allow_regex)
            record_regex_skip();
          else
            match = std::regex_search(text, m, dep);
        }
        else
          for (size_t n = text.find(symbol); n != std::string::npos;
               n = text.find(symbol, n + 1))
            if (word_at(text, n, symbol) &&
                (op != "callers" ||
                 (n + symbol.size() < text.size() &&
                  text.find_first_not_of(" \t", n + symbol.size()) !=
                      std::string::npos &&
                  text[text.find_first_not_of(" \t", n + symbol.size())] ==
                      '('))) {
              match = true;
              break;
            }
        if (match) {
          Json row = {
              {"path", f.path}, {"line", line}, {"text", clipped(text, 500)}};
          if (op == "symbols" && !sym_name.empty())
            row["name"] = sym_name;
          found.push_back(std::move(row));
          if (found.size() >= 10000)
            throw std::runtime_error("too many matches; narrow the paths");
        }
        pos = end + 1;
        ++line;
      }
    }
  } else
    throw std::runtime_error("unknown inspection operation");
  auto result = paged(op, a, found,
                      op == "transform" ? "exact-text-preview" : "lexical");
  if (!skipped.empty()) {
    result["skipped_files"] = skipped.size();
    if (skipped.size() > 20)
      skipped.erase(skipped.begin() + 20, skipped.end());
    result["skipped"] = std::move(skipped);
  }
  return result;
}
} // namespace mk
