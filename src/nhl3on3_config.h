// Every setting of this project, under the "nhl3on3" scope. A setting is
// written nhl3on3.<name> on the command line and as <name> under [nhl3on3] in
// nhl3on3.toml.

#pragma once

#include <string>
#include <vector>

#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>

namespace nhl3on3 {

using rex::f64;
using rex::i32;
using rex::kRequiresRestart;
using rex::Range;

class Config : public rex::SettingOwner {
 public:
  Config() : SettingOwner("nhl3on3") {}

  // "NHL3on3/Display"
  REX_SETTING(std::string, aspect_ratio, "16:9",
        "Output aspect ratio: 16:9, 16:10, 21:9, 2.4:1, 32:9, 9:16, 9:21, auto (desktop), or "
        "W:H / WxH (for example 3440x1440). Wider than 16:9 widens the in-game "
        "camera; narrower (16:10, 4:3, portrait) makes it taller",
               kRequiresRestart);
  REX_SETTING(std::string, ultrawide_fov, "hor+",
        "How ultrawide widens the 3D view: hor+ (same height, more to the "
        "sides) or vert- (same width, less above and below). Portrait keeps "
        "the width and shows more above and below");
  REX_SETTING(std::string, portrait_camera, "topdown",
        "Match camera with a portrait aspect_ratio: topdown (fixed, looking "
        "down at the whole rink), classic (closer and more tilted, scrolling "
        "up and down the rink with the play) or game (the stock camera)");
  REX_SETTING(f64, classic_tilt, 35.0,
        "Classic portrait camera tilt away from straight down, in degrees");
  REX_SETTING(f64, classic_zoom, 0.75,
        "Classic portrait camera distance, relative to the top-down camera's "
        "(smaller is closer)");
  REX_SETTING(std::string, topdown_direction, "auto",
        "Which end of the rink is at the top of the top-down camera: auto "
        "(follows the game camera's side of the rink) or reverse (the "
        "opposite end)");
  REX_SETTING(f64, topdown_tilt, 12.0,
        "Top-down camera tilt away from straight down, in degrees");
  REX_SETTING(f64, topdown_roof_height, 20.0,
        "Top-down camera: hide everything higher than this above the ice "
        "(arena roof, scoreboard, lights), in game units (about feet). 0 "
        "shows everything");

  // "NHL3on3/Debug"
  REX_SETTING(bool, camera_probe, false,
        "Log the game camera's fields a few times in a top-down match");

  // "NHL3on3/Display"
  REX_SETTING(f64, topdown_zoom, 1.0,
        "Top-down camera distance, relative to the stock camera's at the "
        "opening face-off (smaller is closer)");
  REX_SETTING(std::string, fps_cap, "60",
        "Frame rate cap: 60 (stock), 90, 120, 144, any value 24-500, display "
        "(the display's refresh rate), or unlocked. The game paces itself on "
        "the guest vblank, which runs at this rate; vsync only stops tearing",
               kRequiresRestart);
  REX_SETTING(bool, log_fps, false,
        "Log the presented frame rate every 5 seconds");
  REX_SETTING(bool, latency_probe, false,
        "Log input and frame pipeline timing every 5 seconds: controller reads "
        "per frame, how old the newest read is when a frame is submitted, and "
        "how long the GPU thread takes to process and present each frame");
  REX_SETTING(std::string, render_quality, "",
        "Internal render scale preset: 1x (720p), 2x (1440p), 3x (2160p). "
        "Empty leaves draw_resolution_scale_x/y untouched",
               kRequiresRestart);

  // "NHL3on3/Debug"
  REX_SETTING(i32, dist_trace, 0,
        "Log every Nth lockstep input frame sent and received (0 = off)",
               Range{0, 100000});
  REX_SETTING(i32, dist_trace_bytes, 48,
        "Bytes of each input blob to dump in the dist trace",
               Range{0, 256});
  REX_SETTING(i32, dist_mode, 0,
        "Force the match's lockstep mode when the dist module is built "
        "(3 = 12-slot multi-console module, 6 = normal 1v1; 0 = game's choice)",
               Range{0, 16});
  REX_SETTING(i32, goalie_test, -1,
        "Experiment: the first player on this side (0 = blue, 1 = red) plays "
        "goalie. Every console in the match must use the same value; -1 = off",
               Range{-1, 1});
  REX_SETTING(bool, goalie_camera, false,
        "Use the Be-A-Pro goalie cameras (Goalie Low/High) when this console "
        "controls a goalie; false keeps the normal game camera");
  REX_SETTING(std::string, goalie_cam_tune, "64=23",
        "Overrides for the camera behind a human goalie, as byte offset=value "
        "pairs separated by ',' (64 = centre ice to the boards behind the "
        "camera, stock 30); empty = stock");
  REX_SETTING(std::string, goalie_cam_pose, "",
        "Added to the goalie camera's final pose as six numbers separated by "
        "',' (position x, y, z, then three angles in degrees, in the order "
        "the '[camera] goalie pose' log line shows)");
  REX_SETTING(bool, guest_log, false,
        "Log the game's built-in debug messages (online/login diagnostics)");
  REX_SETTING(std::string, guest_log_backtrace, "Disconnecting from Lobby",
        "Log the guest call stack for game messages containing this text ('|' separates alternatives)");

  // "NHL3on3/Online"
  REX_SETTING(i32, lockstep_lead, 0,
        "Client inputs sent ahead of the frames played in a relayed match "
        "(each is one input period of delay); 0 = from the measured turnaround");
  REX_SETTING(bool, relay_timing, false,
        "Log relayed match timing every 600 frames: how long the local "
        "input takes to be built into a frame and then played");
  REX_SETTING(bool, lockstep_relay, true,
        "Carry a 3+ console match's lockstep input through the host "
        "(needs --team_play)");
  REX_SETTING(bool, online, false,
        "Emulate a signed-in Xbox LIVE profile and network stack for online play",
               kRequiresRestart);
  REX_SETTING(std::string, online_server, "nhl3on3-turtle.fly.dev",
        "Host or IPv4 address of the Blaze server; all game DNS/LSP lookups "
        "resolve here",
               kRequiresRestart);
  REX_SETTING(std::string, online_ip, "",
        "IPv4 address advertised to other players (empty = detect the LAN "
        "address; set to a VPN address such as Radmin/ZeroTier to play over it)",
               kRequiresRestart);
  REX_SETTING(std::string, online_xuid, "",
        "Online XUID as 16 hex digits (empty = derived from the advertised IP)",
               kRequiresRestart);
  REX_SETTING(std::string, online_gamertag, "",
        "Gamertag shown online, up to 15 characters (empty = a random one is "
        "made and saved when online is on); "
        "each local instance needs its own",
               kRequiresRestart);
  REX_SETTING(bool, online_name_prompt, false,
        "Ask for the online gamertag when the game starts, then turn this off "
        "again (for launchers that have no text fields)");
  REX_SETTING(bool, online_camera_up, true,
        "Online, turn the view so you always attack up the screen, whichever "
        "side you are on; false shows both sides the game's own camera");
  REX_SETTING(i32, online_local_users, 1,
        "Local players signed in to LIVE (1-4), one per controller; extra "
        "players get their own XUID and a guest-style gamertag such as 'Name(1)'",
               Range{1, 4},
               kRequiresRestart);
  REX_SETTING(i32, team_play, 8,
        "Most consoles in an online team play match (3-8). Team play is the "
        "online menu's ONLINE TEAM PLAY entry (the renamed unranked quick "
        "match): the server opens a game once two players search, others "
        "join it on Select Sides, and it starts when everyone is ready. "
        "0 = off (unranked is the stock two-console game)",
               Range{0, 8},
               kRequiresRestart);
  REX_SETTING(bool, online_tunnel, true,
        "Send game traffic between players through the online server, so no "
        "ports need forwarding (needs the dedicated server, server/; falls back "
        "to direct play if it does not answer); off = connect to players directly",
               kRequiresRestart);
  REX_SETTING(i32, online_service_port, 42127,
        "Port reported for the game's Xbox LIVE service (XOnlineGetServiceInfo)",
               kRequiresRestart);

  // "NHL3on3/Input"
  REX_SETTING(i32, remote_pad_port, 0,
        "UDP port to accept controllers from tools/remote_pad.py (0 = off); "
        "each one drives the player slot it names",
               Range{0, 65535},
               kRequiresRestart);

  // "NHL3on3/General"
  REX_SETTING(std::string, game_settings, "",
        "In-game options kept between sessions, as setting id=value pairs "
        "separated by ','. Written by the game when an option is changed in "
        "its menus; empty the line to go back to the game's defaults");
  REX_SETTING(bool, restore_game_settings, true,
        "Apply game_settings at startup and record option changes into it");

  // "NHL3on3/Online"
  REX_SETTING(bool, play_goalie, false,
        "Ask to play goalie in online team play (the first player on a side to "
        "ask gets it; otherwise a side's fourth player is its goalie)");

  // "NHL3on3/General"
  REX_SETTING(bool, skip_intro, true,
        "Skip the EA Sports Freestyle intro movie at boot");
  REX_SETTING(bool, custom_roster, true,
        "Apply the custom roster pack when roster/roster.json is present. "
        "Off restores the stock arcade roster");
  REX_SETTING(std::string, menu_renames, "XBOX LIVE=ONLINE MULTIPLAYER",
        "Front-end text replacements, 'OLD=NEW' pairs separated by ';'. "
        "Matches whole localized strings exactly (they are upper case)");
  REX_SETTING(bool, log_ui_text, false,
        "Log every string the front end localizes (to find text for menu_renames)");
  REX_SETTING(bool, log_ui_trace, true,
        "Log the front-end scripts' trace() output");

  // "NHL3on3/VR"
  REX_SETTING(bool, vr, false,
        "Play in a VR headset through OpenXR (Windows, native renderer): the rink stands on a table "
        "in your room and you can walk around it, menus are on a virtual screen. Needs an OpenXR "
        "runtime (Virtual Desktop's VDXR, SteamVR or Oculus)",
               kRequiresRestart);
  REX_SETTING(f64, vr_scale, 0.025,
        "Size of the rink: metres per game unit (at 0.025 the rink is 1.2 metres long)");
  REX_SETTING(f64, vr_table_distance, 0.95,
        "How far in front of you the centre of the rink is put, in metres");
  REX_SETTING(f64, vr_table_height, 0.45,
        "How far below your eyes the ice is put, in metres");
  REX_SETTING(bool, vr_show_arena, false,
        "Show the stands and the roof around the rink too");
  REX_SETTING(f64, vr_resolution, 1.0,
        "Resolution of each eye as a multiple of what the headset asks for (0.3-2)",
               kRequiresRestart);
  REX_SETTING(f64, vr_screen_distance, 2.0,
        "Distance to the virtual screen for menus, in metres");
  REX_SETTING(f64, vr_screen_width, 2.4,
        "Width of the virtual screen for menus, in metres");
  REX_SETTING(f64, vr_hud_width, 1.6,
        "Width of the panel over the rink with the pause menu, in metres");

  // "NHL3on3/Display"
  REX_SETTING(bool, legacy_renderer, false,
        "Draw with the SDK's Xenos emulation instead of the native renderer (Direct3D 12 or Vulkan)",
        kRequiresRestart);
  REX_SETTING(std::string, native_renderer_api, "auto",
        "Graphics API of the native renderer: auto (Direct3D 12 on Windows, Vulkan elsewhere), d3d12 or vulkan",
        kRequiresRestart);

  // "NHL3on3/Debug"
  REX_SETTING(bool, draw_trace, false,
        "Log a summary of each frame's draws (shaders, viewport, render target) "
        "every 5 seconds");

  // "NHL3on3/Display"
  REX_SETTING(bool, ultrawide_ui_16x9, true,
        "With an ultrawide or portrait aspect_ratio, keep menus, HUD and movies at "
        "16:9 in the centre of the screen; only the 3D game view fills it");
  REX_SETTING(std::string, portrait_ui_position, "top",
        "With a portrait aspect_ratio and ultrawide_ui_16x9, where the 16:9 "
        "menus and HUD sit: top, center or bottom");

  // "NHL3on3/Debug"
  REX_SETTING(std::string, ultrawide_ui_shaders, "F07567B2B29BD61D,E3E21FD906F68A1C,5773DC18083C4C20",
        "Pixel shader hashes (as draw_trace logs them, separated by ',') whose "
        "full-frame draws are 2D and kept at 16:9 by ultrawide_ui_16x9");

  // "NHL3on3/Input"
  REX_SETTING(i32, player_slot, 0,
        "Local player slot (0-3) the first controller plays as; whatever "
        "would be on that slot moves to slot 0",
               Range{0, 3});
};

Config& GetConfig();

// Names of settings at the top of nhl3on3.toml, as the launchers write them, and
// the scoped name of each.
struct FlatName {
  std::string flat, scoped;
};
const std::vector<FlatName>& FlatNames();

// Registers the settings and the flat names earlier releases wrote.
void RegisterConfig(rex::SettingsRegistry& registry);

}  // namespace nhl3on3

#define NHL3_CFG(name) (::nhl3on3::GetConfig().name.Get())
