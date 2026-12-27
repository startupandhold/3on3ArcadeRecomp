#include "nhl3on3_config.h"

#include <array>
#include <string>
#include <string_view>

#include <rex/logging/log_category.h>

namespace nhl3on3 {

Config& GetConfig() {
  static Config config;
  return config;
}

void RegisterConfig(rex::SettingsRegistry& registry) {
  if (auto registered = registry.Register(GetConfig()); !registered) {
    REXLOG_ERROR("[config] could not register the nhl3on3 settings");
    return;
  }
  // Releases before the 0.14 SDK kept every setting at the top of nhl3on3.toml.
  constexpr std::array<std::string_view, 59> kFlatNames = {
    "aspect_ratio",
    "ultrawide_fov",
    "portrait_camera",
    "classic_tilt",
    "classic_zoom",
    "topdown_direction",
    "topdown_tilt",
    "topdown_roof_height",
    "camera_probe",
    "topdown_zoom",
    "fps_cap",
    "log_fps",
    "latency_probe",
    "render_quality",
    "dist_trace",
    "dist_trace_bytes",
    "dist_mode",
    "goalie_test",
    "goalie_camera",
    "goalie_cam_tune",
    "goalie_cam_pose",
    "guest_log",
    "guest_log_backtrace",
    "lockstep_lead",
    "relay_timing",
    "lockstep_relay",
    "online",
    "online_server",
    "online_ip",
    "online_xuid",
    "online_gamertag",
    "online_local_users",
    "team_play",
    "online_tunnel",
    "online_service_port",
    "remote_pad_port",
    "game_settings",
    "restore_game_settings",
    "play_goalie",
    "skip_intro",
    "custom_roster",
    "menu_renames",
    "log_ui_text",
    "log_ui_trace",
    "vr",
    "vr_scale",
    "vr_table_distance",
    "vr_table_height",
    "vr_screen_distance",
    "vr_screen_width",
    "vr_hud_scale",
    "vr_frame_lag",
    "draw_trace",
    "native_renderer",
    "native_renderer_api",
    "ultrawide_ui_16x9",
    "portrait_ui_position",
    "ultrawide_ui_shaders",
    "player_slot"};
  for (const std::string_view name : kFlatNames) {
    registry.AddAlias(name, std::string("nhl3on3.") + std::string(name));
  }
  // Names the launcher and older config files use for SDK settings.
  registry.AddAlias("vsync", "gpu.vsync");
  registry.AddAlias("native_2x_msaa", "gpu.xenos.native_2x_msaa");
  registry.AddAlias("anisotropic_override", "gpu.anisotropic_override");
  registry.AddAlias("fullscreen", "ui.fullscreen");
  registry.AddAlias("window_width", "ui.window_width");
  registry.AddAlias("window_height", "ui.window_height");
  registry.AddAlias("monitor", "ui.monitor");
  registry.AddAlias("audio_mute", "apu.mute");
}

}  // namespace nhl3on3
