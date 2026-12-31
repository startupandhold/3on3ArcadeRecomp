// See nhl3on3_launcher_platform.h.

#include "nhl3on3_launcher_platform.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <bcrypt.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <atomic>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <vector>

namespace fs = std::filesystem;

namespace platform {

const char* const kGameName = "nhl3on3.exe";
const char* const kLauncherName = "NHL3on3 Launcher.exe";
const char* const kArchiveSuffix = "-windows_64_portable.zip";

namespace {

// InstallFile renames files in use to this, and PrepareFolder deletes them.
constexpr const wchar_t* kOldSuffix = L".old-launcher-update";

std::atomic<bool> g_cancel{false};

struct HttpCloser {
  void operator()(void* h) const { WinHttpCloseHandle(h); }
};
using HttpHandle = std::unique_ptr<void, HttpCloser>;

struct HandleCloser {
  void operator()(void* h) const { CloseHandle(h); }
};
using Handle = std::unique_ptr<void, HandleCloser>;

// GETs `url` (redirects included) and passes the body on in pieces.
bool Http(const std::string& url, int timeout_sec,
          const std::function<bool(const char*, size_t)>& write) {
  const std::wstring wide = Path(url).native();
  URL_COMPONENTS parts{};
  parts.dwStructSize = sizeof(parts);
  wchar_t host[256];
  parts.lpszHostName = host;
  parts.dwHostNameLength = ARRAYSIZE(host);
  parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
  if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts)) return false;
  const bool secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
  std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
  path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
  if (path.empty()) path = L"/";

  const HttpHandle session(WinHttpOpen(L"NHL3on3-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
  if (!session) return false;
  const int timeout = timeout_sec * 1000;
  WinHttpSetTimeouts(session.get(), timeout, timeout, timeout, timeout);
  const HttpHandle connection(WinHttpConnect(session.get(), host, parts.nPort, 0));
  if (!connection) return false;
  const HttpHandle request(WinHttpOpenRequest(connection.get(), L"GET", path.c_str(), nullptr,
                                              WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                              secure ? WINHTTP_FLAG_SECURE : 0));
  if (!request || !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
      !WinHttpReceiveResponse(request.get(), nullptr)) {
    return false;
  }
  DWORD status = 0, size = sizeof(status);
  if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) ||
      status != 200) {
    return false;
  }
  std::vector<char> buffer(1 << 16);
  for (;;) {
    if (g_cancel) return false;
    DWORD read = 0;
    if (!WinHttpReadData(request.get(), buffer.data(), DWORD(buffer.size()), &read)) return false;
    if (read == 0) return true;
    if (!write(buffer.data(), read)) return false;
  }
}

bool CreateHidden(std::wstring command, const wchar_t* exe, const wchar_t* dir, DWORD flags,
                  PROCESS_INFORMATION& info) {
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  return CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, flags, nullptr, dir, &startup,
                        &info) != 0;
}

}  // namespace

fs::path Path(const std::string& utf8) {
  return fs::path(std::u8string(utf8.begin(), utf8.end()));
}

std::string Utf8(const fs::path& path) {
  const std::u8string s = path.u8string();
  return std::string(s.begin(), s.end());
}

std::string Env(const char* name) {
  std::wstring value(32768, L'\0');
  value.resize(GetEnvironmentVariableW(Path(name).c_str(), value.data(), DWORD(value.size())));
  return Utf8(fs::path(value));
}

bool HttpGet(const std::string& url, std::string& out, int timeout_sec) {
  out.clear();
  return Http(url, timeout_sec, [&](const char* data, size_t size) {
    out.append(data, size);
    return out.size() < (16u << 20);
  });
}

bool HttpDownload(const std::string& url, const fs::path& dest) {
  std::ofstream f(dest, std::ios::binary | std::ios::trunc);
  uint64_t total = 0;
  const bool done = f && Http(url, 60, [&](const char* data, size_t size) {
    f.write(data, std::streamsize(size));
    total += size;
    f.flush();  // the progress bar reads the file's size
    return bool(f);
  });
  f.close();
  return done && f && total > 0;
}

void CancelHttp() { g_cancel = true; }

std::string Sha256(const fs::path& file) {
  std::ifstream f(file, std::ios::binary);
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (!f || BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return {};
  BCRYPT_HASH_HANDLE hash = nullptr;
  std::string out;
  if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
    std::vector<char> buffer(1 << 20);
    bool ok = true;
    while (ok && (f.read(buffer.data(), std::streamsize(buffer.size())), f.gcount() > 0)) {
      ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), ULONG(f.gcount()), 0) >= 0;
    }
    uint8_t digest[32];
    if (ok && f.eof() && BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0) {
      for (const uint8_t b : digest) {
        out += "0123456789abcdef"[b >> 4];
        out += "0123456789abcdef"[b & 15];
      }
    }
    BCryptDestroyHash(hash);
  }
  BCryptCloseAlgorithmProvider(algorithm, 0);
  return out;
}

// Windows 10 1803 and later have bsdtar, which reads zips and refuses paths
// that leave the folder.
bool Unpack(const fs::path& archive, const fs::path& dir) {
  wchar_t system[MAX_PATH];
  if (!GetSystemDirectoryW(system, ARRAYSIZE(system))) return false;
  const std::wstring tar = std::wstring(system) + L"\\tar.exe";
  PROCESS_INFORMATION info{};
  if (!CreateHidden(L"\"" + tar + L"\" -xf \"" + archive.native() + L"\" -C \"" + dir.native() + L"\"",
                    tar.c_str(), nullptr, CREATE_NO_WINDOW, info)) {
    return false;
  }
  const Handle process(info.hProcess), thread(info.hThread);
  WaitForSingleObject(process.get(), INFINITE);
  DWORD code = 1;
  return GetExitCodeProcess(process.get(), &code) && code == 0;
}

// Windows lets a running program's file be renamed but not overwritten. The
// download may sit on another drive, so the new file is moved, not renamed.
bool InstallFile(const fs::path& from, const fs::path& to) {
  std::error_code ec;
  fs::create_directories(to.parent_path(), ec);
  const fs::path old = to.native() + kOldSuffix;
  const bool had = fs::exists(to, ec);
  if (had && !MoveFileExW(to.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) return false;
  if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
    if (had) MoveFileExW(old.c_str(), to.c_str(), 0);
    return false;
  }
  if (had) fs::remove(old, ec);  // fails for files in use; PrepareFolder retries
  return true;
}

void PrepareFolder(const fs::path& dir) {
  std::error_code ec;
  std::vector<fs::path> old;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    const fs::path& path = entry.path();
    if (path.native().ends_with(kOldSuffix)) {
      old.push_back(path);
    } else if (path.extension() == L".exe" || path.extension() == L".dll") {
      DeleteFileW((path.native() + L":Zone.Identifier").c_str());
    }
  }
  for (const fs::path& path : old) fs::remove(path, ec);
}

bool GameRunning(const fs::path& exe) {
  const HANDLE raw = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (raw == INVALID_HANDLE_VALUE) return false;
  const Handle snapshot(raw);
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL more = Process32FirstW(raw, &entry); more; more = Process32NextW(raw, &entry)) {
    if (_wcsicmp(entry.szExeFile, exe.filename().c_str()) != 0) continue;
    const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
    wchar_t path[MAX_PATH * 4];
    DWORD size = ARRAYSIZE(path);
    std::error_code ec;
    if (process && QueryFullProcessImageNameW(process.get(), 0, path, &size) &&
        fs::equivalent(path, exe, ec)) {
      return true;
    }
  }
  return false;
}

bool StartProgram(const fs::path& exe, const std::string& args, std::string& error) {
  PROCESS_INFORMATION info{};
  std::wstring command = L"\"" + exe.native() + L"\"";
  if (!args.empty()) command += L" " + Path(args).native();
  if (!CreateHidden(command, exe.c_str(), exe.parent_path().c_str(), 0, info)) {
    const DWORD code = GetLastError();
    error = "Couldn't start " + Utf8(exe.filename()) + " (Windows error " + std::to_string(code) + ").";
    return false;
  }
  CloseHandle(info.hThread);
  CloseHandle(info.hProcess);
  return true;
}

}  // namespace platform
