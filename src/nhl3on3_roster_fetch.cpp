// Downloads the hosted custom roster pack. The regular launchers do this on
// Play; RecompLauncher starts the game directly, so the game fetches the pack
// itself when custom_roster is on and the files are missing, and again from
// --prepare-roster during RecompLauncher setup.

#include "nhl3on3_roster.h"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <rex/platform/file.h>

#if defined(_WIN32)
#include <windows.h>
#include <urlmon.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace nhl3on3 {
namespace {

namespace fs = std::filesystem;

constexpr const char* kDefaultRosterUrl =
    "https://github.com/startupandhold/3on3ArcadeRecomp/releases/download/roster/"
    "NHL3on3-roster.zip";

std::string Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                           text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                           text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return std::string(text);
}

bool HttpUrl(const std::string& url) {
  return url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0;
}

std::string RosterUrl() {
  const char* raw = std::getenv("NHL3ON3_ROSTER_URL");
  const std::string url = raw ? Trim(raw) : "";
  return url.empty() ? kDefaultRosterUrl : url;
}

fs::path RosterRoot() {
  if (const char* data = std::getenv("RECOMPLAUNCHER_DATA"); data && *data) {
    return fs::path(data);
  }
  return rex::platform::GetExecutableFolder();
}

bool RosterInstalledAt(const fs::path& root) {
  std::error_code ec;
  return fs::is_regular_file(root / "roster" / "roster.json", ec);
}

bool MovePath(const fs::path& from, const fs::path& to) {
  std::error_code ec;
  fs::rename(from, to, ec);
  if (!ec) return true;
  fs::remove_all(to, ec);
  ec.clear();
  fs::copy(from, to, fs::copy_options::recursive, ec);
  if (ec) return false;
  fs::remove_all(from, ec);
  return fs::exists(to);
}

void Report(RosterProgress progress, float amount, const char* text) {
  if (progress) progress(amount, text);
}

#if defined(_WIN32)

std::wstring Wide(const std::string& text) {
  if (text.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
  std::wstring out(n ? n - 1 : 0, L'\0');
  if (n > 1) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), n);
  return out;
}

bool DownloadUrl(const std::string& url, const fs::path& dest, std::string& error) {
  const HRESULT hr =
      URLDownloadToFileW(nullptr, Wide(url).c_str(), Wide(dest.string()).c_str(), 0, nullptr);
  std::error_code ec;
  if (FAILED(hr) || !fs::is_regular_file(dest, ec) || fs::file_size(dest, ec) == 0) {
    error = "Couldn't download the custom roster to " + dest.string();
    return false;
  }
  return true;
}

int RunHidden(const std::wstring& command) {
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  std::wstring mutable_command = command;
  if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                      nullptr, nullptr, &si, &pi)) {
    return 1;
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return int(code);
}

bool ExtractRosterZip(const fs::path& zip, const fs::path& incoming, std::string& error) {
  const fs::path unpacked = incoming.parent_path() / "unpacked";
  std::error_code ec;
  fs::create_directories(unpacked, ec);
  const std::wstring cmd = L"tar.exe -xf \"" + Wide(zip.string()) + L"\" -C \"" +
                           Wide(unpacked.string()) + L"\"";
  if (RunHidden(cmd) != 0) {
    error = "The downloaded file isn't a roster zip with roster.json.";
    return false;
  }
  const fs::path root =
      fs::is_regular_file(unpacked / "roster.json", ec) ? unpacked : unpacked / "roster";
  if (!fs::is_regular_file(root / "roster.json", ec)) {
    error = "The downloaded zip has no roster.json.";
    return false;
  }
  fs::create_directories(incoming / "headshots", ec);
  for (const char* name : {"roster.json", "version.txt", "README.txt"}) {
    if (fs::is_regular_file(root / name, ec)) {
      fs::copy_file(root / name, incoming / name, fs::copy_options::overwrite_existing, ec);
    }
  }
  if (fs::is_directory(root / "headshots", ec)) {
    for (const auto& entry : fs::directory_iterator(root / "headshots", ec)) {
      if (!entry.is_regular_file()) continue;
      auto ext = entry.path().extension().string();
      for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
      if (ext != ".png") continue;
      fs::copy_file(entry.path(), incoming / "headshots" / entry.path().filename(),
                    fs::copy_options::overwrite_existing, ec);
    }
  }
  return fs::is_regular_file(incoming / "roster.json", ec);
}

#else

int Run(const std::vector<std::string>& args) {
  const pid_t pid = fork();
  if (pid < 0) return 1;
  if (pid == 0) {
    std::vector<char*> argv;
    for (const std::string& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    execvp(argv[0], argv.data());
    _exit(127);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) return 1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

bool DownloadUrl(const std::string& url, const fs::path& dest, std::string& error) {
  int fds[2];
  if (pipe(fds) != 0) {
    error = "Couldn't download the custom roster.";
    return false;
  }
  const pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    error = "Couldn't download the custom roster.";
    return false;
  }
  if (pid == 0) {
    close(fds[0]);
    dup2(fds[1], STDOUT_FILENO);
    close(fds[1]);
    execlp("curl", "curl", "-fsSL", "--max-time", "180", url.c_str(), static_cast<char*>(nullptr));
    execlp("wget", "wget", "-q", "-O", "-", "--timeout=180", url.c_str(),
           static_cast<char*>(nullptr));
    _exit(127);
  }
  close(fds[1]);

  std::ofstream out(dest, std::ios::binary | std::ios::trunc);
  if (!out) {
    close(fds[0]);
    waitpid(pid, nullptr, 0);
    error = "Couldn't write the roster download to " + dest.string();
    return false;
  }

  char buf[1 << 16];
  bool write_ok = true;
  while (true) {
    const ssize_t n = read(fds[0], buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR) continue;
      write_ok = false;
      break;
    }
    if (n == 0) break;
    out.write(buf, n);
    if (!out) {
      write_ok = false;
      break;
    }
  }
  close(fds[0]);
  out.close();

  int status = 0;
  waitpid(pid, &status, 0);
  std::error_code ec;
  const bool downloaded = WIFEXITED(status) && WEXITSTATUS(status) == 0 && write_ok &&
                          fs::is_regular_file(dest, ec) && fs::file_size(dest, ec) > 0;
  if (!downloaded) {
    error = "Couldn't download the custom roster to " + dest.string();
    return false;
  }
  return true;
}

bool ExtractRosterZip(const fs::path& zip, const fs::path& incoming, std::string& error) {
  const char* extract =
      "import pathlib, sys, zipfile\n"
      "zip_path, dest = sys.argv[1], pathlib.Path(sys.argv[2])\n"
      "allowed = {'roster.json', 'version.txt', 'README.txt'}\n"
      "with zipfile.ZipFile(zip_path) as z:\n"
      "    for info in z.infolist():\n"
      "        name = info.filename.replace('\\\\', '/')\n"
      "        if name.endswith('/'):\n"
      "            continue\n"
      "        parts = pathlib.PurePosixPath(name).parts\n"
      "        if '..' in parts or name.startswith('/'):\n"
      "            raise SystemExit('bad path in roster zip')\n"
      "        if parts and parts[0] == 'roster':\n"
      "            parts = parts[1:]\n"
      "        if len(parts) == 1 and parts[0] in allowed:\n"
      "            out = dest / parts[0]\n"
      "        elif len(parts) == 2 and parts[0] == 'headshots' and parts[1].lower().endswith('.png'):\n"
      "            out = dest / 'headshots' / parts[1]\n"
      "        else:\n"
      "            continue\n"
      "        out.parent.mkdir(parents=True, exist_ok=True)\n"
      "        out.write_bytes(z.read(info))\n";
  if (Run({"python3", "-c", extract, zip.string(), incoming.string()}) != 0) {
    error = "The downloaded file isn't a roster zip with roster.json.";
    return false;
  }
  std::error_code ec;
  if (!fs::is_regular_file(incoming / "roster.json", ec)) {
    error = "The downloaded zip has no roster.json.";
    return false;
  }
  return true;
}

#endif

bool DownloadRoster(std::string& error, RosterProgress progress) {
  const std::string url = RosterUrl();
  if (!HttpUrl(url)) {
    error = "The roster URL must be an http or https URL.";
    return false;
  }

  const fs::path root = RosterRoot();
  std::error_code ec;
  fs::create_directories(root, ec);
  const fs::path tmp = root / "roster-download";
  fs::remove_all(tmp, ec);
  ec.clear();
  const fs::path zip = tmp / "roster.zip";
  const fs::path incoming = tmp / "incoming";
  fs::create_directories(incoming / "headshots", ec);
  if (ec) {
    error = "Couldn't write the roster download to " + tmp.string();
    return false;
  }

  Report(progress, 0.2f, "Downloading custom roster");
  if (!DownloadUrl(url, zip, error)) {
    fs::remove_all(tmp, ec);
    return false;
  }

  Report(progress, 0.7f, "Installing custom roster");
  if (!ExtractRosterZip(zip, incoming, error)) {
    fs::remove_all(tmp, ec);
    return false;
  }

  const fs::path dest = root / "roster";
  const fs::path backup = root / "roster.old";
  fs::remove_all(backup, ec);
  if (fs::exists(dest, ec) && !MovePath(dest, backup)) {
    error = "Couldn't install the roster into " + dest.string();
    fs::remove_all(tmp, ec);
    return false;
  }
  fs::create_directories(root, ec);
  if (!MovePath(incoming, dest) || !fs::is_regular_file(dest / "roster.json")) {
    if (fs::exists(backup)) MovePath(backup, dest);
    error = "Couldn't install the roster into " + dest.string();
    fs::remove_all(tmp, ec);
    return false;
  }
  fs::remove_all(backup, ec);
  fs::remove_all(tmp, ec);
  Report(progress, 1.0f, "Custom roster ready");
  return true;
}

}  // namespace

bool EnsureCustomRoster(std::string& error, RosterProgress progress) {
  error.clear();
  const fs::path root = RosterRoot();
  const bool installed = RosterInstalledAt(root);
  if (DownloadRoster(error, progress)) return true;
  if (installed) {
    error.clear();
    Report(progress, 1.0f, "Using the installed custom roster");
    return true;
  }
  return false;
}

int PrepareCustomRoster() {
#if defined(_WIN32)
  if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
    FILE* unused = nullptr;
    freopen_s(&unused, "CONOUT$", "w", stdout);
    freopen_s(&unused, "CONOUT$", "w", stderr);
  }
#endif
  auto progress = [](float amount, const char* text) {
    std::printf("progress %.1f %s\n", amount, text);
    std::fflush(stdout);
  };
  progress(0.0f, "Preparing custom roster");
  std::string error;
  if (!EnsureCustomRoster(error, progress)) {
    std::fprintf(stderr, "%s\n", error.empty() ? "Couldn't download the custom roster." : error.c_str());
    return 1;
  }
  return 0;
}

}  // namespace nhl3on3
