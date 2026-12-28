// Asks for the online gamertag before the game starts, for players whose
// launcher has no text fields (RecompLauncher). Works with a keyboard, a mouse
// or touch screen, or a controller:
//   nhl3on3-username <name to start with> <file the chosen name is written to>
// Exits with 0 when a name was chosen; the game keeps its own otherwise.

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "nhl3on3_launcher_window.h"

namespace {

constexpr size_t kMaxLength = 15;
// Without any input for this long, the name shown is taken and the game starts.
constexpr Uint64 kIdleMs = 120000;

enum class Result { kNone, kAccept, kCancel };

std::string g_name;
bool g_shift = true;

// The lobby's text protocol splits on most other characters.
bool Allowed(char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' ||
         c == '_';
}

void Type(char c) {
  if (c == ' ') {
    c = '_';
  }
  if (Allowed(c) && g_name.size() < kMaxLength) {
    g_name += c;
    g_shift = false;
  }
}

void Erase() {
  if (!g_name.empty()) {
    g_name.pop_back();
  }
  g_shift = g_name.empty();
}

Result OnEvent(const SDL_Event& event) {
  switch (event.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      return Result::kCancel;
    case SDL_EVENT_TEXT_INPUT:
      for (const char c : std::string_view(event.text.text)) {
        Type(c);
      }
      break;
    case SDL_EVENT_KEY_DOWN:
      if (event.key.key == SDLK_BACKSPACE) {
        Erase();
      } else if ((event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER) &&
                 !event.key.repeat && !g_name.empty()) {
        return Result::kAccept;
      } else if (event.key.key == SDLK_ESCAPE) {
        return Result::kCancel;
      }
      break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      if (event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST) {
        Erase();
      } else if (event.gbutton.button == SDL_GAMEPAD_BUTTON_NORTH) {
        g_shift = !g_shift;
      } else if (event.gbutton.button == SDL_GAMEPAD_BUTTON_START && !g_name.empty()) {
        return Result::kAccept;
      }
      break;
    default:
      break;
  }
  return Result::kNone;
}

bool IsInput(const SDL_Event& event) {
  return (event.type >= SDL_EVENT_KEY_DOWN && event.type <= SDL_EVENT_TEXT_INPUT) ||
         event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_FINGER_DOWN ||
         event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
}

Result Frame(float scale) {
  Result result = Result::kNone;
  const ImGuiViewport* view = ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(view->Pos);
  ImGui::SetNextWindowSize(view->Size);
  ImGui::Begin("Username", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground);
  ImGui::TextUnformatted("Online username");
  ImGui::PushFont(nullptr, 34);
  ImGui::Text("%s_", g_name.c_str());
  ImGui::PopFont();
  ImGui::TextDisabled("What other players see. Up to %d letters, digits, - or _",
                      int(kMaxLength));
  ImGui::Spacing();

  constexpr int kColumns = 10;
  const float gap = ImGui::GetStyle().ItemSpacing.x;
  const float width = (ImGui::GetContentRegionAvail().x - gap * (kColumns - 1)) / kColumns;
  const ImVec2 key(width, 44 * scale);
  int column = 0;
  for (const char c : std::string_view("1234567890QWERTYUIOPASDFGHJKL-ZXCVBNM_")) {
    if (column % kColumns != 0) {
      ImGui::SameLine();
    }
    const char shown = !g_shift && c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
    // The id stays the same when the case changes, or the controller's
    // selection would be lost.
    const char label[] = {shown, '#', '#', '#', c, 0};
    if (ImGui::Button(label, key)) {
      Type(shown);
    }
    if (c == 'Q' && ImGui::IsWindowAppearing()) {
      ImGui::SetItemDefaultFocus();
      ImGui::SetNavCursorVisible(true);
    }
    ++column;
  }
  ImGui::SameLine();
  if (ImGui::Button("Shift", key)) {
    g_shift = !g_shift;
  }
  ImGui::SameLine();
  if (ImGui::Button("Del", key)) {
    Erase();
  }
  ImGui::Spacing();
  ImGui::BeginDisabled(g_name.empty());
  if (ImGui::Button("OK, start the game", ImVec2(-1, 44 * scale))) {
    result = Result::kAccept;
  }
  ImGui::EndDisabled();
  ImGui::TextDisabled("Controller: A types, B deletes, Y shift, Start is OK");
  ImGui::End();
  return result;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: nhl3on3-username <name> <output file>\n");
    return 2;
  }
  for (const char c : std::string_view(argv[1])) {
    Type(c);
  }
  g_shift = g_name.empty();
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }
  // Without controllers the window still works.
  if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
    std::fprintf(stderr, "no controllers: %s\n", SDL_GetError());
  }
  float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
  if (scale <= 0) {
    scale = 1;
  }
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGui::GetIO().IniFilename = nullptr;
  ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
  ImGui::StyleColorsDark();
  ImGuiStyle& style = ImGui::GetStyle();
  style.ScaleAllSizes(scale);
  style.FontSizeBase = 18;
  style.FontScaleDpi = scale;
  style.FrameRounding = 3 * scale;
  style.WindowPadding = ImVec2(16 * scale, 12 * scale);
  style.ItemSpacing = ImVec2(8 * scale, 8 * scale);

  std::string error;
  Result result = Result::kNone;
  const bool open =
      launcher_window::Open("NHL 3 on 3 Arcade", int(640 * scale), int(440 * scale), error);
  if (open) {
    SDL_Window* window = launcher_window::Get();
    SDL_RaiseWindow(window);
    SDL_StartTextInput(window);
    Uint64 last_input = SDL_GetTicks();
    while (result == Result::kNone) {
      SDL_Event event;
      SDL_WaitEventTimeout(nullptr, 16);
      while (result == Result::kNone && SDL_PollEvent(&event)) {
        ImGui_ImplSDL3_ProcessEvent(&event);
        if (IsInput(event)) {
          last_input = SDL_GetTicks();
        }
        result = OnEvent(event);
      }
      if (result != Result::kNone) {
        break;
      }
      if (SDL_GetTicks() - last_input > kIdleMs) {
        result = g_name.empty() ? Result::kCancel : Result::kAccept;
        break;
      }
      launcher_window::BeginFrame();
      result = Frame(scale);
      launcher_window::EndFrame();
    }
  } else {
    std::fprintf(stderr, "%s\n", error.c_str());
  }
  launcher_window::Close();
  ImGui::DestroyContext();
  SDL_Quit();
  if (result != Result::kAccept) {
    return 1;
  }
  std::ofstream out(std::filesystem::path(reinterpret_cast<const char8_t*>(argv[2])),
                    std::ios::binary | std::ios::trunc);
  out << g_name;
  out.flush();
  return out ? 0 : 1;
}
