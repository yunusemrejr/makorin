#include "spill.hpp"
#include "raii.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace mk {
namespace {

constexpr std::size_t kMaxSegmentRawBytes = 48;
constexpr std::size_t kMaxSpillIdLen = 160;
constexpr std::size_t kMaxSliceBytes = 12 * 1024;
constexpr std::size_t kMaxPreviewBytes = 2048;
constexpr std::size_t kReadBufBytes = 16 * 1024;

struct DirCloser {
  void operator()(DIR *d) const noexcept {
    if (d)
      ::closedir(d);
  }
};
using UniqueDir = std::unique_ptr<DIR, DirCloser>;

constexpr bool is_utf8_cont(unsigned char c) noexcept {
  return (c & 0xC0) == 0x80;
}

std::size_t utf8_floor(std::string_view s, std::size_t pos) noexcept {
  pos = std::min(pos, s.size());
  while (pos > 0 && pos < s.size() &&
         is_utf8_cont(static_cast<unsigned char>(s[pos]))) {
    --pos;
  }
  return pos;
}

std::size_t utf8_ceil(std::string_view s, std::size_t pos) noexcept {
  pos = std::min(pos, s.size());
  while (pos < s.size() && is_utf8_cont(static_cast<unsigned char>(s[pos]))) {
    ++pos;
  }
  return pos;
}

constexpr bool is_safe_segment_char(unsigned char c) noexcept {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

constexpr bool is_valid_spill_id_char(unsigned char c) noexcept {
  return is_safe_segment_char(c) || c == '~';
}

bool is_valid_spill_id(std::string_view id) noexcept {
  if (id.empty() || id.size() > kMaxSpillIdLen)
    return false;
  if (id == "." || id.find("..") != std::string_view::npos)
    return false;
  for (unsigned char c : id) {
    if (!is_valid_spill_id_char(c))
      return false;
  }
  return true;
}

bool is_lower_hex(unsigned char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

bool is_session_dir_name(std::string_view name) noexcept {
  constexpr std::string_view kPrefix = "session-";
  if (name.size() != kPrefix.size() + 12)
    return false;
  if (!name.starts_with(kPrefix))
    return false;
  for (std::size_t i = kPrefix.size(); i < name.size(); ++i) {
    if (!is_lower_hex(static_cast<unsigned char>(name[i])))
      return false;
  }
  return true;
}

constexpr unsigned char ascii_lower(unsigned char c) noexcept {
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A'))
                                : c;
}

bool contains_query(std::string_view haystack, std::string_view needle,
                    bool ignore_case) noexcept {
  if (!ignore_case)
    return haystack.find(needle) != std::string_view::npos;
  if (needle.empty())
    return true;
  if (needle.size() > haystack.size())
    return false;
  const std::size_t last = haystack.size() - needle.size();
  for (std::size_t i = 0; i <= last; ++i) {
    bool match = true;
    for (std::size_t j = 0; j < needle.size(); ++j) {
      if (ascii_lower(static_cast<unsigned char>(haystack[i + j])) !=
          ascii_lower(static_cast<unsigned char>(needle[j]))) {
        match = false;
        break;
      }
    }
    if (match)
      return true;
  }
  return false;
}

std::size_t count_lines(std::string_view s) noexcept {
  if (s.empty())
    return 0;
  std::size_t lines = 0;
  for (char c : s) {
    if (c == '\n')
      ++lines;
  }
  if (s.back() != '\n')
    ++lines;
  return lines;
}

void fsync_checked(int fd, const char *what) {
  while (::fsync(fd) != 0) {
    if (errno == EINTR)
      continue;
    throw std::system_error(errno, std::generic_category(), what);
  }
}

bool is_safe_dir_stat(const struct stat &st) noexcept {
  return S_ISDIR(st.st_mode) && st.st_uid == ::geteuid() &&
         (st.st_mode & 0022) == 0;
}

// Validates path with lstat so symlinks are never followed or chmod'd.
bool verify_dir_safe(const fs::path &p, bool allow_missing) {
  struct stat st{};
  if (::lstat(p.c_str(), &st) != 0) {
    if (allow_missing && errno == ENOENT)
      return false;
    throw std::system_error(errno, std::generic_category(), p.string());
  }
  if (!is_safe_dir_stat(st))
    throw std::runtime_error("Unsafe spill directory: " + p.string());
  return true;
}

UniqueDir open_safe_dir(int fd, const std::string &label,
                        struct stat *out_st = nullptr) {
  UniqueFd owned(fd);
  if (!owned)
    throw std::system_error(errno, std::generic_category(), label);
  struct stat st{};
  if (::fstat(owned.get(), &st) != 0)
    throw std::system_error(errno, std::generic_category(), label);
  if (!is_safe_dir_stat(st))
    throw std::runtime_error("Unsafe spill directory: " + label);
  if (out_st)
    *out_st = st;
  UniqueDir dir(::fdopendir(owned.get()));
  if (!dir)
    throw std::system_error(errno, std::generic_category(), label);
  (void)owned.release(); // fdopendir takes ownership on success.
  return dir;
}

std::size_t count_fd_lines(int fd) {
  char buf[kReadBufBytes];
  std::size_t lines = 0;
  bool any_bytes = false;
  char last_byte = '\0';
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof buf);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw std::system_error(errno, std::generic_category(), "read");
    if (n == 0)
      break;
    any_bytes = true;
    for (ssize_t i = 0; i < n; ++i) {
      if (buf[i] == '\n')
        ++lines;
    }
    last_byte = buf[n - 1];
  }
  if (any_bytes && last_byte != '\n')
    ++lines;
  return lines;
}

bool is_expired(const struct timespec &mtime, const struct timespec &now_ts,
                long long max_age_seconds) noexcept {
  if (max_age_seconds <= 0)
    return true;
  if (now_ts.tv_sec < mtime.tv_sec ||
      (now_ts.tv_sec == mtime.tv_sec && now_ts.tv_nsec < mtime.tv_nsec)) {
    return false;
  }
  const auto elapsed_sec = static_cast<long long>(now_ts.tv_sec - mtime.tv_sec);
  if (elapsed_sec > max_age_seconds)
    return true;
  if (elapsed_sec == max_age_seconds && now_ts.tv_nsec > mtime.tv_nsec)
    return true;
  return false;
}

} // namespace

RetainedText retain_head_tail(std::string_view text, std::size_t max_bytes,
                              std::size_t head_ratio_pct) {
  if (text.size() <= max_bytes)
    return RetainedText{std::string(text), text.size(), 0, false};

  if (max_bytes == 0)
    return RetainedText{{}, text.size(), text.size(), true};

  const std::size_t ratio = std::min<std::size_t>(head_ratio_pct, 100);
  const std::size_t max_marker_len =
      std::string_view("\n[... ").size() +
      std::to_string(text.size()).size() +
      std::string_view(" bytes omitted ...]\n").size();

  if (max_bytes <= max_marker_len) {
    // Tiny budget: keep a UTF-8-safe head prefix without underflowing.
    const std::size_t head_end = utf8_floor(text, max_bytes);
    return RetainedText{std::string(text.substr(0, head_end)), text.size(),
                        text.size() - head_end, true};
  }

  const std::size_t budget = max_bytes - max_marker_len;
  const std::size_t head_budget =
      (budget / 100) * ratio + ((budget % 100) * ratio) / 100;
  const std::size_t tail_budget = budget - head_budget;

  const std::size_t head_end = utf8_floor(text, head_budget);
  const std::size_t tail_start = utf8_ceil(text, text.size() - tail_budget);
  const std::size_t omitted = tail_start - head_end;

  std::string marker = "\n[... ";
  marker.append(std::to_string(omitted));
  marker.append(" bytes omitted ...]\n");

  const std::size_t tail_len = text.size() - tail_start;
  std::string out;
  out.reserve(head_end + marker.size() + tail_len);
  out.append(text.data(), head_end);
  out.append(marker);
  out.append(text.data() + tail_start, tail_len);

  return RetainedText{std::move(out), text.size(), omitted, true};
}

std::string encode_spill_segment(std::string_view raw) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  if (raw.size() > kMaxSegmentRawBytes)
    raw = raw.substr(0, utf8_floor(raw, kMaxSegmentRawBytes));

  if (raw.empty())
    return "~00";
  if (raw == ".")
    return "~2E";
  if (raw == "..")
    return "~2E~2E";

  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    const bool in_dot_run =
        c == '.' && ((i > 0 && raw[i - 1] == '.') ||
                     (i + 1 < raw.size() && raw[i + 1] == '.'));
    if (is_safe_segment_char(c) && !in_dot_run) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('~');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

SpillStore::SpillStore(const fs::path &state_dir, std::string session_id) {
  const fs::path spills_root = state_dir / "spills";
  const std::string session_hash = sha256_hex(session_id).substr(0, 12);
  dir_ = spills_root / ("session-" + session_hash);

  // Reject pre-existing symlinks or insecure ownership/mode before private_dir.
  verify_dir_safe(spills_root, true);
  private_dir(spills_root);
  verify_dir_safe(spills_root, false);

  verify_dir_safe(dir_, true);
  private_dir(dir_);
  verify_dir_safe(dir_, false);
}

SpillEntry SpillStore::write(std::string_view tag, std::string_view content) {
  const std::string redacted = mk::redact(std::string(content));
  const std::string encoded_tag = encode_spill_segment(tag);

  std::string stem;
  fs::path target;
  UniqueFd fd;

  for (int attempt = 0; attempt < 8; ++attempt) {
    stem = random_id(6) + "-" + encoded_tag;
    target = dir_ / (stem + ".txt");
    fd.reset(::open(target.c_str(),
                    O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
                    0600));
    if (fd)
      break;
    if (errno != EEXIST)
      throw std::system_error(errno, std::generic_category(), target.string());
  }
  if (!fd)
    throw std::runtime_error("Failed to allocate unique spill file");

  try {
    write_all_fd(fd.get(), redacted);
    fsync_checked(fd.get(), "fsync spill");
    fd.reset();
    sync_dir_path(dir_);
  } catch (...) {
    fd.reset();
    ::unlink(target.c_str());
    throw;
  }

  return SpillEntry{std::move(stem), std::move(target), redacted.size(),
                    count_lines(redacted), sha256_hex(redacted)};
}

Json SpillStore::read_slice(std::string_view spill_id, std::size_t start_line,
                            std::size_t count, std::string_view query,
                            bool ignore_case) const {
  if (!is_valid_spill_id(spill_id))
    throw std::invalid_argument("Invalid spill_id");

  const fs::path target = dir_ / (std::string(spill_id) + ".txt");
  UniqueFd fd(
      ::open(target.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  if (!fd && errno == ENOENT)
    throw std::invalid_argument("No spilled output has that ID: " +
                                std::string(spill_id));
  if (!fd)
    throw std::system_error(errno, std::generic_category(), target.string());

  struct stat st{};
  if (::fstat(fd.get(), &st) != 0)
    throw std::system_error(errno, std::generic_category(), target.string());
  if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid())
    throw std::runtime_error("Unsafe spill file: " + target.string());

  const std::size_t first_line = std::max<std::size_t>(1, start_line);
  const std::size_t max_lines = std::max<std::size_t>(1, count);
  const std::size_t max_matches = std::clamp<std::size_t>(count, 1, 200);

  std::string text;
  std::size_t returned_lines = 0;

  Json matches = Json::array();
  std::size_t total_matches = 0;
  std::size_t match_bytes = 0;
  bool truncated = false;

  std::size_t total_lines = 0;
  std::size_t total_bytes = 0;
  std::string current_line;
  std::size_t current_line_bytes = 0;
  bool current_line_overflow = false;
  bool current_line_has_data = false;
  bool current_line_matched = false;
  std::string match_tail;

  const auto handle_line = [&](std::string_view line, std::size_t line_bytes,
                               bool line_overflow) {
    ++total_lines;
    const std::size_t line_no = total_lines;

    if (query.empty()) {
      if (line_no < first_line || returned_lines >= max_lines || truncated)
        return;
      const std::size_t sep = text.empty() ? 0 : 1;
      if (!text.empty() &&
          (line_overflow || text.size() + sep + line.size() > kMaxSliceBytes)) {
        truncated = true;
        return;
      }
      if (text.empty() && (line_overflow || line.size() > kMaxSliceBytes)) {
        if (line_overflow) {
          const std::size_t actual_bytes = std::max(line_bytes, line.size());
          const std::size_t budget =
              kMaxSliceBytes > 64 ? kMaxSliceBytes - 64 : 0;
          const std::size_t head_end = utf8_floor(line, budget);
          const std::size_t omitted = actual_bytes - head_end;
          text.assign(line.data(), head_end);
          text += "\n[... " + std::to_string(omitted) + " bytes omitted ...]\n";
        } else {
          text = retain_head_tail(line, kMaxSliceBytes).text;
        }
        ++returned_lines;
        truncated = true;
        return;
      }
      if (!text.empty())
        text.push_back('\n');
      text.append(line);
      ++returned_lines;
      return;
    }

    if (!current_line_matched && !contains_query(line, query, ignore_case))
      return;
    ++total_matches;
    if (truncated)
      return;
    if (matches.size() >= max_matches) {
      truncated = true;
      return;
    }
    if (line_overflow || match_bytes + line.size() > kMaxSliceBytes) {
      if (matches.empty()) {
        std::string clipped;
        if (line_overflow) {
          const std::size_t actual_bytes = std::max(line_bytes, line.size());
          const std::size_t budget =
              kMaxSliceBytes > 64 ? kMaxSliceBytes - 64 : 0;
          const std::size_t head_end = utf8_floor(line, budget);
          const std::size_t omitted = actual_bytes - head_end;
          clipped.assign(line.data(), head_end);
          clipped +=
              "\n[... " + std::to_string(omitted) + " bytes omitted ...]\n";
        } else {
          clipped = retain_head_tail(line, kMaxSliceBytes).text;
        }
        match_bytes += clipped.size();
        matches.push_back(Json{{"line", line_no}, {"text", std::move(clipped)}});
      }
      truncated = true;
      return;
    }
    match_bytes += line.size();
    matches.push_back(Json{{"line", line_no}, {"text", std::string(line)}});
  };

  const auto seed_match_tail = [&]() {
    if (query.empty() || query.size() > kMaxSliceBytes * 4)
      return;
    const std::size_t need = query.size() - 1;
    if (need == 0) {
      match_tail.clear();
      return;
    }
    const std::size_t keep = std::min(current_line.size(), need);
    match_tail.assign(current_line.data() + (current_line.size() - keep), keep);
  };

  const auto scan_match_chunk = [&](std::string_view chunk) {
    if (chunk.empty() || current_line_matched ||
        query.size() > kMaxSliceBytes * 4)
      return;
    const std::size_t need = query.size() - 1;
    if (!match_tail.empty() && need > 0) {
      const std::size_t overlap = std::min(chunk.size(), need);
      if (match_tail.size() + overlap >= query.size()) {
        std::string boundary;
        boundary.reserve(match_tail.size() + overlap);
        boundary.append(match_tail);
        boundary.append(chunk.data(), overlap);
        if (contains_query(boundary, query, ignore_case))
          current_line_matched = true;
      }
    }
    if (!current_line_matched && contains_query(chunk, query, ignore_case))
      current_line_matched = true;
    if (!current_line_matched && need > 0) {
      if (chunk.size() >= need) {
        match_tail.assign(chunk.data() + (chunk.size() - need), need);
      } else if (match_tail.size() + chunk.size() <= need) {
        match_tail.append(chunk.data(), chunk.size());
      } else {
        const std::size_t drop = match_tail.size() + chunk.size() - need;
        match_tail.erase(0, drop);
        match_tail.append(chunk.data(), chunk.size());
      }
    }
  };

  const auto append_chunk = [&](std::string_view part) {
    if (part.empty())
      return;
    current_line_has_data = true;
    current_line_bytes += part.size();
    const std::size_t line_no = total_lines + 1;
    if (!query.empty() && (truncated || current_line_overflow)) {
      scan_match_chunk(part);
      return;
    }
    const bool needed =
        query.empty()
            ? (!truncated && returned_lines < max_lines &&
               line_no >= first_line)
            : !truncated;
    if (!needed || current_line_overflow)
      return;
    const std::size_t cap =
        query.empty() ? kMaxSliceBytes : (kMaxSliceBytes * 4);
    if (current_line.size() >= cap) {
      current_line_overflow = true;
      if (!query.empty()) {
        seed_match_tail();
        scan_match_chunk(part);
      }
      return;
    }
    const std::size_t room = cap - current_line.size();
    if (part.size() <= room) {
      current_line.append(part.data(), part.size());
    } else {
      current_line.append(part.data(), room);
      current_line_overflow = true;
      if (!query.empty()) {
        seed_match_tail();
        scan_match_chunk(part.substr(room));
      }
    }
  };

  char buf[kReadBufBytes];
  for (;;) {
    const ssize_t n = ::read(fd.get(), buf, sizeof buf);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw std::system_error(errno, std::generic_category(), target.string());
    if (n == 0)
      break;
    total_bytes += static_cast<std::size_t>(n);

    std::size_t start = 0;
    for (ssize_t i = 0; i < n; ++i) {
      if (buf[i] == '\n') {
        const std::size_t len = static_cast<std::size_t>(i) - start;
        std::string_view part(buf + start, len);
        if (!current_line_has_data) {
          handle_line(part, len, false);
        } else {
          append_chunk(part);
          handle_line(current_line, current_line_bytes, current_line_overflow);
          current_line.clear();
          current_line_bytes = 0;
          current_line_overflow = false;
          current_line_has_data = false;
          current_line_matched = false;
          match_tail.clear();
        }
        start = static_cast<std::size_t>(i) + 1;
      }
    }
    if (start < static_cast<std::size_t>(n)) {
      append_chunk(
          std::string_view(buf + start, static_cast<std::size_t>(n) - start));
    }
  }
  if (current_line_has_data)
    handle_line(current_line, current_line_bytes, current_line_overflow);

  if (query.empty()) {
    const bool has_more =
        (total_lines >= first_line) &&
        (returned_lines < (total_lines - first_line) + 1);
    const std::size_t next_line =
        (returned_lines <= std::numeric_limits<std::size_t>::max() - first_line)
            ? first_line + returned_lines
            : first_line;
    return Json{{"id", std::string(spill_id)},
                {"start_line", first_line},
                {"returned_lines", returned_lines},
                {"total_lines", total_lines},
                {"total_bytes", total_bytes},
                {"has_more", has_more},
                {"next_line", next_line},
                {"text", std::move(text)}};
  }

  return Json{{"id", std::string(spill_id)},
              {"query", std::string(query)},
              {"matches", std::move(matches)},
              {"total_matches", total_matches},
              {"total_lines", total_lines},
              {"truncated", truncated}};
}

Json SpillStore::list() const {
  UniqueDir dir = open_safe_dir(
      ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC),
      dir_.string());
  const int dfd = ::dirfd(dir.get());

  struct Item {
    std::string id;
    std::size_t bytes = 0;
    std::size_t lines = 0;
    long long mtime = 0;
  };
  std::vector<Item> items;

  errno = 0;
  while (const dirent *ent = ::readdir(dir.get())) {
    const std::string_view name(ent->d_name);
    if (name == "." || name == ".." || !name.ends_with(".txt"))
      continue;
    struct stat st{};
    if (::fstatat(dfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
      continue;
    if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid())
      continue;

    UniqueFd ffd(::openat(dfd, ent->d_name,
                          O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (!ffd)
      continue;
    struct stat fst{};
    if (::fstat(ffd.get(), &fst) != 0 || !S_ISREG(fst.st_mode) ||
        fst.st_uid != ::geteuid())
      continue;

    std::size_t lines = 0;
    try {
      lines = count_fd_lines(ffd.get());
    } catch (const std::system_error &) {
      continue;
    }
    const long long mtime_ms =
        static_cast<long long>(fst.st_mtim.tv_sec) * 1000LL +
        fst.st_mtim.tv_nsec / 1000000LL;
    items.push_back(Item{std::string(name.substr(0, name.size() - 4)),
                         fst.st_size > 0 ? static_cast<std::size_t>(fst.st_size)
                                         : 0,
                         lines, mtime_ms});
  }

  std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) {
    if (a.mtime != b.mtime)
      return a.mtime > b.mtime;
    return a.id < b.id;
  });

  Json out = Json::array();
  for (auto &it : items) {
    out.push_back(Json{{"id", std::move(it.id)},
                       {"bytes", it.bytes},
                       {"lines", it.lines},
                       {"mtime", it.mtime}});
  }
  return out;
}

Json SpillStore::sweep(const fs::path &state_dir, long long max_age_seconds) {
  std::size_t removed_files = 0;
  std::size_t removed_dirs = 0;
  std::size_t reclaimed_bytes = 0;

  const fs::path spills_root = state_dir / "spills";
  struct stat root_lstat{};
  if (::lstat(spills_root.c_str(), &root_lstat) != 0) {
    if (errno == ENOENT) {
      return Json{{"removed_files", 0},
                  {"removed_dirs", 0},
                  {"reclaimed_bytes", 0}};
    }
    throw std::system_error(errno, std::generic_category(),
                            spills_root.string());
  }
  if (!is_safe_dir_stat(root_lstat))
    throw std::runtime_error("Unsafe spill directory: " + spills_root.string());

  struct stat root_fstat{};
  UniqueDir root_dir = open_safe_dir(
      ::open(spills_root.c_str(),
             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC),
      spills_root.string(), &root_fstat);
  if (root_fstat.st_dev != root_lstat.st_dev ||
      root_fstat.st_ino != root_lstat.st_ino) {
    throw std::runtime_error("Spill directory changed during open: " +
                             spills_root.string());
  }

  struct timespec now_ts{};
  if (::clock_gettime(CLOCK_REALTIME, &now_ts) != 0)
    throw std::system_error(errno, std::generic_category(), "clock_gettime");

  const int root_fd = ::dirfd(root_dir.get());
  std::set<std::pair<dev_t, ino_t>> seen_dirs;

  while (const dirent *ent = ::readdir(root_dir.get())) {
    const std::string_view dir_name(ent->d_name);
    if (!is_session_dir_name(dir_name))
      continue;

    struct stat dir_lstat{};
    if (::fstatat(root_fd, ent->d_name, &dir_lstat, AT_SYMLINK_NOFOLLOW) != 0)
      continue;
    if (!is_safe_dir_stat(dir_lstat))
      continue;
    if (!seen_dirs.emplace(dir_lstat.st_dev, dir_lstat.st_ino).second)
      continue;

    const int raw_sub = ::openat(
        root_fd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (raw_sub < 0)
      continue;

    struct stat dir_fstat{};
    UniqueDir sub_dir;
    try {
      sub_dir = open_safe_dir(raw_sub, std::string(dir_name), &dir_fstat);
    } catch (...) {
      continue;
    }
    if (dir_fstat.st_dev != dir_lstat.st_dev ||
        dir_fstat.st_ino != dir_lstat.st_ino) {
      continue;
    }

    const int sub_fd = ::dirfd(sub_dir.get());
    while (const dirent *fent = ::readdir(sub_dir.get())) {
      const std::string_view fname(fent->d_name);
      if (fname == "." || fname == ".." || !fname.ends_with(".txt"))
        continue;
      struct stat fst{};
      if (::fstatat(sub_fd, fent->d_name, &fst, AT_SYMLINK_NOFOLLOW) != 0)
        continue;
      if (!S_ISREG(fst.st_mode) || fst.st_uid != ::geteuid())
        continue;
      if (!is_expired(fst.st_mtim, now_ts, max_age_seconds))
        continue;
      if (::unlinkat(sub_fd, fent->d_name, 0) == 0) {
        ++removed_files;
        if (fst.st_size > 0)
          reclaimed_bytes += static_cast<std::size_t>(fst.st_size);
      }
    }

    sub_dir.reset();
    if (::unlinkat(root_fd, ent->d_name, AT_REMOVEDIR) == 0)
      ++removed_dirs;
  }

  return Json{{"removed_files", removed_files},
              {"removed_dirs", removed_dirs},
              {"reclaimed_bytes", reclaimed_bytes}};
}

std::optional<Json> maybe_spill_output(const Journal &log,
                                       std::string_view tool_name,
                                       std::string_view text,
                                       std::size_t inline_limit_bytes) {
  const std::string redacted = mk::redact(std::string(text));
  if (redacted.size() <= inline_limit_bytes)
    return std::nullopt;

  SpillStore store(log.dir, log.id);
  const SpillEntry entry = store.write(tool_name, redacted);
  const std::size_t preview_limit =
      std::min<std::size_t>(inline_limit_bytes, kMaxPreviewBytes);
  RetainedText preview = retain_head_tail(redacted, preview_limit);

  return Json{
      {"spilled", true},
      {"spill_id", entry.id},
      {"total_bytes", entry.total_bytes},
      {"total_lines", entry.total_lines},
      {"omitted_bytes", preview.omitted_bytes},
      {"preview", std::move(preview.text)},
      {"hint",
       "Use read_spill with spill_id to inspect line ranges or search."}};
}

} // namespace mk
