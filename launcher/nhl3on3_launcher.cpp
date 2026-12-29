// NHL 3 on 3 launcher for Linux (SDL3 + Dear ImGui), the counterpart of
// nhl3on3_launcher.ps1 on Windows: edits nhl3on3.toml beside the nhl3on3
// binary and starts the game. Lines in the file that the launcher doesn't
// manage are kept as they are, and settings left at their defaults are
// omitted from the file. Keep the settings in step with the PowerShell one.
// It also updates the whole folder from the latest GitHub release.

#include <SDL3/SDL.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cfloat>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "nhl3on3_launcher_window.h"
#include "nhl3on3_updater.h"

namespace fs = std::filesystem;

namespace {

// Bool: checkbox. Choice: fixed list. Edit: list or typed value. Text: typed
// value. Size: a window_width / window_height pair chosen from a list.
enum class Kind { Bool, Choice, Edit, Text, Size };
enum class Toml { Bool, Int, String };

struct Setting {
  const char* tab;
  const char* key;
  const char* label;
  Kind kind;
  Toml toml;
  const char* default_value;
  std::vector<std::pair<std::string, std::string>> choices;  // value, label
  const char* tip = nullptr;
};

const std::vector<Setting> kSettings = {
    {"Display", "fullscreen", "Fullscreen", Kind::Bool, Toml::Bool, "true", {}},
    {"Display", "window_size", "Window size (windowed)", Kind::Size, Toml::Int, "0x0",
     {{"0x0", "Default"}, {"1280x720", "1280 x 720"}, {"1600x900", "1600 x 900"},
      {"1920x1080", "1920 x 1080"}, {"2560x1440", "2560 x 1440"}},
     "Startup window size when not fullscreen."},
    {"Display", "monitor", "Monitor", Kind::Choice, Toml::Int, "0",
     {{"0", "Default"}, {"1", "1 (primary)"}, {"2", "2"}, {"3", "3"}, {"4", "4"}}},
    {"Display", "aspect_ratio", "Aspect ratio", Kind::Edit, Toml::String, "16:9",
     {{"16:9", "16:9"}, {"16:10", "16:10"}, {"21:9", "21:9"}, {"32:9", "32:9"}, {"auto", "auto"}},
     "Wider than 16:9 widens the in-game camera (ultrawide).\n'auto' matches the desktop; you "
     "can also type W:H or a resolution such as 3440x1440."},
    {"Display", "portrait_camera", "Portrait: match camera", Kind::Choice, Toml::String,
     "topdown", {{"topdown", "Top-down (whole rink)"}, {"classic", "Classic (tilted, follows play)"},
                 {"game", "Game camera"}},
     "Portrait aspect ratios only. Classic is closer and more tilted, like old-school hockey "
     "games, and scrolls up and down the rink with the play."},
    {"Display", "topdown_direction", "Portrait: top of screen", Kind::Choice, Toml::String,
     "auto", {{"auto", "Auto"}, {"reverse", "Reverse"}},
     "Portrait top-down camera only. Reverse puts the other end of the rink at the top."},
    {"Display", "portrait_ui_position", "Portrait: HUD position", Kind::Choice, Toml::String,
     "top", {{"top", "Top"}, {"center", "Center"}, {"bottom", "Bottom"}},
     "Where the scoreboard and menus sit in a portrait window."},
    {"Display", "fps_cap", "Frame rate cap", Kind::Edit, Toml::String, "60",
     {{"60", "60"}, {"90", "90"}, {"120", "120"}, {"144", "144"}, {"165", "165"},
      {"240", "240"}, {"display", "display"}, {"unlocked", "unlocked"}},
     "60 is stock. Any value from 24 to 500, 'display' (your display's refresh rate; "
     "unlocked on Linux), or 'unlocked' (as fast as your PC can render). Matches run at "
     "half the cap or less."},
    {"Display", "vsync", "VSync", Kind::Bool, Toml::Bool, "true", {},
     "Shows each frame in sync with the display, so the picture never tears. Off has "
     "slightly lower latency but may tear without a G-Sync / FreeSync display. Does not "
     "change the frame rate cap."},

    {"Graphics", "render_quality", "Internal resolution", Kind::Choice, Toml::String, "",
     {{"", "Native (720p)"}, {"2x", "2x (1440p)"}, {"3x", "3x (2160p)"}}},
    {"Graphics", "anisotropic_override", "Anisotropic filtering", Kind::Choice, Toml::Int, "3",
     {{"-1", "Game default"}, {"0", "Off"}, {"1", "1x"}, {"2", "2x"}, {"3", "4x"}, {"4", "8x"},
      {"5", "16x"}}},
    {"Graphics", "native_2x_msaa", "Native 2x MSAA", Kind::Bool, Toml::Bool, "true", {}},
    {"Graphics", "legacy_renderer", "Use legacy renderer", Kind::Bool, Toml::Bool, "false",
     {}, "Draw with the older, slower renderer (Xenos emulation). Only for problems with the normal "
         "one: 16:9 only. Restart after changing."},
    {"Graphics", "native_renderer_api", "Graphics API", Kind::Choice, Toml::String, "auto",
     {{"auto", "Auto"}, {"d3d12", "Direct3D 12"}, {"vulkan", "Vulkan"}},
     "Not used by the legacy renderer. Auto picks Direct3D 12 on Windows and Vulkan elsewhere. "
     "Restart after changing."},

    {"Game", "skip_intro", "Skip intro movie", Kind::Bool, Toml::Bool, "true", {}},
    {"Game", "audio_mute", "Mute audio", Kind::Bool, Toml::Bool, "false", {}},
    {"Game", "mnk_mode", "Keyboard as controller", Kind::Bool, Toml::Bool, "false", {}},

    {"VR", "vr", "VR headset (OpenXR)", Kind::Bool, Toml::Bool, "false", {},
     "Matches on a table rink you can walk around, menus on a virtual screen. Windows only.\n"
     "Needs an OpenXR runtime (Virtual Desktop VDXR, SteamVR, Oculus). Press both sticks or F9 to recenter."},

    {"Online", "online", "Online play", Kind::Bool, Toml::Bool, "false", {}},
    {"Online", "online_gamertag", "Gamertag", Kind::Text, Toml::String, "", {},
     "Up to 15 characters; empty uses the profile name."},
    {"Online", "online_server", "Server", Kind::Text, Toml::String, "nhl3on3-turtle.fly.dev", {},
     "Host name or IP address of the NHL 3 on 3 server."},
    {"Online", "online_tunnel", "Connect through server", Kind::Bool, Toml::Bool, "true", {},
     "Sends game traffic through the server so no ports need forwarding.\nTurn off only to "
     "connect to players directly (LAN or VPN)."},
    {"Online", "online_ip", "Advertised IP", Kind::Text, Toml::String, "", {},
     "Only used when not connecting through the server.\nEmpty detects the LAN address; set a "
     "VPN address (Radmin, ZeroTier) to play over it."},
};

constexpr const char* kMarkerLine = "# Set by the NHL3on3 launcher";

fs::path g_dir, g_exe, g_config, g_args_path, g_roster_root;
std::map<std::string, std::string> g_values;  // setting key -> value
std::string g_args;
std::string g_roster_status;
bool g_custom_roster = true;
bool g_relaunch = false;
bool g_recomp = false;

std::string Trim(const std::string& s) {
  const size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return {};
  return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

// "key = value" -> key, value (quotes removed and unescaped).
bool ParseLine(const std::string& line, std::string& key, std::string& value) {
  const size_t eq = line.find('=');
  if (eq == std::string::npos) return false;
  key = Trim(line.substr(0, eq));
  if (key.empty()) return false;
  for (const char c : key) {
    if (!(isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
  }
  value = Trim(line.substr(eq + 1));
  if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
    std::string out;
    for (size_t i = 1; i + 1 < value.size(); ++i) {
      if (value[i] == '\\' && i + 2 < value.size()) ++i;
      out += value[i];
    }
    value = out;
  }
  return true;
}

std::vector<std::string> ReadLines(const fs::path& path) {
  std::vector<std::string> lines;
  std::ifstream f(path);
  for (std::string line; std::getline(f, line);) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(line);
  }
  return lines;
}

std::string FormatValue(const std::string& value, Toml toml) {
  if (toml != Toml::String) return value;
  std::string out = "\"";
  for (const char c : value) {
    if (c == '\\' || c == '"') out += '\\';
    out += c;
  }
  return out + "\"";
}

void Load() {
  std::map<std::string, std::string> file;
  for (const std::string& line : ReadLines(g_config)) {
    std::string key, value;
    if (ParseLine(line, key, value)) file[key] = value;
  }
  for (const Setting& s : kSettings) {
    if (s.kind == Kind::Size) {
      const std::string w = file.count("window_width") ? file["window_width"] : "0";
      const std::string h = file.count("window_height") ? file["window_height"] : "0";
      g_values[s.key] = w + "x" + h;
    } else {
      g_values[s.key] = file.count(s.key) ? file[s.key] : s.default_value;
    }
  }
  std::ifstream f(g_args_path);
  std::stringstream ss;
  ss << f.rdbuf();
  g_args = Trim(ss.str());
  g_custom_roster = !file.count("custom_roster") || file["custom_roster"] != "false";
}

bool Save(std::string& error) {
  // Older launchers wrote these: the server now sizes team play games itself,
  // and legacy_renderer replaced native_renderer.
  std::set<std::string> managed = {"team_play", "native_renderer", "custom_roster"};
  for (const Setting& s : kSettings) {
    if (s.kind == Kind::Size) {
      managed.insert("window_width");
      managed.insert("window_height");
    } else {
      managed.insert(s.key);
    }
  }
  std::vector<std::string> lines;
  for (const std::string& line : ReadLines(g_config)) {
    std::string key, value;
    if ((ParseLine(line, key, value) && managed.count(key)) || line == kMarkerLine) continue;
    lines.push_back(line);
  }
  while (!lines.empty() && Trim(lines.back()).empty()) lines.pop_back();
  std::vector<std::string> ours;
  for (const Setting& s : kSettings) {
    const std::string& value = g_values[s.key];
    if (value == s.default_value) continue;
    if (s.kind == Kind::Size) {
      const size_t x = value.find('x');
      ours.push_back("window_width = " + value.substr(0, x));
      ours.push_back("window_height = " + value.substr(x + 1));
    } else {
      ours.push_back(std::string(s.key) + " = " + FormatValue(value, s.toml));
    }
  }
  if (!g_custom_roster) ours.push_back("custom_roster = false");
  if (!ours.empty()) {
    if (!lines.empty()) lines.push_back("");
    lines.push_back(kMarkerLine);
    lines.insert(lines.end(), ours.begin(), ours.end());
  }
  {
    std::ofstream f(g_config, std::ios::trunc);
    for (const std::string& line : lines) f << line << '\n';
    if (!f) {
      error = "Couldn't write " + g_config.string();
      return false;
    }
  }
  std::error_code ec;
  if (!Trim(g_args).empty()) {
    std::ofstream f(g_args_path, std::ios::trunc);
    f << Trim(g_args);
  } else {
    fs::remove(g_args_path, ec);
  }
  return true;
}

// Splits the extra arguments on spaces; "double quotes" group words.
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

bool HttpUrl(const std::string& url) {
  return url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0;
}

// curl/wget write the zip to stdout and this process writes the file, so a
// confined curl (snap) never has to open the destination path.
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
    execlp("wget", "wget", "-q", "-O", "-", "--timeout=180", url.c_str(), static_cast<char*>(nullptr));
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

// rename() fails across filesystems, which is normal when the install is on
// another mount than the download folder.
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

constexpr const char* kDefaultRosterUrl =
    "https://github.com/startupandhold/3on3ArcadeRecomp/releases/download/roster/NHL3on3-roster.zip";

std::string RosterUrl() {
  const char* raw = std::getenv("NHL3ON3_ROSTER_URL");
  const std::string url = raw ? Trim(raw) : "";
  return url.empty() ? kDefaultRosterUrl : url;
}

// Pulls NHL3on3-roster.zip from the hosted roster release and installs
// roster/ next to the game, or in RecompLauncher's data folder.
// NHL3ON3_ROSTER_URL overrides the built-in URL. Only the pack files the
// game reads are kept: roster.json, version.txt, README.txt, headshots/*.png.
bool DownloadRoster(std::string& error) {
  const std::string url = RosterUrl();
  if (!HttpUrl(url)) {
    error = "The roster URL must be an http or https URL.";
    return false;
  }

  std::error_code ec;
  fs::create_directories(g_roster_root, ec);
  // Stage next to the install so the zip stays on the same filesystem as
  // roster/, and so the download stays inside the game or RecompLauncher data
  // folder.
  const fs::path tmp = g_roster_root / "roster-download";
  fs::remove_all(tmp, ec);
  ec.clear();
  const fs::path zip = tmp / "roster.zip";
  const fs::path incoming = tmp / "incoming";
  fs::create_directories(incoming / "headshots", ec);
  if (ec) {
    error = "Couldn't write the roster download to " + tmp.string();
    return false;
  }

  if (!DownloadUrl(url, zip, error)) {
    fs::remove_all(tmp, ec);
    return false;
  }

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
    fs::remove_all(tmp, ec);
    return false;
  }
  if (!fs::is_regular_file(incoming / "roster.json", ec)) {
    error = "The downloaded zip has no roster.json.";
    fs::remove_all(tmp, ec);
    return false;
  }

  const fs::path dest = g_roster_root / "roster";
  const fs::path backup = g_roster_root / "roster.old";
  fs::remove_all(backup, ec);
  if (fs::exists(dest, ec) && !MovePath(dest, backup)) {
    error = "Couldn't install the roster into " + dest.string();
    fs::remove_all(tmp, ec);
    return false;
  }
  fs::create_directories(g_roster_root, ec);
  if (!MovePath(incoming, dest) || !fs::is_regular_file(dest / "roster.json")) {
    if (fs::exists(backup)) MovePath(backup, dest);
    error = "Couldn't install the roster into " + dest.string();
    fs::remove_all(tmp, ec);
    return false;
  }
  fs::remove_all(backup, ec);
  fs::remove_all(tmp, ec);
  g_roster_status = "Roster installed in " + dest.string();
  return true;
}

bool RosterInstalled() {
  std::error_code ec;
  return fs::is_regular_file(g_roster_root / "roster" / "roster.json", ec);
}

// Play with custom roster downloads the hosted pack. A failed refresh keeps
// an already installed pack so Play can still start.
bool EnsureRoster(std::string& error) {
  const bool installed = RosterInstalled();
  if (DownloadRoster(error)) return true;
  if (installed) {
    g_roster_status = "Using the installed custom roster.";
    error.clear();
    return true;
  }
  return false;
}

bool Play(std::string& error) {
  if (access(g_exe.c_str(), X_OK) != 0) {
    error = "nhl3on3 not found (or not executable) in " + g_dir.string();
    return false;
  }
  if (!Save(error)) return false;
  if (g_custom_roster && !EnsureRoster(error)) return false;
  std::vector<std::string> args = SplitArgs(Trim(g_args));
  args.insert(args.begin(), g_exe.string());
  const pid_t pid = fork();
  if (pid < 0) {
    error = "Couldn't start the game";
    return false;
  }
  if (pid == 0) {
    setsid();
    if (chdir(g_dir.c_str()) != 0) _exit(127);
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    execv(argv[0], argv.data());
    _exit(127);
  }
  return true;
}

const std::string* ChoiceLabel(const Setting& s, const std::string& value) {
  for (const auto& [v, label] : s.choices) {
    if (v == value) return &label;
  }
  return nullptr;
}

void Tip(const Setting& s) {
  if (s.tip && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s", s.tip);
}

// An InputText bound to a std::string.
bool InputString(const char* id, std::string& value, float width) {
  char buffer[256];
  std::snprintf(buffer, sizeof(buffer), "%s", value.c_str());
  ImGui::SetNextItemWidth(width);
  if (ImGui::InputText(id, buffer, sizeof(buffer))) {
    value = buffer;
    return true;
  }
  return false;
}

void SettingRow(const Setting& s, float column, float width) {
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(s.label);
  Tip(s);
  ImGui::SameLine(column);
  ImGui::PushID(s.key);
  std::string& value = g_values[s.key];
  switch (s.kind) {
    case Kind::Bool: {
      bool on = value == "true";
      if (ImGui::Checkbox("##v", &on)) value = on ? "true" : "false";
      break;
    }
    case Kind::Text:
      InputString("##v", value, width);
      break;
    case Kind::Edit: {
      const float arrow = ImGui::GetFrameHeight();
      InputString("##v", value, width - arrow - ImGui::GetStyle().ItemInnerSpacing.x);
      Tip(s);
      ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
      if (ImGui::ArrowButton("##open", ImGuiDir_Down)) ImGui::OpenPopup("choices");
      if (ImGui::BeginPopup("choices")) {
        for (const auto& [v, label] : s.choices) {
          if (ImGui::Selectable(label.c_str(), v == value)) value = v;
        }
        ImGui::EndPopup();
      }
      break;
    }
    case Kind::Choice:
    case Kind::Size: {
      const std::string* current = ChoiceLabel(s, value);
      if (!current) {
        value = s.default_value;
        current = ChoiceLabel(s, value);
      }
      ImGui::SetNextItemWidth(width);
      if (ImGui::BeginCombo("##v", current ? current->c_str() : value.c_str())) {
        for (const auto& [v, label] : s.choices) {
          if (ImGui::Selectable(label.c_str(), v == value)) value = v;
        }
        ImGui::EndCombo();
      }
      break;
    }
  }
  Tip(s);
  ImGui::PopID();
}

// Draws the window; returns false once the launcher should close.
bool Frame(SDL_Window* window) {
  const ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(viewport->Pos);
  ImGui::SetNextWindowSize(viewport->Size);
  ImGui::Begin("launcher", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
  const float scale = ImGui::GetStyle().FontScaleDpi;
  const float column = 185 * scale, width = 240 * scale;
  const float footer = ImGui::GetFrameHeightWithSpacing() * 3 + ImGui::GetStyle().ItemSpacing.y * 4;
  bool keep_open = true;
  const updater::Status update = updater::Get();
  const bool updating =
      update.state == updater::State::kDownloading || update.state == updater::State::kInstalling;
  if (update.state == updater::State::kRestart) {
    std::string save_error;
    Save(save_error);
    g_relaunch = true;
    ImGui::End();
    return false;
  }

  const char* banner = nullptr;
  const char* update_button = nullptr;
  std::string banner_text;
  if (g_recomp) {
    banner = "RecompLauncher keeps this up to date.";
  } else if (update.state == updater::State::kAvailable) {
    banner_text = update.latest + " is out (you have " + update.version + ").";
    banner = banner_text.c_str();
    update_button = "UPDATE";
  } else if (update.state == updater::State::kDownloading) {
    banner_text = "Downloading " + update.latest + "...";
    if (update.progress >= 0) {
      banner_text += " " + std::to_string(int(update.progress * 100)) + "%";
    }
    banner = banner_text.c_str();
  } else if (update.state == updater::State::kInstalling) {
    banner_text = "Installing " + update.latest + "...";
    banner = banner_text.c_str();
  } else if (update.state == updater::State::kFailed) {
    banner_text = "Update failed: " + update.message;
    banner = banner_text.c_str();
    update_button = "RETRY";
  }
  if (banner) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.12f, 0.28f, 0.52f, 1));
    ImGui::BeginChild("update", ImVec2(0, ImGui::GetFrameHeightWithSpacing() + 8 * scale),
                      ImGuiChildFlags_None);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(banner);
    if (update_button) {
      ImGui::SameLine(ImGui::GetContentRegionMax().x - 80 * scale);
      if (ImGui::Button(update_button, ImVec2(80 * scale, 0))) updater::Install();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
  }

  ImGui::BeginChild("tabs", ImVec2(0, -footer));
  if (ImGui::BeginTabBar("tabs")) {
    std::vector<std::string> tabs;
    for (const Setting& s : kSettings) {
      if (tabs.empty() || tabs.back() != s.tab) tabs.push_back(s.tab);
    }
    for (const std::string& tab : tabs) {
      if (ImGui::BeginTabItem(tab.c_str())) {
        ImGui::Spacing();
        for (const Setting& s : kSettings) {
          if (tab == s.tab) SettingRow(s, column, width);
        }
        if (tab == "Game") {
          ImGui::Spacing();
          ImGui::Separator();
          ImGui::Spacing();
          if (!g_roster_status.empty()) {
            ImGui::TextWrapped("%s", g_roster_status.c_str());
          } else if (RosterInstalled()) {
            ImGui::TextWrapped("Custom roster is installed. Play uses it when the box beside Play is on.");
          } else {
            ImGui::TextWrapped("Play downloads the custom roster when that box is on.");
          }
        }
        ImGui::EndTabItem();
      }
    }
    ImGui::EndTabBar();
  }
  ImGui::EndChild();

  ImGui::Separator();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted("Extra arguments");
  ImGui::SameLine(column + ImGui::GetStyle().WindowPadding.x);
  InputString("##args", g_args, -FLT_MIN);
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
    ImGui::SetTooltip("Passed to nhl3on3 as-is, for example --log_fps=true --latency_probe=true");
  }

  ImGui::Checkbox("Play with custom roster", &g_custom_roster);
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
    ImGui::SetTooltip("On by default. Play downloads the hosted custom roster,\n"
                      "then starts the game with that pack. Uncheck to play stock.");
  }

  const ImVec2 button(80 * scale, 0);
  if (ImGui::Button("Defaults", button)) {
    for (const Setting& s : kSettings) g_values[s.key] = s.default_value;
    g_args.clear();
    g_custom_roster = true;
  }
  const float right = ImGui::GetContentRegionMax().x;
  ImGui::SameLine(right - button.x * 2 - 10 * scale - ImGui::GetStyle().ItemSpacing.x);
  std::string error;
  if (ImGui::Button("Save", button) && !Save(error)) {
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "NHL 3 on 3 Arcade", error.c_str(), window);
  }
  ImGui::SameLine();
  ImGui::BeginDisabled(updating);
  if (ImGui::Button("Play", ImVec2(button.x + 10 * scale, 0)) ||
      (!updating && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                     ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false)))) {
    if (Play(error)) {
      keep_open = false;
    } else {
      SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "NHL 3 on 3 Arcade", error.c_str(), window);
    }
  }
  ImGui::EndDisabled();
  ImGui::End();
  return keep_open;
}

void LoadFont(float size) {
  ImGuiIO& io = ImGui::GetIO();
  for (const char* path : {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf",
                           "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                           "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                           "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
                           "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"}) {
    std::error_code ec;
    if (fs::is_regular_file(path, ec) && io.Fonts->AddFontFromFileTTF(path, size)) return;
  }
  io.Fonts->AddFontDefault();
}

}  // namespace

int main(int, char**) {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }
  const char* base = SDL_GetBasePath();
  g_dir = base ? fs::path(base) : fs::current_path();
  g_exe = g_dir / "nhl3on3";
  const char* recomp = std::getenv("RECOMPLAUNCHER");
  g_recomp = recomp && *recomp;
  const char* data = std::getenv("RECOMPLAUNCHER_DATA");
  const fs::path data_dir = (data && *data) ? fs::path(data) : g_dir;
  std::error_code data_ec;
  fs::create_directories(data_dir, data_ec);
  g_config = data_dir / "nhl3on3.toml";
  g_args_path = data_dir / "nhl3on3_launcher_args.txt";
  g_roster_root = data_dir;
  Load();
  if (RosterInstalled()) {
    g_roster_status = "Custom roster is installed.";
  }

  float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
  if (scale <= 0) scale = 1;

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGui::GetIO().IniFilename = nullptr;
  ImGui::StyleColorsDark();
  ImGuiStyle& style = ImGui::GetStyle();
  style.ScaleAllSizes(scale);
  style.FontScaleDpi = scale;
  style.FrameRounding = 3 * scale;
  style.WindowPadding = ImVec2(12 * scale, 10 * scale);
  style.ItemSpacing = ImVec2(8 * scale, 8 * scale);
  LoadFont(16);

  std::string error;
  if (!launcher_window::Open("NHL 3 on 3 Arcade", int(490 * scale), int(510 * scale), error)) {
    std::fprintf(stderr, "%s\n", error.c_str());
    error = "The launcher couldn't start: " + error +
            "\n\nYou can still edit nhl3on3.toml by hand and run nhl3on3 directly.";
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "NHL 3 on 3 Arcade", error.c_str(), nullptr);
    launcher_window::Close();
    ImGui::DestroyContext();
    SDL_Quit();
    return 1;
  }
  SDL_Window* window = launcher_window::Get();
  if (!g_recomp) updater::Start(g_dir);

  bool running = true;
  while (running) {
    SDL_Event event;
    SDL_WaitEventTimeout(nullptr, 100);
    while (SDL_PollEvent(&event)) {
      ImGui_ImplSDL3_ProcessEvent(&event);
      if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        running = false;
      }
    }
    launcher_window::BeginFrame();
    running = Frame(window) && running;
    launcher_window::EndFrame();
  }

  updater::Shutdown();
  launcher_window::Close();
  ImGui::DestroyContext();
  SDL_Quit();
  if (g_relaunch) {
    const fs::path launcher = g_dir / "nhl3on3-launcher";
    if (chdir(g_dir.c_str()) == 0) {
      execl(launcher.c_str(), launcher.c_str(), static_cast<char*>(nullptr));
    }
    std::fprintf(stderr, "Updated. Start %s again.\n", launcher.c_str());
    return 1;
  }
  return 0;
}
