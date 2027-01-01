// NHL 3 on 3 launcher (SDL3 + Dear ImGui): edits nhl3on3.toml beside the game
// and starts it. Every setting with a known set of values is picked from a
// list; a value the list doesn't have (typed into the file by hand) is shown
// as "Custom" and kept. Lines in the file that the launcher doesn't manage
// are kept as they are, and settings left at their defaults are omitted.
// It also installs the custom roster and updates the whole folder from the
// latest GitHub release.

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_sdl3.h"
#include "nhl3on3_launcher_platform.h"
#include "nhl3on3_launcher_window.h"
#include "nhl3on3_updater.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "../thirdparty/stb_image.h"

namespace fs = std::filesystem;

namespace {

// Bool: switch. Choice: list. ChoiceText: list ending in "Custom...", which
// opens a text field. Text: text field. Size: a list that sets the
// window_width / window_height pair.
enum class Kind { Bool, Choice, ChoiceText, Text, Size };
enum class Toml { Bool, Int, String };

struct Setting {
  const char* tab;
  const char* key;
  const char* label;
  Kind kind;
  Toml toml;
  const char* default_value;
  std::vector<std::pair<std::string, std::string>> choices;  // value, label
  const char* tip = "";
};

const std::vector<Setting> kSettings = {
    {"Display", "fullscreen", "Fullscreen", Kind::Bool, Toml::Bool, "true", {}},
    {"Display", "window_size", "Window size", Kind::Size, Toml::Int, "0x0",
     {{"0x0", "Default"}, {"1280x720", "1280 x 720"}, {"1600x900", "1600 x 900"},
      {"1920x1080", "1920 x 1080"}, {"2560x1440", "2560 x 1440"},
      {"1920x800", "1920 x 800 (2.4:1)"}, {"2560x1080", "2560 x 1080 (21:9)"},
      {"3440x1440", "3440 x 1440 (21:9)"}, {"3840x1600", "3840 x 1600 (2.4:1)"},
      {"720x1280", "720 x 1280 (portrait)"}},
     "The window's size at startup when fullscreen is off."},
    {"Display", "monitor", "Monitor", Kind::Choice, Toml::Int, "0",
     {{"0", "Default"}, {"1", "Monitor 1 (primary)"}, {"2", "Monitor 2"}, {"3", "Monitor 3"},
      {"4", "Monitor 4"}}},
    {"Display", "aspect_ratio", "Aspect ratio", Kind::Choice, Toml::String, "16:9",
     {{"auto", "Match my display"}, {"16:9", "16:9"}, {"16:10", "16:10"}, {"4:3", "4:3"},
      {"21:9", "21:9 (ultrawide)"}, {"2.4:1", "2.4:1 (3840 x 1600)"},
      {"32:9", "32:9 (super ultrawide)"}, {"9:16", "9:16 (portrait)"},
      {"9:21", "9:21 (tall portrait)"}},
     "Wider than 16:9 shows more of the rink at the sides; portrait shows it standing up."},
    {"Display", "portrait_camera", "Portrait camera", Kind::Choice, Toml::String, "topdown",
     {{"topdown", "Top-down (whole rink)"}, {"classic", "Classic (follows the play)"},
      {"game", "Game camera"}},
     "Portrait only. Classic is closer and more tilted, like old-school hockey games, and "
     "scrolls up and down the rink with the play."},
    {"Display", "topdown_direction", "Portrait top end", Kind::Choice, Toml::String, "auto",
     {{"auto", "Auto"}, {"reverse", "Reverse"}},
     "Portrait top-down camera only. Reverse puts the other end of the rink at the top."},
    {"Display", "portrait_ui_position", "Portrait scoreboard", Kind::Choice, Toml::String, "top",
     {{"top", "Top"}, {"center", "Center"}, {"bottom", "Bottom"}},
     "Where the scoreboard and menus sit in a portrait picture."},
    {"Display", "fps_cap", "Frame rate limit", Kind::Choice, Toml::String, "60",
     {{"60", "60 fps (original)"}, {"72", "72 fps"}, {"75", "75 fps"}, {"90", "90 fps"},
      {"120", "120 fps"}, {"144", "144 fps"}, {"165", "165 fps"}, {"180", "180 fps"},
      {"200", "200 fps"}, {"240", "240 fps"}, {"360", "360 fps"},
      {"display", "Match my display"}, {"unlocked", "Unlimited"}},
     "Matches run at half this rate or less."},
    {"Display", "vsync", "VSync", Kind::Bool, Toml::Bool, "true", {},
     "Stops the picture from tearing. Off has slightly lower latency, but may tear without a "
     "G-Sync or FreeSync display."},

    {"Graphics", "render_quality", "Internal resolution", Kind::Choice, Toml::String, "",
     {{"", "720p (original)"}, {"2x", "1440p (2x)"}, {"3x", "2160p (3x)"}},
     "Higher is sharper and needs a faster graphics card."},
    {"Graphics", "anisotropic_override", "Texture filtering", Kind::Choice, Toml::Int, "3",
     {{"-1", "Game default"}, {"0", "Off"}, {"1", "1x"}, {"2", "2x"}, {"3", "4x"}, {"4", "8x"},
      {"5", "16x"}},
     "Anisotropic filtering: keeps the ice and boards sharp in the distance."},
    {"Graphics", "native_2x_msaa", "Smooth edges (2x MSAA)", Kind::Bool, Toml::Bool, "true", {}},
    {"Graphics", "native_renderer_api", "Graphics API", Kind::Choice, Toml::String, "auto",
     {{"auto", "Auto"}, {"d3d12", "Direct3D 12"}, {"vulkan", "Vulkan"}},
     "Auto picks Direct3D 12 on Windows and Vulkan elsewhere."},
    {"Graphics", "legacy_renderer", "Legacy renderer", Kind::Bool, Toml::Bool, "false", {},
     "An older, slower renderer, 16:9 only. Turn it on only if the normal one has problems."},

    {"Game", "custom_roster", "Custom roster", Kind::Bool, Toml::Bool, "true", {},
     "Play downloads the latest custom roster first. Off plays the original arcade roster."},
    {"Game", "skip_intro", "Skip intro movie", Kind::Bool, Toml::Bool, "true", {}},
    {"Game", "audio_mute", "Mute audio", Kind::Bool, Toml::Bool, "false", {}},
#if defined(_WIN32)
    {"Game", "input_backend", "Controller input", Kind::Choice, Toml::String, "sdl",
     {{"sdl", "SDL (all controllers)"}, {"xinput", "XInput (Xbox controllers)"}}},
#endif
    {"Game", "mnk_mode", "Keyboard as controller", Kind::Bool, Toml::Bool, "false", {}},
    {"Game", "vr", "VR headset (OpenXR)", Kind::Bool, Toml::Bool, "false", {},
     "Windows only. Matches on a table rink you can walk around, menus on a virtual screen. "
     "Press both sticks or F9 to recenter."},

    {"Online", "online", "Online play", Kind::Bool, Toml::Bool, "false", {}},
    {"Online", "online_gamertag", "Gamertag", Kind::Text, Toml::String, "", {},
     "The name other players see, up to 15 characters."},
    {"Online", "online_server", "Server", Kind::ChoiceText, Toml::String, "nhl3on3-turtle.fly.dev",
     {{"nhl3on3-turtle.fly.dev", "Public server"}},
     "Pick Custom to enter the host name or IP address of another server."},
    {"Online", "online_tunnel", "Connection", Kind::Choice, Toml::Bool, "true",
     {{"true", "Through the server"}, {"false", "Directly to players"}},
     "Through the server needs no open ports. Direct is for a LAN or VPN."},
    {"Online", "online_ip", "My address", Kind::ChoiceText, Toml::String, "",
     {{"", "Detect automatically"}},
     "Direct connections only. Pick Custom to enter a VPN address (Radmin, ZeroTier)."},
};

constexpr const char* kMarkerLine = "# Set by the NHL3on3 launcher";

fs::path g_dir, g_exe, g_config, g_args_path, g_roster_root;
std::map<std::string, std::string> g_values;  // setting key -> value
std::set<std::string> g_custom;  // ChoiceText settings showing their text field
std::string g_args;              // nhl3on3_launcher_args.txt, passed to the game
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

const Setting& Find(const std::string& key) {
  return *std::find_if(kSettings.begin(), kSettings.end(),
                       [&](const Setting& s) { return key == s.key; });
}

const std::string* ChoiceLabel(const Setting& s, const std::string& value) {
  for (const auto& [v, label] : s.choices) {
    if (v == value) return &label;
  }
  return nullptr;
}

void SetDefaults() {
  g_custom.clear();
  for (const Setting& s : kSettings) g_values[s.key] = s.default_value;
}

void Load() {
  std::map<std::string, std::string> file;
  for (const std::string& line : ReadLines(g_config)) {
    std::string key, value;
    if (ParseLine(line, key, value)) file[key] = value;
  }
  SetDefaults();
  for (const Setting& s : kSettings) {
    if (s.kind == Kind::Size) {
      const std::string w = file.count("window_width") ? file["window_width"] : "0";
      const std::string h = file.count("window_height") ? file["window_height"] : "0";
      g_values[s.key] = w + "x" + h;
    } else if (file.count(s.key)) {
      g_values[s.key] = file[s.key];
    }
    if (s.kind == Kind::ChoiceText && !ChoiceLabel(s, g_values[s.key])) g_custom.insert(s.key);
  }
  std::ifstream f(g_args_path);
  std::stringstream ss;
  ss << f.rdbuf();
  g_args = Trim(ss.str());
}

bool Save(std::string& error) {
  // Older launchers wrote these: the server now sizes team play games itself,
  // and legacy_renderer replaced native_renderer.
  std::set<std::string> managed = {"team_play", "native_renderer"};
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
    std::string value = g_values[s.key];
    if (s.kind == Kind::Text || s.kind == Kind::ChoiceText) value = Trim(value);
    if (value == s.default_value || (s.kind == Kind::ChoiceText && value.empty())) continue;
    if (s.kind == Kind::Size) {
      const size_t x = value.find('x');
      ours.push_back("window_width = " + value.substr(0, x));
      ours.push_back("window_height = " + value.substr(x + 1));
    } else {
      ours.push_back(std::string(s.key) + " = " + FormatValue(value, s.toml));
    }
  }
  if (!ours.empty()) {
    if (!lines.empty()) lines.push_back("");
    lines.push_back(kMarkerLine);
    lines.insert(lines.end(), ours.begin(), ours.end());
  }
  // Written beside the file and moved over it, so a full disk can't empty it.
  const fs::path tmp = platform::Path(platform::Utf8(g_config) + ".new");
  std::error_code ec;
  {
    std::ofstream f(tmp, std::ios::trunc);
    for (const std::string& line : lines) f << line << '\n';
    f.close();
    if (f) fs::rename(tmp, g_config, ec);
    if (!f || ec) {
      error = "Couldn't write " + platform::Utf8(g_config);
      fs::remove(tmp, ec);
      return false;
    }
  }
  if (g_args.empty()) fs::remove(g_args_path, ec);
  return true;
}

// --- Custom roster ----------------------------------------------------------

constexpr const char* kDefaultRosterUrl =
    "https://github.com/startupandhold/3on3ArcadeRecomp/releases/download/roster/NHL3on3-roster.zip";

// Installs the pack from the hosted roster release as roster/ next to the
// game, or in RecompLauncher's data folder. NHL3ON3_ROSTER_URL overrides the
// built-in URL. Only the files the game reads are kept: roster.json,
// version.txt, README.txt, headshots/*.png.
bool DownloadRoster(std::string& error) {
  std::string url = Trim(platform::Env("NHL3ON3_ROSTER_URL"));
  if (url.empty()) url = kDefaultRosterUrl;
  if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) {
    error = "The roster URL must be an http or https URL.";
    return false;
  }
  // Staged next to the install, so every move stays on one filesystem.
  const fs::path tmp = g_roster_root / "roster-download";
  const fs::path zip = tmp / "roster.zip", unpacked = tmp / "unpacked", incoming = tmp / "incoming";
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(unpacked, ec);
  fs::create_directories(incoming / "headshots", ec);
  const auto fail = [&](const std::string& message) {
    error = message;
    fs::remove_all(tmp, ec);
    return false;
  };
  if (ec) return fail("Couldn't write to " + platform::Utf8(tmp));
  if (!platform::HttpDownload(url, zip)) return fail("Couldn't download the custom roster.");
  if (!platform::Unpack(zip, unpacked)) return fail("The custom roster download is damaged.");

  const fs::path root = fs::is_directory(unpacked / "roster", ec) ? unpacked / "roster" : unpacked;
  const auto keep = [&](const fs::path& name) {
    if (fs::is_regular_file(fs::symlink_status(root / name, ec))) {
      fs::copy_file(root / name, incoming / name, fs::copy_options::overwrite_existing, ec);
    }
  };
  for (const char* name : {"roster.json", "version.txt", "README.txt"}) keep(name);
  for (const auto& entry : fs::directory_iterator(root / "headshots", ec)) {
    std::string extension = entry.path().extension().string();
    for (char& c : extension) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (extension == ".png") keep(fs::path("headshots") / entry.path().filename());
  }
  if (!fs::is_regular_file(incoming / "roster.json", ec)) {
    return fail("The custom roster download has no roster.json.");
  }

  const fs::path dest = g_roster_root / "roster", backup = g_roster_root / "roster.old";
  fs::remove_all(backup, ec);
  ec.clear();
  if (fs::exists(dest, ec)) fs::rename(dest, backup, ec);
  if (!ec) {
    fs::rename(incoming, dest, ec);
    if (ec && fs::exists(backup)) {
      std::error_code undo;
      fs::rename(backup, dest, undo);
    }
  }
  if (ec) return fail("Couldn't install the custom roster into " + platform::Utf8(dest));
  fs::remove_all(backup, ec);
  fs::remove_all(tmp, ec);
  return true;
}

bool RosterInstalled() {
  std::error_code ec;
  return fs::is_regular_file(g_roster_root / "roster" / "roster.json", ec);
}

// --- Starting the game ------------------------------------------------------

// Play downloads the roster on a thread, so the window stays alive.
std::thread g_roster_thread;
std::atomic<bool> g_roster_busy{false}, g_roster_done{false};
std::string g_roster_error;  // written by the thread before g_roster_done
std::string g_error;         // shown under the Play button

bool StartGame() { return platform::StartProgram(g_exe, g_args, g_error); }

// Returns true once the game runs and the launcher can close.
bool Play() {
  g_error.clear();
  std::error_code ec;
  if (!fs::is_regular_file(g_exe, ec)) {
    g_error = std::string(platform::kGameName) + " isn't in " + platform::Utf8(g_dir);
    return false;
  }
  if (!Save(g_error)) return false;
  if (g_values["custom_roster"] != "true") return StartGame();
  g_roster_busy = true;
  g_roster_done = false;
  g_roster_thread = std::thread([] {
    g_roster_error.clear();
    // A failed refresh keeps the installed pack.
    if (DownloadRoster(g_roster_error) || RosterInstalled()) g_roster_error.clear();
    g_roster_done = true;
  });
  return false;
}

// The roster thread's result, once per frame.
bool PollRoster() {
  if (!g_roster_busy || !g_roster_done) return false;
  g_roster_thread.join();
  g_roster_busy = false;
  if (!g_roster_error.empty()) {
    g_error = g_roster_error + " Turn off Custom roster (Settings, Game) to play without it.";
    return false;
  }
  return StartGame();
}

// --- Window -----------------------------------------------------------------

constexpr int kWidth = 1000, kHeight = 600, kArtWidth = 400;

// Arena dark, ice white, and the rink's red line and blue lines.
constexpr ImU32 Rgb(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
constexpr ImU32 kBack = Rgb(10, 20, 34), kFrame = Rgb(27, 48, 80), kFrameHover = Rgb(38, 66, 106);
constexpr ImU32 kText = Rgb(238, 244, 250), kMuted = Rgb(141, 162, 186), kIce = Rgb(150, 205, 255);
constexpr ImU32 kRed = Rgb(215, 38, 61), kRedHover = Rgb(236, 58, 82);
constexpr ImU32 kBlue = Rgb(31, 111, 209), kBlueHover = Rgb(58, 134, 230);

enum class Page { kHome, kSettings };
Page g_page = Page::kHome;
std::string g_tab = "Display";
bool g_focus = true;  // put the keyboard / controller focus on the page's first item
float g_scale = 1;
ImFont* g_title_font = nullptr;

ImFont* AddFont(std::initializer_list<const char*> paths) {
  for (const char* path : paths) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) continue;
    if (ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(path, 18)) return font;
  }
  return nullptr;
}

void ApplyStyle() {
  ImGuiStyle& style = ImGui::GetStyle();
  ImGui::StyleColorsDark();
  style.WindowPadding = ImVec2(28, 24);
  style.FramePadding = ImVec2(12, 7);
  style.ItemSpacing = ImVec2(10, 9);
  style.FrameRounding = style.PopupRounding = style.TabRounding = 5;
  style.ScrollbarRounding = 6;
  style.ScrollbarSize = 12;
  style.WindowBorderSize = 0;
  style.ScaleAllSizes(g_scale);
  style.FontScaleDpi = g_scale;
  const auto set = [&](std::initializer_list<ImGuiCol> slots, ImU32 color) {
    for (const ImGuiCol slot : slots) style.Colors[slot] = ImGui::ColorConvertU32ToFloat4(color);
  };
  set({ImGuiCol_Text}, kText);
  set({ImGuiCol_TextDisabled}, kMuted);
  set({ImGuiCol_WindowBg}, kBack);
  set({ImGuiCol_PopupBg}, Rgb(18, 34, 58));
  set({ImGuiCol_Button, ImGuiCol_FrameBg, ImGuiCol_Header}, kFrame);
  set({ImGuiCol_ButtonHovered, ImGuiCol_FrameBgHovered, ImGuiCol_HeaderHovered}, kFrameHover);
  set({ImGuiCol_ButtonActive, ImGuiCol_FrameBgActive, ImGuiCol_HeaderActive}, kBlue);
  set({ImGuiCol_NavCursor, ImGuiCol_CheckMark}, kIce);
  set({ImGuiCol_Border, ImGuiCol_Separator}, Rgb(38, 66, 99));
}

bool ColorButton(const char* label, ImVec2 size, ImU32 color, ImU32 hover) {
  ImGui::PushStyleColor(ImGuiCol_Button, color);
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, hover);
  const bool pressed = ImGui::Button(label, size);
  ImGui::PopStyleColor(3);
  return pressed;
}

// docs/media/nhl3on3-logo.png: icon.svg without its background.
constexpr unsigned char kLogoPng[] = {
#embed "../docs/media/nhl3on3-logo.png"
};
ImTextureData g_logo;

// ImGui's renderer uploads it with the font's texture.
void LoadLogo() {
  int width = 0, height = 0, channels = 0;
  stbi_uc* pixels = stbi_load_from_memory(kLogoPng, int(sizeof(kLogoPng)), &width, &height, &channels, 4);
  if (!pixels) return;
  g_logo.Create(ImTextureFormat_RGBA32, width, height);
  std::memcpy(g_logo.GetPixels(), pixels, size_t(width) * size_t(height) * 4);
  stbi_image_free(pixels);
  g_logo.SetStatus(ImTextureStatus_WantCreate);
  ImGui::RegisterUserTexture(&g_logo);
}

// The left side: a rink seen from above, its end glowing under the logo.
void DrawArt(ImDrawList* draw, ImVec2 origin, ImVec2 size) {
  const float s = g_scale;
  const auto at = [&](float x, float y) { return ImVec2(origin.x + x * s, origin.y + y * s); };
  const ImVec2 end(origin.x + size.x, origin.y + size.y);
  draw->PushClipRect(origin, end, true);
  const ImU32 top = Rgb(28, 66, 118), low = Rgb(8, 16, 30);
  draw->AddRectFilledMultiColor(origin, end, top, Rgb(20, 46, 86), low, low);
  // Skate marks.
  const ImU32 mark = Rgb(190, 225, 255, 20);
  for (int i = 0; i < 26; ++i) {
    const float x = float((i * 137) % 400), y = float((i * 251) % 600), r = 60 + float((i * 53) % 90);
    draw->PathArcTo(at(x, y), r * s, float(i), float(i) + 0.9f, 20);
    draw->PathStroke(mark, 0, 1.5f * s);
  }
  const ImU32 board = Rgb(150, 205, 255, 70), red = Rgb(215, 38, 61, 170), blue = Rgb(58, 134, 230, 170);
  draw->AddRect(at(40, -190), at(360, 560), board, 96 * s, 0, 3 * s);
  // Goal line, crease and net.
  draw->AddLine(at(48, 486), at(352, 486), red, 2 * s);
  draw->PathArcTo(at(200, 486), 34 * s, 3.14159f, 6.28318f, 24);
  draw->PathFillConvex(Rgb(58, 134, 230, 60));
  draw->PathArcTo(at(200, 486), 34 * s, 3.14159f, 6.28318f, 24);
  draw->PathStroke(red, 0, 2 * s);
  draw->AddRect(at(182, 487), at(218, 502), Rgb(238, 244, 250, 130), 5 * s, 0, 2 * s);
  // Faceoff circles.
  for (const float x : {118.0f, 282.0f}) {
    draw->AddCircle(at(x, 390), 48 * s, red, 48, 2 * s);
    draw->AddCircleFilled(at(x, 390), 5 * s, red);
  }
  // Blue line and centre line.
  draw->AddRectFilled(at(42, 296), at(358, 304), blue);
  draw->AddRectFilled(at(42, 96), at(358, 104), red);
  draw->AddCircle(at(200, 100), 56 * s, blue, 48, 2 * s);

  if (g_logo.Status != ImTextureStatus_Destroyed && g_logo.Width > 0) {
    constexpr float kLogoWidth = 352, kLogoCentre = 236;
    const float half = kLogoWidth / 2, tall = half * float(g_logo.Height) / float(g_logo.Width);
    draw->AddImage(g_logo.GetTexRef(), at(198 - half, kLogoCentre - tall), at(198 + half, kLogoCentre + tall));
  }
  // Rink stripes along the right edge: blue, red, blue.
  const float third = size.y / 3, x = end.x - 4 * s;
  draw->AddRectFilled(ImVec2(x, origin.y), end, kBlue);
  draw->AddRectFilled(ImVec2(x, origin.y + third), ImVec2(end.x, origin.y + 2 * third), kRed);
  draw->PopClipRect();
}

// A line of news above the buttons: updates, or who else keeps the folder.
void UpdateBanner(const updater::Status& update) {
  std::string text;
  const char* button = nullptr;
  switch (update.state) {
    case updater::State::kAvailable:
      text = update.latest + " is out. You have " + update.version + ".";
      button = "Update";
      break;
    case updater::State::kDownloading:
      text = "Downloading " + update.latest + "...";
      if (update.progress >= 0) text += " " + std::to_string(int(update.progress * 100)) + "%";
      break;
    case updater::State::kInstalling:
      text = "Installing " + update.latest + "...";
      break;
    case updater::State::kFailed:
      text = "Update failed: " + update.message;
      button = "Retry";
      break;
    default:
      if (!g_recomp) return;
      text = "RecompLauncher keeps this up to date.";
  }
  const float width = ImGui::GetContentRegionAvail().x, right = 110 * g_scale;
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - (button ? right + 10 * g_scale : 0));
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(text.c_str());
  ImGui::PopTextWrapPos();
  if (button) {
    ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + width - right);
    if (ColorButton(button, ImVec2(right, 0), kBlue, kBlueHover)) updater::Install();
  }
}

// Returns true when the launcher should close.
bool HomePage(const updater::Status& update) {
  const bool updating = update.state == updater::State::kDownloading ||
                        update.state == updater::State::kInstalling;
  bool close = false;
  ImGui::TextDisabled("%s", update.version.empty() ? "Development build" : update.version.c_str());

  const ImGuiStyle& style = ImGui::GetStyle();
  const float play = 72 * g_scale, row = 44 * g_scale;
  ImGui::SetCursorPosY(200 * g_scale);
  // What Play will do, in the player's own settings.
  const auto label = [](const char* key) {
    const Setting& s = Find(key);
    const std::string* text = ChoiceLabel(s, g_values[key]);
    return text ? *text : g_values[key];
  };
  const bool fullscreen = g_values["fullscreen"] == "true";
  ImGui::TextDisabled("%s  |  %s  |  %s", fullscreen ? "Fullscreen" : "Window",
                      label("aspect_ratio").c_str(), label("fps_cap").c_str());
  ImGui::TextDisabled("Custom roster %s  |  Online play %s",
                      g_values["custom_roster"] == "true" ? "on" : "off",
                      g_values["online"] == "true" ? "on" : "off");
  ImGui::Spacing();

  ImGui::BeginDisabled(updating || g_roster_busy);
  if (g_focus) ImGui::SetKeyboardFocusHere();
  g_focus = false;
  ImGui::PushFont(g_title_font, 30);
  if (ColorButton(g_roster_busy ? "GETTING ROSTER..." : "PLAY", ImVec2(-FLT_MIN, play), kRed, kRedHover)) {
    close = Play();
  }
  ImGui::PopFont();
  const float third = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x * 2) / 3;
  if (ImGui::Button("Settings", ImVec2(third, row))) {
    g_page = Page::kSettings;
    g_focus = true;
  }
  ImGui::SameLine();
  if (ImGui::Button("Open folder", ImVec2(third, row))) {
#if defined(_WIN32)
    const std::string url = "file:///" + platform::Utf8(g_config.parent_path());
#else
    const std::string url = "file://" + platform::Utf8(g_config.parent_path());
#endif
    if (!SDL_OpenURL(url.c_str())) g_error = "Couldn't open the folder.";
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Quit", ImVec2(third, row))) close = true;
  ImGui::Spacing();
  if (!g_error.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, kRedHover);
    ImGui::TextWrapped("%s", g_error.c_str());
    ImGui::PopStyleColor();
  }
  ImGui::SetCursorPosY(ImGui::GetWindowHeight() - style.WindowPadding.y - ImGui::GetFrameHeight());
  UpdateBanner(update);
  ImGui::Dummy(ImVec2(0, 0));
  return close;
}

bool IsPortrait() {
  const std::string& value = g_values["aspect_ratio"];
  if (const size_t split = value.find_first_of(":xX"); split != std::string::npos) {
    return std::atof(value.c_str() + split + 1) > std::atof(value.c_str());
  }
  if (value != "auto") return false;
  const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
  return mode && mode->h > mode->w;
}

// Settings that would do nothing right now aren't shown.
bool Visible(const Setting& s) {
  const std::string key = s.key;
  if (key == "window_size") return g_values["fullscreen"] != "true";
  if (key == "portrait_camera" || key == "portrait_ui_position") return IsPortrait();
  if (key == "topdown_direction") return IsPortrait() && g_values["portrait_camera"] == "topdown";
  if (key == "native_renderer_api") return g_values["legacy_renderer"] != "true";
  if (key.rfind("online_", 0) == 0 && g_values["online"] != "true") return false;
  if (key == "online_ip") return g_values["online_tunnel"] != "true";
#if !defined(_WIN32)
  if (key == "vr") return false;
#endif
  return true;
}

bool InputString(const char* id, const char* hint, std::string& value, size_t max) {
  char buffer[256];
  std::snprintf(buffer, sizeof(buffer), "%s", value.c_str());
  if (!ImGui::InputTextWithHint(id, hint, buffer, std::min(sizeof(buffer), max + 1))) return false;
  value = buffer;
  return true;
}

// An on/off switch; the whole width reacts, like a list does.
bool Switch(const char* id, bool on) {
  const float height = ImGui::GetFrameHeight(), width = height * 1.9f;
  const ImVec2 pos = ImGui::GetCursorScreenPos();
  const bool pressed = ImGui::InvisibleButton(id, ImVec2(width, height), ImGuiButtonFlags_EnableNav);
  const bool hovered = ImGui::IsItemHovered() || ImGui::IsItemFocused();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float inset = 3 * g_scale, radius = height / 2;
  draw->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height),
                      on ? (hovered ? kBlueHover : kBlue) : (hovered ? kFrameHover : kFrame), radius);
  draw->AddCircleFilled(ImVec2(on ? pos.x + width - radius : pos.x + radius, pos.y + radius),
                        radius - inset, on ? Rgb(255, 255, 255) : kMuted, 32);
  ImGui::SameLine();
  ImGui::AlignTextToFramePadding();
  ImGui::TextDisabled("%s", on ? "On" : "Off");
  return pressed;
}

const Setting* g_help = nullptr;  // the setting under the mouse or the focus

void SettingRow(const Setting& s) {
  const float column = 230 * g_scale;
  const ImVec2 start = ImGui::GetCursorScreenPos();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(s.label);
  ImGui::SameLine(column);
  ImGui::PushID(s.key);
  if (g_focus) ImGui::SetKeyboardFocusHere();
  g_focus = false;
  ImGui::SetNextItemWidth(-FLT_MIN);
  std::string& value = g_values[s.key];
  bool focused = false;
  switch (s.kind) {
    case Kind::Bool:
      if (Switch("##v", value == "true")) value = value == "true" ? "false" : "true";
      break;
    case Kind::Text:
      InputString("##v", "Choose a name", value, 15);
      focused = ImGui::IsItemFocused();
      break;
    case Kind::Choice:
    case Kind::ChoiceText:
    case Kind::Size: {
      const std::string* current = g_custom.count(s.key) ? nullptr : ChoiceLabel(s, value);
      const std::string custom =
          s.kind == Kind::ChoiceText ? "Custom" : "Custom (" + value + ")";
      const bool open = ImGui::BeginCombo("##v", current ? current->c_str() : custom.c_str(),
                                          ImGuiComboFlags_HeightLarge);
      focused = !open && ImGui::IsItemFocused();
      if (open) {
        for (const auto& [v, label] : s.choices) {
          const bool selected = current && v == value;
          if (ImGui::Selectable(label.c_str(), selected)) {
            value = v;
            g_custom.erase(s.key);
          }
          if (selected) ImGui::SetItemDefaultFocus();
        }
        if (s.kind == Kind::ChoiceText) {
          if (ImGui::Selectable("Custom...", !current) && current) {
            g_custom.insert(s.key);
            value.clear();
          }
        } else if (!current) {
          ImGui::Selectable(custom.c_str(), true);
          ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
      }
      if (g_custom.count(s.key)) {
        ImGui::Dummy(ImVec2(0, 0));
        ImGui::SameLine(column);
        ImGui::SetNextItemWidth(-FLT_MIN);
        InputString("##text", "Host name or IP address", value, 250);
        focused = focused || ImGui::IsItemFocused();
      }
      break;
    }
  }
  ImGui::PopID();
  const ImVec2 end(start.x + ImGui::GetContentRegionAvail().x, ImGui::GetCursorScreenPos().y);
  if (focused || (ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(start, end))) g_help = &s;
}

void SettingsPage() {
  const ImGuiStyle& style = ImGui::GetStyle();
  std::vector<std::string> tabs;
  for (const Setting& s : kSettings) {
    if (tabs.empty() || tabs.back() != s.tab) tabs.push_back(s.tab);
  }
  size_t tab = size_t(std::find(tabs.begin(), tabs.end(), g_tab) - tabs.begin());
  if (tab >= tabs.size()) tab = 0;
  // LB / RB, and the mouse or arrows on the buttons themselves.
  if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) tab = (tab + 1) % tabs.size(), g_focus = true;
  if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) tab = (tab + tabs.size() - 1) % tabs.size(), g_focus = true;
  const float count = float(tabs.size());
  const float width = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x * (count - 1)) / count;
  for (size_t i = 0; i < tabs.size(); ++i) {
    if (i) ImGui::SameLine();
    const bool on = i == tab;
    if (ColorButton(tabs[i].c_str(), ImVec2(width, 38 * g_scale), on ? kBlue : kFrame,
                    on ? kBlueHover : kFrameHover)) {
      tab = i;
    }
  }
  g_tab = tabs[tab];
  ImGui::Spacing();

  const float button = 44 * g_scale, help = ImGui::GetTextLineHeightWithSpacing() * 2;
  g_help = nullptr;
  ImGui::BeginChild(g_tab.c_str(), ImVec2(0, -(button + help + style.ItemSpacing.y * 2)),
                    ImGuiChildFlags_NavFlattened);
  for (const Setting& s : kSettings) {
    if (g_tab == s.tab && Visible(s)) SettingRow(s);
  }
  if (g_tab == "Game" && !g_args.empty()) {
    ImGui::Spacing();
    ImGui::PushTextWrapPos(ImGui::GetContentRegionMax().x - 110 * g_scale);
    ImGui::TextDisabled("Extra arguments: %s", g_args.c_str());
    ImGui::PopTextWrapPos();
    ImGui::SameLine(ImGui::GetContentRegionMax().x - 100 * g_scale);
    if (ImGui::Button("Remove", ImVec2(100 * g_scale, 0))) g_args.clear();
  }
  ImGui::EndChild();

  ImGui::BeginChild("help", ImVec2(0, help));
  if (g_help) ImGui::PushTextWrapPos(0), ImGui::TextDisabled("%s", g_help->tip), ImGui::PopTextWrapPos();
  ImGui::EndChild();

  const float back = 170 * g_scale;
  if (ImGui::Button("Reset to defaults", ImVec2(back, button))) SetDefaults();
  ImGui::SameLine(ImGui::GetStyle().WindowPadding.x + ImGui::GetContentRegionAvail().x - back);
  const bool leave = !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) && !ImGui::IsAnyItemActive() &&
                     (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false));
  if (ColorButton("Done", ImVec2(back, button), kBlue, kBlueHover) || leave) {
    g_error.clear();
    Save(g_error);
    g_page = Page::kHome;
    g_focus = true;
  }
}

// Draws the window; returns false once the launcher should close.
bool Frame(const updater::Status& update) {
  const ImGuiViewport* viewport = ImGui::GetMainViewport();
  constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                      ImGuiWindowFlags_NoSavedSettings |
                                      ImGuiWindowFlags_NoBringToFrontOnFocus;
  const float art = kArtWidth * g_scale;
  DrawArt(ImGui::GetBackgroundDrawList(), viewport->Pos, ImVec2(art, viewport->Size.y));
  ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x + art, viewport->Pos.y));
  ImGui::SetNextWindowSize(ImVec2(viewport->Size.x - art, viewport->Size.y));
  ImGui::Begin("launcher", nullptr, kFlags);
  bool close = PollRoster();
  if (g_page == Page::kHome) {
    close = HomePage(update) || close;
  } else {
    SettingsPage();
  }
  ImGui::End();
  return !close;
}

}  // namespace

int main(int, char**) {
  SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "0");
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }
  SDL_InitSubSystem(SDL_INIT_GAMEPAD);  // only adds controller navigation
  const char* base = SDL_GetBasePath();
  g_dir = base ? platform::Path(base).parent_path() : fs::current_path();
  g_exe = g_dir / platform::kGameName;
  g_recomp = !platform::Env("RECOMPLAUNCHER").empty();
  const std::string data = platform::Env("RECOMPLAUNCHER_DATA");
  const fs::path data_dir = data.empty() ? g_dir : platform::Path(data);
  std::error_code ec;
  fs::create_directories(data_dir, ec);
  g_config = data_dir / "nhl3on3.toml";
  g_args_path = data_dir / "nhl3on3_launcher_args.txt";
  g_roster_root = data_dir;
  platform::PrepareFolder(g_dir);
  Load();
  // For screenshots: NHL3ON3_LAUNCHER_PAGE=<tab name> opens that settings tab.
  if (const std::string page = platform::Env("NHL3ON3_LAUNCHER_PAGE"); !page.empty()) {
    g_page = Page::kSettings;
    g_tab = page;
  }

  g_scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
  if (g_scale <= 0) g_scale = 1;
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
  if (!AddFont({"C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                "/usr/share/fonts/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
                "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
                "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"})) {
    io.Fonts->AddFontDefault();
  }
  g_title_font = AddFont({"C:/Windows/Fonts/seguibli.ttf", "C:/Windows/Fonts/segoeuib.ttf",
                          "/usr/share/fonts/truetype/dejavu/DejaVuSans-BoldOblique.ttf",
                          "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                          "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf",
                          "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
                          "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
                          "/usr/share/fonts/noto/NotoSans-Bold.ttf",
                          "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"});
  if (!g_title_font) g_title_font = io.Fonts->Fonts[0];
  ImGui::GetStyle().FontSizeBase = 18;
  ApplyStyle();

  std::string error;
  if (!launcher_window::Open("3 on 3 NHL Arcade", int(kWidth * g_scale), int(kHeight * g_scale), error)) {
    std::fprintf(stderr, "%s\n", error.c_str());
    launcher_window::Close();
    ImGui::DestroyContext();
    // The game itself may still run (Direct3D 12 without a Vulkan driver).
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Close"},
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Start the game"}};
    const std::string text = "The launcher window couldn't open: " + error +
                             ".\n\nStart the game with the saved settings? They are in nhl3on3.toml.";
    const SDL_MessageBoxData box = {SDL_MESSAGEBOX_ERROR, nullptr, "3 on 3 NHL Arcade", text.c_str(),
                                    2, buttons, nullptr};
    int pressed = 0;
    if (SDL_ShowMessageBox(&box, &pressed) && pressed == 1) StartGame();
    SDL_Quit();
    return 1;
  }
  LoadLogo();
  if (!g_recomp) updater::Start(g_dir);

  bool relaunch = false;
  for (bool running = true; running;) {
    SDL_Event event;
    // Busy states redraw on their own; otherwise the window sleeps until used.
    SDL_WaitEventTimeout(nullptr, 100);
    while (SDL_PollEvent(&event)) {
      ImGui_ImplSDL3_ProcessEvent(&event);
      if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        running = false;
      }
    }
    const updater::Status update = updater::Get();
    if (update.state == updater::State::kRestart) {
      relaunch = true;
      break;
    }
    launcher_window::BeginFrame();
    running = Frame(update) && running;
    launcher_window::EndFrame();
  }
  Save(error);

  updater::Shutdown();  // also stops a roster download
  if (g_roster_thread.joinable()) g_roster_thread.join();
  launcher_window::Close();
  ImGui::DestroyContext();
  SDL_Quit();
  if (relaunch && !platform::StartProgram(g_dir / platform::kLauncherName, "", error)) {
    std::fprintf(stderr, "Updated. %s Start it again.\n", error.c_str());
    return 1;
  }
  return 0;
}
