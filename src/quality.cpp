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
bool has(const string &s, initializer_list<string_view> terms) {
  return any_of(terms.begin(), terms.end(),
                [&](auto term) { return s.find(term) != string::npos; });
}
bool has_word(const string &s, initializer_list<string_view> words) {
  auto is_word = [](unsigned char c) { return isalnum(c) || c == '_'; };
  for (auto word : words) {
    size_t pos = 0;
    while ((pos = s.find(word, pos)) != string::npos) {
      bool left = pos == 0 || !is_word(static_cast<unsigned char>(s[pos - 1]));
      size_t end = pos + word.size();
      bool right =
          end == s.size() || !is_word(static_cast<unsigned char>(s[end]));
      if (left && right)
        return true;
      pos += 1;
    }
  }
  return false;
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
        string examples = lower_ascii(line.substr(a + 3, b - a - 3));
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
  return has_word(s, {"ui", "ux", "css", "html"}) ||
         has(s, {"ui/ux",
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
                 "responsive layout",
                 "web design",
                 "app screen",
                 "design system",
                 "arayüz"});
}
bool code_task(const string &s) {
  return has_word(s, {"refactor"}) ||
         has(s,
             {"write code", "write a function", "implement a function",
              "code review", "review the code", "write a script",
              "generate code", "software engineering", "clean code",
              "dry principle", "solid principles", "design by contract",
              "codebase management", "write a test", "code snippet"});
}
bool tool_task(const string &s) {
  return has_word(s, {"mcp", "browser", "chrome", "screenshot", "playwright",
                      "puppeteer", "webmcp", "devtools"}) ||
         has(s, {"yuncontext", "yunwiki", "yunskills", "yunpowers",
                 "yuncomponents", "yunreadyuse", "yunusnotes", "yun tools", "yun-tools",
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
                    "AGENTS.md", "ARCHITECTURE.md", "docs/index.md",
                    "docs/README.md"}) {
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
string unknown_guide_message(const string &raw_query, const string &term) {
  static const pair<string_view, string_view> aliases[] = {
      {"ui01", "UI01 -> V01 (Pill-shaped labels), W01 (Mystery headline), Q05 (Controls and status)"},
      {"ui-1", "UI-1 -> V01 (Pill-shaped labels), W01 (Mystery headline), Q05 (Controls and status)"},
      {"ui1", "UI1 -> V01 (Pill-shaped labels), W01 (Mystery headline), Q05 (Controls and status)"},
      {"ux01", "UX01 -> P02 (Hidden essentials), A11 (Invisible focus), D02 (Uninformative waiting)"},
      {"ux-1", "UX-1 -> P02 (Hidden essentials), A11 (Invisible focus), D02 (Uninformative waiting)"},
      {"ux1", "UX1 -> P02 (Hidden essentials), A11 (Invisible focus), D02 (Uninformative waiting)"},
      {"ui-2", "UI-2 -> P02 (Hidden essentials), A11 (Invisible focus), D02 (Uninformative waiting)"},
      {"eng-1", "ENG-1 -> E01 (Unclear ownership), E02 (Mixed responsibilities)"},
      {"txt-1", "TXT-1 -> T01 (Chat wrapper), C03 (Abstract benefit)"},
      {"txt-2", "TXT-2 -> Q07 (Reader boundaries), T21 (Template leftovers)"},
      {"role-1", "ROLE-1 -> H01 (Assuming the environment), Q02 (Scope and authority)"},
      {"src-1", "SRC-1 -> H02 (Ignoring a useful tool)"},
      {"src-2", "SRC-2 -> H02 (Ignoring a useful tool)"},
      {"proof-1", "PROOF-1 -> Q01 (Project instructions), Q05 (Controls and status)"},
  };
  string display = trim(raw_query);
  for (char &ch : display) {
    const auto c = static_cast<unsigned char>(ch);
    if (c < 32 || c == 127)
      ch = ' ';
  }
  string msg = "Unknown guide query '" + display +
               "'. Use an ID, an area letter or words from a rule.";
  for (auto [alias, hint] : aliases) {
    if (term == alias) {
      msg += " Closest Makorin aliases: " + string(hint) + ".";
      break;
    }
  }
  if (term.size() >= 2 && term.size() <= 4) {
    const char prefix =
        static_cast<char>(toupper(static_cast<unsigned char>(term[0])));
    if (string_view("VWPDACTRHEQ").find(prefix) != string_view::npos &&
        all_of(term.begin() + 1, term.end(),
               [](unsigned char c) { return isdigit(c); })) {
      msg += " Did you mean prefix " + string(1, prefix) + " (e.g. " +
             string(1, prefix) + "01)?";
    }
  }
  msg += " Valid prefixes: V (visual: V01), W (websites: W01), P (workflows: P01), "
         "D (states/data: D01), A (access/motion: A01), C (copy: C01), "
         "T (documents: T01), R (trust/commerce: R01), H (harness/tools: H01), "
         "E (engineering: E01), Q (review checklist: Q01).";
  return msg;
}
string guide_lookup(const string &query) {
  string out;
  const auto term = lower_ascii(trim(query));
  if (term.size() > 100)
    throw invalid_argument("Guide search is limited to 100 characters");
  for (auto &p : patterns()) {
    if (term == lower_ascii(p.id))
      return p.row;
    if (term.empty() || (term.size() == 1 && term[0] == tolower(p.id[0])) ||
        (term.size() >= 3 && lower_ascii(p.row).find(term) != string::npos))
      out += p.id + " " + p.title + "\n";
  }
  if (out.empty())
    throw invalid_argument(unknown_guide_message(query, term));
  return out;
}
string guide_advice(const string &request) {
  string s = " " + lower_ascii(request) + " ";
  string ids;
  const bool project = project_build(s);
  if (ui_task(s) || project)
    ids += " V01 A11 W01";
  if (copy_task(s))
    ids += " C03 T01";
  if (code_task(s) ||
      has_word(s, {"implement", "fix", "build", "test", "debug"}) ||
      has(s, {"codebase"}))
    ids += " E01 E03 E06";
  if (project)
    ids += " Q01 Q03 Q04 Q05";
  if (tool_task(s))
    ids += " H01 H02 H05";
  string out;
  istringstream in(ids);
  for (string id; in >> id;)
    out += "\n" + guide_lookup(id);
  return out;
}
ReviewMaterial review_material(const string &request, const string &path,
                               const string &output, bool workflow,
                               bool force) {
  string s = lower_ascii(output), file = lower_ascii(path),
         q = " " + lower_ascii(request) + " ";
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
                      "class='badge", "class='pill", "role='button'",
                      "classname=\"badge", "classname=\"pill",
                      "classname='badge", "classname='pill"}))
      score = 100;
    if (p.id == "Q07" && editorial)
      score = 100;
    if (p.id == "V21" &&
        has(s, {"linear-gradient", "radial-gradient", "bg-gradient"}))
      score = 100;
    if (p.id == "V23" && has(s, {"backdrop-filter", "backdrop-blur"}))
      score = 100;
    if (p.id == "V01" &&
        has(compact, {"rounded-full", "border-radius:999",
                      "border-radius:100px", "borderradius:999",
                      "borderradius:\"999", "borderradius:'999"}))
      score = 100;
    if (p.id == "W47" &&
        has(compact, {"href=\"#\"", "href='#'", "href=\"\"",
                      "href={'#'}", "href={\"#\"}"}))
      score = 100;
    if (p.id == "A11" &&
        has(compact, {"outline:none", "outline:0", "outline-none",
                      "outline:\"none\"", "outline:'none'"}))
      score = 100;
    if (p.id == "C03" && has(s, {"unlock your potential",
                                 "unlock the potential", "elevate your"}))
      score = 100;
    if (p.id == "T21" && has(s, {"[insert ", "lorem ipsum", "[your company]"}))
      score = 100;
    bool specific_ehq =
        p.id[0] == 'E' || p.id[0] == 'H' || p.id[0] == 'Q';
    for (auto &example : p.examples) {
      size_t min_len = specific_ehq ? 18 : 7;
      if (example.size() >= min_len &&
          (!specific_ehq || count(example.begin(), example.end(), ' ') >= 2) &&
          s.find(example) != string::npos)
        score = 100;
    }
    if (score == 100)
      material.candidates.insert(p.id);
    istringstream title(lower_ascii(p.title));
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
  auto elide_unchanged_middle = [&]() -> string {
    const size_t after_len = end - start;
    const size_t before_len = old - start;
    if (before.empty() || after_len <= 4000 || before_len <= 2000)
      return after.substr(start, after_len);
    const size_t mid = start + after_len / 2;
    size_t anchor_pos = after.find('\n', mid);
    if (anchor_pos == string::npos || anchor_pos + 256 >= end)
      return after.substr(start, after_len);
    ++anchor_pos;
    constexpr size_t anchor_len = 256;
    if (anchor_pos + anchor_len > end)
      return after.substr(start, after_len);
    string_view anchor(after.data() + anchor_pos, anchor_len);
    string_view before_span(before.data() + start, before_len);
    auto found = before_span.find(anchor);
    if (found == string_view::npos)
      return after.substr(start, after_len);
    size_t a_lo = anchor_pos, b_lo = start + found;
    while (a_lo > start && b_lo > start && after[a_lo - 1] == before[b_lo - 1]) {
      --a_lo;
      --b_lo;
    }
    size_t a_hi = anchor_pos + anchor_len, b_hi = start + found + anchor_len;
    while (a_hi < end && b_hi < old && after[a_hi] == before[b_hi]) {
      ++a_hi;
      ++b_hi;
    }
    // Snap omission strictly inside the unchanged middle on line boundaries,
    // leaving 1 context line on each side.
    size_t cut_lo = after.find('\n', a_lo);
    size_t cut_hi = after.rfind('\n', a_hi > 0 ? a_hi - 1 : 0);
    if (cut_lo == string::npos || cut_hi == string::npos ||
        cut_lo >= cut_hi || cut_hi - cut_lo < 1000)
      return after.substr(start, after_len);
    return after.substr(start, cut_lo - start) + "\n... [" +
           to_string(cut_hi - cut_lo) + " unchanged bytes omitted] ...\n" +
           after.substr(cut_hi + 1, end - (cut_hi + 1));
  };
  return "Line " + to_string(line) +
         "\nBefore: " + before.substr(start, min<size_t>(old - start, 600)) +
         "\nSaved: " + elide_unchanged_middle();
}
} // namespace mk
