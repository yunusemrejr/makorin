#include "quality.hpp"
#include "actions.hpp"
#include "guide.hpp"
#include "state.hpp"
#include <algorithm>
#include <cctype>
#include <regex>
#include <sstream>

namespace mk {
using namespace std;
namespace {
struct Pattern {
  string id, title, row;
  vector<string> examples;
};
string lower(string s) {
  for (char &c : s)
    c = tolower(static_cast<unsigned char>(c));
  return s;
}
bool has(const string &s, initializer_list<string_view> terms) {
  return any_of(terms.begin(), terms.end(),
                [&](auto term) { return s.find(term) != string::npos; });
}
const vector<Pattern> &patterns() {
  static const auto rules = [] {
    vector<Pattern> out;
    set<string> ids;
    for (auto source : {guide_markdown, harness_markdown, engineering_markdown,
                        delivery_markdown}) {
      istringstream in(source);
      string line;
      while (getline(in, line)) {
        if (!line.starts_with("| **") || line.substr(7, 3) != "** ")
          continue;
        auto id = line.substr(4, 3);
        auto a = line.find(" | ", 10);
        if (a == string::npos)
          throw runtime_error("Malformed guide entry " + id);
        auto b = line.find(" | ", a + 3);
        if (b == string::npos || !ids.insert(id).second)
          throw runtime_error("Malformed guide entry " + id);
        Pattern p{id, line.substr(10, a - 10), line, {}};
        string examples = lower(line.substr(a + 3, b - a - 3));
        for (size_t i = 0; i < examples.size();) {
          auto j = examples.find(" · ", i);
          p.examples.push_back(examples.substr(i, j - i));
          if (j == string::npos)
            break;
          i = j + 4;
        }
        out.push_back(std::move(p));
      }
    }
    for (char c : string("VWPDACTRHEQ"))
      for (int n = 1; n <= (c == 'H'   ? 30
                            : c == 'E' ? 62
                            : c == 'Q' ? 10
                                       : 50);
           ++n)
        if (!ids.contains(string(1, c) + to_string(100 + n).substr(1)))
          throw runtime_error("Incomplete built-in guide");
    return out;
  }();
  return rules;
}
bool interface_text(const string &s) {
  return has(s, {"<button",
                 "<html",
                 "<div",
                 "<h1",
                 "<form",
                 "<input",
                 "<label",
                 "<section",
                 "<a ",
                 "<main",
                 "<nav",
                 "aria-",
                 "classname=",
                 "linear-gradient(",
                 "backdrop-filter",
                 "border-radius:",
                 "@media ",
                 ".textcontent",
                 "innerhtml",
                 "onclick=",
                 "placeholder=",
                 "toast(",
                 "alert(",
                 "settext(",
                 "<text",
                 "<view",
                 "<body",
                 "<header",
                 "<footer",
                 "<dialog",
                 "<p>",
                 "<img "});
}
bool copy_task(const string &s) {
  return has(s, {"draft a memo",     "write a manual",   "write documentation",
                 "draft a letter",   "write a guide",    "customer email",
                 "write an article", "write a document", "write a presentation",
                 "copywriting",      "headline",         "microcopy",
                 "landing page",     "marketing copy",   "website copy",
                 "product copy",     "button label",     "error message",
                 "user-facing",      "customer-facing",  "tagline",
                 "slogan",           "newsletter",       "press release",
                 "write an email",   "draft an email",   "email copy",
                 "write copy",       "write a report",   "draft a report",
                 "write a proposal", "rewrite this",     "product description",
                 "call to action",   "write a blog",     "write a post",
                 "onboarding",       "sales pitch",      "metin yaz",
                 "slogan yaz",       "başlık yaz"});
}
bool ui_task(const string &s) {
  return has(s, {" ui ",
                 " ux ",
                 "ui/ux",
                 "website",
                 "web page",
                 "webpage",
                 "landing page",
                 "dashboard",
                 "user interface",
                 "user experience",
                 "frontend",
                 "front-end",
                 "wireframe",
                 "stylesheet",
                 " css ",
                 " html ",
                 "responsive layout",
                 "web design",
                 "app screen",
                 "design system",
                 "arayüz"});
}
bool code_task(const string &s) {
  return has(s,
             {"write code", "write a function", "implement a function",
              "code review", "review the code", "refactor ", "write a script",
              "generate code", "software engineering", "clean code",
              "dry principle", "solid principles", "design by contract",
              "codebase management", "write a test", "code snippet"});
}
bool tool_task(const string &s) {
  return has(s, {"yuncontext", "yunwiki", "yunskills", "yunpowers",
                 "yuncomponents", "yunusnotes", "yun tools", "yun-tools",
                 "subagent", "sub-agent", "harness awareness", "tool usage",
                 "use mcp", "use the tools", "delegate to"});
}
} // namespace
bool project_build(const string &request) {
  static const regex create(
      R"(\b(build|create|make|implement|develop|scaffold|redesign) (?:me )?(?:a |an |the |this |our |my )?(?:new |small |web |mobile |desktop |simple ){0,3}(app|application|website|dashboard|project|service|cli)\b)",
      regex::icase);
  return regex_search(request, create);
}

Json project_docs(const fs::path &root, Json &stamps) {
  Json docs = Json::object();
  for (auto path : {"README.md", "README.rst", "README", "CONTRIBUTING.md",
                    "docs/index.md", "docs/README.md"}) {
    auto stamp = workspace_stamp(root, path);
    stamps[path] = stamp;
    if (stamp == false)
      continue;
    try {
      if (stamp.is_null())
        throw runtime_error("Not a regular workspace document");
      auto text = trim(read_workspace_text(root, path));
      docs[path] = {{"excerpt", clipped(redact(text), 650)},
                    {"bytes", text.size()}};
    } catch (const exception &) {
      docs[path] = {{"unavailable", true}};
    }
  }
  return docs;
}
string guide_lookup(const string &query) {
  string out;
  const auto term = lower(trim(query));
  if (term.size() > 100)
    throw invalid_argument("Guide search is limited to 100 characters");
  for (auto &p : patterns()) {
    if (term == lower(p.id))
      return p.row;
    if (term.empty() || (term.size() == 1 && term[0] == tolower(p.id[0])) ||
        (term.size() >= 3 && lower(p.row).find(term) != string::npos))
      out += p.id + " " + p.title + "\n";
  }
  if (out.empty())
    throw invalid_argument("Use an ID, an area letter or words from a rule");
  return out;
}
string guide_advice(const string &request) {
  string s = " " + lower(request) + " ";
  string ids;
  const bool project = project_build(s);
  if (ui_task(s) || project)
    ids += " V01 A11 W01";
  if (copy_task(s))
    ids += " C03 T01";
  if (code_task(s) ||
      has(s, {"implement ", "fix ", "build ", "codebase", "test ", "debug "}))
    ids += " E01";
  if (project)
    ids += " Q01 Q03 Q04 Q05";
  if (tool_task(s))
    ids += " H01 H02";
  string out;
  istringstream in(ids);
  for (string id; in >> id;)
    out += "\n" + guide_lookup(id);
  return out;
}
ReviewMaterial review_material(const string &request, const string &path,
                               const string &output, bool workflow,
                               bool force) {
  string s = lower(output), file = lower(path), q = " " + lower(request) + " ";
  auto ext = fs::path(file).extension().string();
  static const set<string> web{".css",   ".scss", ".sass", ".less",  ".html",
                               ".htm",   ".vue",  ".jsx",  ".tsx",   ".svelte",
                               ".astro", ".hbs",  ".ejs",  ".twig",  ".liquid",
                               ".svg",   ".qml",  ".xaml", ".razor", ".jsp",
                               ".blade", ".erb"};
  static const set<string> prose{".md",  ".mdx",     ".rst", ".adoc", ".po",
                                 ".pot", ".strings", ".arb", ".tex",  ".rtf"};
  static const set<string> code{
      ".c",   ".cc",     ".cpp",   ".cxx", ".h",     ".hpp",   ".cs",
      ".go",  ".rs",     ".py",    ".rb",  ".java",  ".js",    ".mjs",
      ".cjs", ".ts",     ".kt",    ".kts", ".swift", ".dart",  ".php",
      ".lua", ".sh",     ".bash",  ".ps1", ".sql",   ".ex",    ".scala",
      ".zig", ".r",      ".yaml",  ".yml", ".toml",  ".cmake", ".json",
      ".xml", ".gradle", ".pl",    ".fs",  ".clj",   ".jl",    ".vue",
      ".tsx", ".jsx",    ".svelte"};
  bool inline_text = path.empty();
  bool project = project_build(q);
  bool engineering =
      code.contains(ext) ||
      has(file, {"makefile", "dockerfile", "cmakelists.txt"}) ||
      (inline_text &&
       (project || code_task(q) ||
        has(s, {"```python", "```cpp", "```js", "```ts", "```rust", "```go",
                "```java", "```bash", "```sql", "```c\n"})));
  bool ui =
      web.contains(ext) || interface_text(s) || (inline_text && ui_task(q)) ||
      has(file,
          {"/views/", "/screens/", "/components/", "/templates/", "/ui/"});
  // Check pasted session receipts in generated code without penalizing a
  // separate verification summary. A reviewer can justify a real example.
  static const regex receipt(R"(\breceipt [0-9a-f]{12}\b)");
  bool editorial =
      has(s, {"drafting note",
              "internal note:", "editor's note:", "todo: replace"});
  if (engineering && s.find("receipt ") != string::npos) {
    istringstream lines(s);
    bool fenced = inline_text && s.find("```") != string::npos;
    bool inside = false;
    for (string line; getline(lines, line);) {
      if (fenced && trim(line).starts_with("```")) {
        inside = !inside;
        continue;
      }
      if (fenced && !inside)
        continue;
      auto pos = line.find("receipt ");
      if (pos != string::npos &&
          has(line.substr(0, pos), {"//", "#", "/*", "--"}) &&
          regex_search(line, receipt)) {
        editorial = true;
        break;
      }
    }
  }
  bool copy = editorial || ui || prose.contains(ext) ||
              has(file, {"locales/", "i18n/", "translations/", "messages.",
                         "copy.", "strings.xml", "readme"}) ||
              ((inline_text || ext == ".txt") && copy_task(q)) ||
              has(s, {"lorem ipsum",          "unlock potential",
                      "cutting-edge",         "revolutionize",
                      "something went wrong", "smart insights",
                      "insert here",          "as an ai language model",
                      "fast. simple. smart.", "next-gen ",
                      "elevate your",         "unlock your",
                      "seamlessly",           "blazing fast",
                      "everything you need",  "game-changing",
                      "your success is ours", "subject: ",
                      "dear customer",        "\"label\":",
                      "\"title\":",           "\"placeholder\":",
                      "\"description\":"});
  ReviewMaterial material;
  if (ui)
    material.areas = "VWPDA";
  if (copy || (force && !engineering && !workflow && !tool_task(q)))
    material.areas += "CTR";
  if (engineering)
    material.areas += "E";
  if (workflow || engineering || (inline_text && tool_task(q)))
    material.areas += "H";
  if (material.areas.empty())
    return material;
  if (project || engineering || ui || copy || workflow)
    material.areas += "Q";

  // Literal matches are review candidates, never automatic bans. The same
  // phrase may be quoted in a manual or demonstrate an intentional exception.
  vector<pair<int, const Pattern *>> ranked;
  string compact;
  for (unsigned char c : s)
    if (!isspace(c))
      compact += c;
  for (auto &p : patterns()) {
    if (material.areas.find(p.id[0]) == string::npos)
      continue;

    int score = 0;
    if (p.id == "Q05" && ui &&
        has(compact, {"class=\"badge", "class=\"pill", "role=\"button\"",
                      "class='badge", "class='pill", "role='button'"}))
      score = 100;
    if (p.id == "Q07" && editorial)
      score = 100;
    if (p.id == "V21" &&
        has(s, {"linear-gradient", "radial-gradient", "bg-gradient"}))
      score = 100;
    if (p.id == "V23" && has(s, {"backdrop-filter", "backdrop-blur"}))
      score = 100;
    if (p.id == "V01" && has(compact, {"rounded-full", "border-radius:999",
                                       "border-radius:100px"}))
      score = 100;
    if (p.id == "W47" && has(compact, {"href=\"#\"", "href='#'", "href=\"\""}))
      score = 100;
    if (p.id == "A11" &&
        has(compact, {"outline:none", "outline:0", "outline-none"}))
      score = 100;
    if (p.id == "C03" && has(s, {"unlock your potential",
                                 "unlock the potential", "elevate your"}))
      score = 100;
    if (p.id == "T21" && has(s, {"[insert ", "lorem ipsum", "[your company]"}))
      score = 100;
    if (p.id[0] != 'E' && p.id[0] != 'H' && p.id[0] != 'Q')
      for (auto &example : p.examples)
        if (example.size() >= 7 && s.find(example) != string::npos)
          score = 100;
    if (score == 100)
      material.candidates.insert(p.id);
    istringstream title(lower(p.title));
    for (string word; title >> word;)
      if (word.size() > 3 &&
          (s.find(word) != string::npos || q.find(word) != string::npos))
        score += 3;
    if (score)
      ranked.emplace_back(score, &p);
  }
  stable_sort(ranked.begin(), ranked.end(),
              [](auto &a, auto &b) { return a.first > b.first; });
  for (auto &[score, p] : ranked)
    if (material.guidance.size() < 2800 || score >= 100)
      material.guidance += p->row + "\n";
  return material;
}

// Keep the changed span with its original line number. Common outer lines
// belong to the pre-existing file and cannot justify unrelated rewrites.
string changed_section(const string &before, const string &after) {
  if (before == after)
    return {};
  size_t start = 0, line = 1;
  while (start < min(before.size(), after.size()) &&
         before[start] == after[start]) {
    if (after[start++] == '\n')
      ++line;
  }
  size_t end = after.size(), old = before.size();
  while (end > start && old > start && before[old - 1] == after[end - 1]) {
    --end;
    --old;
  }
  while (start && after[start - 1] != '\n')
    --start;
  while (end < after.size() && after[end] != '\n')
    ++end;
  while (old < before.size() && before[old] != '\n')
    ++old;
  return "Line " + to_string(line) +
         "\nBefore: " + before.substr(start, min<size_t>(old - start, 600)) +
         "\nSaved: " + after.substr(start, end - start);
}
} // namespace mk
