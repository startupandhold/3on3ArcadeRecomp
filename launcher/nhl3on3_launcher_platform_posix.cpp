// See nhl3on3_launcher_platform.h.

#include "nhl3on3_launcher_platform.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <vector>

namespace fs = std::filesystem;

namespace platform {

const char* const kGameName = "nhl3on3";
const char* const kLauncherName = "nhl3on3-launcher";
const char* const kArchiveSuffix = "-linux_64.tar.gz";

namespace {

constexpr const char* kUserAgent = "User-Agent: NHL3on3-launcher";

std::atomic<pid_t> g_child{0};
std::atomic<bool> g_cancel{false};

using Sink = std::function<bool(const char*, size_t)>;

// Runs a program from PATH; its output goes to `sink` when given. True if it
// exits with 0. Only async-signal-safe calls between fork and exec.
bool Run(const std::vector<std::string>& args, const Sink& sink = {}) {
  std::vector<char*> argv;
  for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  int fds[2] = {-1, -1};
  if (g_cancel || (sink && pipe2(fds, O_CLOEXEC) != 0)) return false;
  const int null = open("/dev/null", O_RDWR | O_CLOEXEC);
  const pid_t pid = fork();
  if (pid == 0) {
    dup2(null, STDIN_FILENO);
    dup2(sink ? fds[1] : null, STDOUT_FILENO);
    execvp(argv[0], argv.data());
    _exit(127);
  }
  if (null >= 0) close(null);
  if (sink) close(fds[1]);
  if (pid < 0) {
    if (sink) close(fds[0]);
    return false;
  }
  g_child = pid;
  bool ok = true;
  if (sink) {
    char buffer[1 << 16];
    while (ok) {
      const ssize_t n = read(fds[0], buffer, sizeof(buffer));
      if (n > 0) {
        ok = sink(buffer, size_t(n));
      } else if (n == 0 || errno != EINTR) {
        break;
      }
    }
    close(fds[0]);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  g_child = 0;
  return ok && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// Splits a command line tail on spaces; "double quotes" group words.
std::vector<std::string> SplitArgs(const std::string& text) {
  std::vector<std::string> out;
  std::string cur;
  bool quoted = false, any = false;
  for (const char c : text) {
    if (c == '"') {
      quoted = !quoted;
      any = true;
    } else if (!quoted && (c == ' ' || c == '\t')) {
      if (any) out.push_back(cur);
      cur.clear();
      any = false;
    } else {
      cur += c;
      any = true;
    }
  }
  if (any) out.push_back(cur);
  return out;
}

}  // namespace

fs::path Path(const std::string& utf8) { return fs::path(utf8); }

std::string Utf8(const fs::path& path) { return path.string(); }

std::string Env(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

// curl writes to stdout and this process writes the file, so a confined curl
// (snap) never has to open the destination path. wget is the fallback.
bool HttpGet(const std::string& url, std::string& out, int timeout_sec) {
  const std::string timeout = std::to_string(timeout_sec);
  const Sink append = [&](const char* data, size_t size) {
    out.append(data, size);
    return true;
  };
  out.clear();
  if (Run({"curl", "-fsSL", "--retry", "2", "--max-time", timeout, "-H", kUserAgent, "--", url}, append)) {
    return true;
  }
  out.clear();
  return Run({"wget", "-q", "-O", "-", "--timeout=" + timeout, "--user-agent=NHL3on3-launcher", "--", url},
             append);
}

bool HttpDownload(const std::string& url, const fs::path& dest) {
  const auto fetch = [&](const std::vector<std::string>& args) {
    std::ofstream f(dest, std::ios::binary | std::ios::trunc);
    const bool done = f && Run(args, [&](const char* data, size_t size) {
      f.write(data, std::streamsize(size));
      f.flush();  // the progress bar reads the file's size
      return bool(f);
    });
    f.close();
    std::error_code ec;
    return done && f && fs::file_size(dest, ec) > 0 && !ec;
  };
  return fetch({"curl", "-fsSL", "--retry", "2", "-H", kUserAgent, "--", url}) ||
         fetch({"wget", "-q", "-O", "-", "--timeout=180", "--user-agent=NHL3on3-launcher", "--", url});
}

void CancelHttp() {
  g_cancel = true;
  if (const pid_t pid = g_child; pid > 0) kill(pid, SIGTERM);
}

std::string Sha256(const fs::path& file) {
  std::string out;
  const bool ok = Run({"sha256sum", "--", file.string()}, [&](const char* data, size_t size) {
    out.append(data, size);
    return true;
  });
  return ok && out.size() >= 64 ? out.substr(0, 64) : std::string();
}

bool Unpack(const fs::path& archive, const fs::path& dir) {
  if (archive.extension() == ".zip") {
    return Run({"python3", "-c", "import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])",
                archive.string(), dir.string()});
  }
  return Run({"tar", "-xzf", archive.string(), "-C", dir.string()});
}

// A rename leaves a running program's file intact.
bool InstallFile(const fs::path& from, const fs::path& to) {
  std::error_code ec;
  fs::create_directories(to.parent_path(), ec);
  ec.clear();
  fs::rename(from, to, ec);
  if (!ec) return true;
  ec.clear();
  fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
  if (ec) return false;
  fs::permissions(to, fs::status(from, ec).permissions(), ec);
  fs::remove(from, ec);
  return fs::is_regular_file(to, ec);
}

void PrepareFolder(const fs::path&) {}

// Replacing the files of a running game is safe here.
bool GameRunning(const fs::path&) { return false; }

bool StartProgram(const fs::path& exe, const std::string& args, std::string& error) {
  if (access(exe.c_str(), X_OK) != 0) {
    error = exe.string() + " isn't executable.";
    return false;
  }
  std::vector<std::string> words = SplitArgs(args);
  words.insert(words.begin(), exe.string());
  std::vector<char*> argv;
  for (std::string& a : words) argv.push_back(a.data());
  argv.push_back(nullptr);
  const std::string dir = exe.parent_path().string();
  const pid_t pid = fork();
  if (pid < 0) {
    error = "Couldn't start " + exe.filename().string() + ".";
    return false;
  }
  if (pid == 0) {
    setsid();
    if (chdir(dir.c_str()) != 0) _exit(127);
    execv(argv[0], argv.data());
    _exit(127);
  }
  return true;
}

}  // namespace platform
