#pragma once
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace mk {

// Move-only RAII owner for a POSIX file descriptor.
class UniqueFd {
  int fd_ = -1;

public:
  constexpr UniqueFd() noexcept = default;
  explicit constexpr UniqueFd(int fd) noexcept : fd_(fd) {}
  UniqueFd(const UniqueFd &) = delete;
  UniqueFd &operator=(const UniqueFd &) = delete;

  constexpr UniqueFd(UniqueFd &&other) noexcept
      : fd_(std::exchange(other.fd_, -1)) {}
  UniqueFd &operator=(UniqueFd &&other) noexcept {
    if (this != &other) {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }
  ~UniqueFd() noexcept { reset(); }

  [[nodiscard]] constexpr int get() const noexcept { return fd_; }
  [[nodiscard]] constexpr bool valid() const noexcept { return fd_ >= 0; }
  [[nodiscard]] explicit constexpr operator bool() const noexcept {
    return valid();
  }

  int release() noexcept { return std::exchange(fd_, -1); }
  void reset(int next = -1) noexcept {
    if (fd_ >= 0)
      ::close(fd_);
    fd_ = next;
  }
};

// Duplicate any valid fd in [0, 2] to >= 3 with O_CLOEXEC so subsequent
// dup2(..., 0/1/2) calls in a child process cannot alias sibling pipe ends.
inline void ensure_fd_above_stdio(int &fd) {
  if (fd >= 0 && fd < 3) {
    const int next = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (next < 0)
      throw std::system_error(errno, std::generic_category(),
                              "fcntl(F_DUPFD_CLOEXEC)");
    ::close(fd);
    fd = next;
  }
}

inline void ensure_fd_above_stdio(UniqueFd &fd) {
  if (fd.get() >= 0 && fd.get() < 3) {
    const int next = ::fcntl(fd.get(), F_DUPFD_CLOEXEC, 3);
    if (next < 0)
      throw std::system_error(errno, std::generic_category(),
                              "fcntl(F_DUPFD_CLOEXEC)");
    fd.reset(next);
  }
}

// Owns both ends of a pipe2(O_CLOEXEC) channel.
struct PipePair {
  UniqueFd read_fd;
  UniqueFd write_fd;

  static PipePair create(int flags = O_CLOEXEC) {
    int fds[2] = {-1, -1};
    if (::pipe2(fds, flags) != 0)
      throw std::system_error(errno, std::generic_category(), "pipe2");
    return PipePair{UniqueFd{fds[0]}, UniqueFd{fds[1]}};
  }

  void close_read() noexcept { read_fd.reset(); }
  void close_write() noexcept { write_fd.reset(); }
};

// Move-only RAII owner for a sqlite3 connection handle.
class SqliteDb {
  sqlite3 *db_ = nullptr;

public:
  constexpr SqliteDb() noexcept = default;
  SqliteDb(const SqliteDb &) = delete;
  SqliteDb &operator=(const SqliteDb &) = delete;

  SqliteDb(SqliteDb &&other) noexcept
      : db_(std::exchange(other.db_, nullptr)) {}
  SqliteDb &operator=(SqliteDb &&other) noexcept {
    if (this != &other) {
      close();
      db_ = std::exchange(other.db_, nullptr);
    }
    return *this;
  }
  ~SqliteDb() noexcept { close(); }

  static SqliteDb open(const std::string &path, int flags) {
    SqliteDb handle;
    const int rc = ::sqlite3_open_v2(path.c_str(), &handle.db_, flags, nullptr);
    if (rc != SQLITE_OK) {
      std::string msg =
          handle.db_ ? ::sqlite3_errmsg(handle.db_) : "Cannot open SQLite DB";
      handle.close();
      throw std::runtime_error(msg);
    }
    return handle;
  }

  void busy_timeout(int ms) {
    if (!db_)
      throw std::logic_error("SqliteDb::busy_timeout on closed handle");
    if (::sqlite3_busy_timeout(db_, ms) != SQLITE_OK)
      throw std::runtime_error(::sqlite3_errmsg(db_));
  }

  void exec(const char *sql) {
    if (!db_)
      throw std::logic_error("SqliteDb::exec on closed handle");
    char *err = nullptr;
    const int rc = ::sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
      std::string msg = err ? err : ::sqlite3_errmsg(db_);
      if (err)
        ::sqlite3_free(err);
      throw std::runtime_error(msg);
    }
  }

  [[nodiscard]] sqlite3 *get() const noexcept { return db_; }
  [[nodiscard]] explicit operator bool() const noexcept {
    return db_ != nullptr;
  }

  void close() noexcept {
    if (db_) {
      ::sqlite3_close_v2(db_);
      db_ = nullptr;
    }
  }
};

// Move-only RAII owner for a prepared sqlite3_stmt.
class SqliteStmt {
  sqlite3 *db_ = nullptr;
  sqlite3_stmt *stmt_ = nullptr;

  void check_bind(int rc) const {
    if (rc != SQLITE_OK)
      throw std::runtime_error(db_ ? ::sqlite3_errmsg(db_) : "SQLite bind error");
  }

public:
  constexpr SqliteStmt() noexcept = default;
  SqliteStmt(const SqliteStmt &) = delete;
  SqliteStmt &operator=(const SqliteStmt &) = delete;

  SqliteStmt(SqliteStmt &&other) noexcept
      : db_(std::exchange(other.db_, nullptr)),
        stmt_(std::exchange(other.stmt_, nullptr)) {}
  SqliteStmt &operator=(SqliteStmt &&other) noexcept {
    if (this != &other) {
      finalize();
      db_ = std::exchange(other.db_, nullptr);
      stmt_ = std::exchange(other.stmt_, nullptr);
    }
    return *this;
  }
  ~SqliteStmt() noexcept { finalize(); }

  static SqliteStmt prepare(sqlite3 *db, std::string_view sql) {
    if (!db)
      throw std::logic_error("SqliteStmt::prepare on null db");
    SqliteStmt out;
    out.db_ = db;
    const int rc = ::sqlite3_prepare_v2(db, sql.data(),
                                        static_cast<int>(sql.size()),
                                        &out.stmt_, nullptr);
    if (rc != SQLITE_OK)
      throw std::runtime_error(::sqlite3_errmsg(db));
    return out;
  }

  void bind_text(int idx, std::string_view value) {
    // SQLITE_TRANSIENT copies the view so callers can pass temporaries safely.
    check_bind(::sqlite3_bind_text(stmt_, idx, value.empty() ? "" : value.data(),
                                   static_cast<int>(value.size()),
                                   SQLITE_TRANSIENT));
  }

  void bind_blob(int idx, std::string_view value) {
    check_bind(::sqlite3_bind_blob(stmt_, idx, value.empty() ? "" : value.data(),
                                   static_cast<int>(value.size()),
                                   SQLITE_TRANSIENT));
  }

  void bind_int64(int idx, std::int64_t value) {
    check_bind(::sqlite3_bind_int64(stmt_, idx, value));
  }

  void bind_double(int idx, double value) {
    check_bind(::sqlite3_bind_double(stmt_, idx, value));
  }

  void bind_null(int idx) { check_bind(::sqlite3_bind_null(stmt_, idx)); }

  // Returns true when a row is ready, false at SQLITE_DONE.
  bool step() {
    const int rc = ::sqlite3_step(stmt_);
    if (rc == SQLITE_ROW)
      return true;
    if (rc == SQLITE_DONE)
      return false;
    throw std::runtime_error(db_ ? ::sqlite3_errmsg(db_) : "SQLite step error");
  }

  void reset() {
    ::sqlite3_reset(stmt_);
    ::sqlite3_clear_bindings(stmt_);
  }

  [[nodiscard]] int column_type(int col) const noexcept {
    return ::sqlite3_column_type(stmt_, col);
  }

  [[nodiscard]] bool column_is_null(int col) const noexcept {
    return column_type(col) == SQLITE_NULL;
  }

  [[nodiscard]] std::string column_text(int col) const {
    const auto *p = ::sqlite3_column_text(stmt_, col);
    const int len = ::sqlite3_column_bytes(stmt_, col);
    return (p && len > 0)
               ? std::string(reinterpret_cast<const char *>(p),
                             static_cast<std::size_t>(len))
               : std::string();
  }

  [[nodiscard]] std::string column_blob(int col) const {
    const auto *p = ::sqlite3_column_blob(stmt_, col);
    const int len = ::sqlite3_column_bytes(stmt_, col);
    return (p && len > 0)
               ? std::string(static_cast<const char *>(p),
                             static_cast<std::size_t>(len))
               : std::string();
  }

  [[nodiscard]] std::int64_t column_int64(int col) const noexcept {
    return ::sqlite3_column_int64(stmt_, col);
  }

  [[nodiscard]] double column_double(int col) const noexcept {
    return ::sqlite3_column_double(stmt_, col);
  }

  void finalize() noexcept {
    if (stmt_) {
      ::sqlite3_finalize(stmt_);
      stmt_ = nullptr;
    }
    db_ = nullptr;
  }
};

} // namespace mk
