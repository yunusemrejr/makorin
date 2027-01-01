#include "ranking.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace mk {
namespace {
using namespace std;
using Words = vector<string>;
Words words(const string &s) {
  Words out;
  string word;
  auto emit = [&] {
    static const unordered_set<string> stop{
        "a",   "an",   "and", "are", "as",  "at",  "be", "by",
        "for", "from", "how", "i",   "in",  "is",  "it", "of",
        "on",  "or",   "the", "to",  "use", "with"};
    if (!word.empty() && !stop.contains(word))
      out.push_back(word);
    word.clear();
  };
  for (unsigned char c : s) {
    if (isalnum(c) || c >= 128)
      word += char(tolower(c));
    else
      emit();
  }
  emit();
  return out;
}
string field(const Json &j, const char *key) {
  auto it = j.find(key);
  return it != j.end() && it->is_string() ? it->get<string>() : "";
}
const vector<Words> &concepts() {
  static const vector<Words> groups{
      {"history", "previous", "past", "session", "context", "yuncontext"},
      {"preference", "preferences", "owner", "rules", "notes", "yunusnotes"},
      {"technical", "reference", "documentation", "wiki", "yunwiki"},
      {"procedure", "procedures", "workflow", "skill", "skills", "yunskills"},
      {"example", "examples", "patterns", "yunpowers"},
      {"component", "components", "template", "templates", "yuncomponents"},
      {"script", "scripts", "compare", "diff", "count", "yunreadyuse"},
      {"browser", "browsing", "webpage", "chrome", "yunuschrome"},
      {"source", "code", "repository", "repo", "implementation"},
      {"verify", "verification", "test", "tests", "testing", "regression"},
      {"security", "secure", "safety", "authorization", "permissions"},
      {"search", "find", "lookup", "discover", "retrieval"},
      {"design", "visual", "layout", "interface", "ui"},
      {"diagnose", "diagnosis", "debug", "error", "failure", "bug"},
      {"memory", "recall", "remember", "notebook"},
      {"data", "analytics", "metrics", "statistics"}};
  return groups;
}
vector<int> intent(const Words &w) {
  vector<int> result;
  unordered_set<string> tokens(w.begin(), w.end());
  for (size_t i = 0; i < concepts().size(); ++i)
    if (any_of(concepts()[i].begin(), concepts()[i].end(),
               [&](const string &x) { return tokens.contains(x); }))
      result.push_back(int(i));
  return result;
}
uint64_t mix(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}
uint64_t hash_word(const string &s) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s)
    h = (h ^ c) * 1099511628211ULL;
  return h;
}
using Signature = array<uint64_t, 64>;
Signature minhash(const Words &w) {
  Signature result;
  result.fill(numeric_limits<uint64_t>::max());
  for (const auto &word : w) {
    auto h = hash_word(word);
    for (size_t i = 0; i < result.size(); ++i)
      result[i] = min(result[i], mix(h ^ mix(i)));
  }
  return result;
}
double similarity(const Signature &a, const Signature &b) {
  if (a[0] == numeric_limits<uint64_t>::max() ||
      b[0] == numeric_limits<uint64_t>::max())
    return 0;
  size_t same = 0;
  for (size_t i = 0; i < a.size(); ++i)
    same += a[i] == b[i];
  return double(same) / a.size();
}
struct Document {
  Json value;
  array<Words, 4> fields;
  vector<int> concepts;
  Signature signature;
  double lexical = 0, semantic = 0, fused = 0;
  size_t original = 0;
};
} // namespace

Json rank_capabilities(const Json &candidates, const string &query,
                       size_t limit) {
  Json result = Json::array();
  if (!candidates.is_array() || !limit)
    return result;
  auto q = words(query);
  if (q.empty())
    return result;
  sort(q.begin(), q.end());
  q.erase(unique(q.begin(), q.end()), q.end());
  auto query_concepts = intent(q);
  vector<Document> docs;
  array<double, 4> averages{};
  for (const auto &candidate : candidates) {
    if (!candidate.is_object())
      continue;
    Document d;
    d.value = candidate;
    d.original = docs.size();
    d.fields = {
        words(field(candidate, "name")), words(field(candidate, "description")),
        words(field(candidate, "tags")), words(field(candidate, "kind"))};
    Words all;
    for (size_t f = 0; f < d.fields.size(); ++f) {
      averages[f] += d.fields[f].size();
      all.insert(all.end(), d.fields[f].begin(), d.fields[f].end());
    }
    d.concepts = intent(all);
    // Name is excluded when descriptive material exists, allowing renamed
    // copies of the same capability to be recognised as near-duplicates.
    Words signature_words = d.fields[1];
    signature_words.insert(signature_words.end(), d.fields[2].begin(),
                           d.fields[2].end());
    if (signature_words.empty())
      signature_words = d.fields[0];
    d.signature = minhash(signature_words);
    docs.push_back(std::move(d));
  }
  if (docs.empty())
    return result;
  for (auto &v : averages)
    v /= docs.size();
  unordered_map<string, size_t> df;
  for (auto &d : docs) {
    unordered_set<string> present;
    for (auto &f : d.fields)
      for (auto &w : f)
        present.insert(w);
    for (const auto &w : q)
      if (present.contains(w))
        ++df[w];
  }
  constexpr array<double, 4> weights{3.0, 1.0, 2.0, 1.2};
  constexpr array<double, 4> b{0.3, 0.75, 0.5, 0.3};
  constexpr double k1 = 1.2;
  for (auto &d : docs) {
    for (const auto &term : q) {
      if (!df[term])
        continue;
      double tf = 0;
      for (size_t f = 0; f < d.fields.size(); ++f) {
        auto count = std::count(d.fields[f].begin(), d.fields[f].end(), term);
        double norm = averages[f]
                          ? 1 - b[f] + b[f] * d.fields[f].size() / averages[f]
                          : 1;
        tf += weights[f] * count / norm;
      }
      if (tf)
        d.lexical +=
            log(1 + (docs.size() - df[term] + 0.5) / (df[term] + 0.5)) *
            (k1 + 1) * tf / (k1 + tf);
    }
    size_t overlap = 0;
    for (int c : query_concepts)
      overlap +=
          find(d.concepts.begin(), d.concepts.end(), c) != d.concepts.end();
    if (overlap)
      d.semantic = double(overlap) /
                   sqrt(double(query_concepts.size()) * d.concepts.size());
  }
  auto fuse = [&](auto score) {
    vector<size_t> order(docs.size());
    iota(order.begin(), order.end(), 0);
    stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
      return score(docs[a]) > score(docs[b]);
    });
    size_t rank = 0;
    for (auto i : order) {
      if (score(docs[i]) <= 0)
        break;
      docs[i].fused += 1.0 / (60 + ++rank);
    }
  };
  fuse([](const Document &d) { return d.lexical; });
  fuse([](const Document &d) { return d.semantic; });
  double best = 0;
  for (auto &d : docs) {
    auto adjust = [&](const char *key, double scale) {
      auto it = d.value.find(key);
      if (it != d.value.end() && it->is_number()) {
        double v = it->get<double>();
        if (isfinite(v))
          d.fused *= 1 + scale * clamp(v, 0.0, 1.0);
      }
    };
    adjust("reliability", .05);
    adjust("cost", -.05);
    best = max(best, d.fused);
  }
  vector<size_t> selected;
  while (result.size() < limit && selected.size() < docs.size() && best > 0) {
    size_t winner = docs.size();
    double winner_score = -numeric_limits<double>::infinity();
    for (size_t i = 0; i < docs.size(); ++i) {
      if (docs[i].fused <= 0 ||
          find(selected.begin(), selected.end(), i) != selected.end())
        continue;
      double duplicate = 0;
      for (auto j : selected)
        duplicate =
            max(duplicate, similarity(docs[i].signature, docs[j].signature));
      if (duplicate >= .9)
        continue;
      double score = .8 * docs[i].fused / best - .2 * duplicate;
      if (score > winner_score) {
        winner_score = score;
        winner = i;
      }
    }
    if (winner == docs.size())
      break;
    selected.push_back(winner);
    auto row = docs[winner].value;
    row["score"] = docs[winner].fused;
    result.push_back(std::move(row));
  }
  return result;
}
} // namespace mk
