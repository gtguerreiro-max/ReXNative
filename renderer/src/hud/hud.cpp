// ReXNative's HUD, the settings menu (hud.h). The option table, the live/start-up split and the
// configuration file writer follow PGR4Native's games/pgr4/src/pgr4_settings.cpp; the page is an
// ImGui window (From Dust's port), so it needs nothing from the game's own menus.
#include "hud/hud.h"

#include "game_layer.h"
#include "native/dlss5_looks.h"
#include "native/legacy_names.h"
#include "native/overlay.h"
#include "native/renderer.h"
#include "native/snapshot.h"

#include <imgui.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include "host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>


REXCVAR_DEFINE_BOOL(rexnative_hud_hint, true, "ReXNative",
                    "Show how to open the settings menu (Back + Start, F1; View + Menu on the "
                    "Steam Deck) for the first seconds");
REXCVAR_DEFINE_INT32(rexnative_hud_scale, 100, "ReXNative",
                     "The settings menu's text size, in percent of its normal size (26 px at 800 "
                     "lines): 100, 115 or 130 (its Display page's Menu size)")
    .range(80, 160);
REXCVAR_DEFINE_INT32(rexnative_hud_fps, 0, "ReXNative",
                     "The frame rate and frame time in a corner while the game plays: 0 none, 1 "
                     "top left, 2 top right (the settings menu's FPS counter)")
    .range(0, 2);
REXCVAR_DEFINE_INT32(rexnative_gpu_floor, 1000, "ReXNative",
                     "The Steam Deck's GPU clock while the game plays: kept at this many MHz or "
                     "more, 0 for SteamOS's automatic clock (the settings menu's GPU clock). The "
                     "game only keeps it in its settings file: deck/play.sh's watcher sets the "
                     "clock from there, at once when it changes")
    .range(0, 3000);

namespace rexnative::hud {
namespace {

// The menu's window title: the game's name (game_layer.h), then a fixed ImGui id.
const char* const kTitle = [] {
  static const std::string title = std::string(rexnative::game::kGameName) + " settings##rexnative_hud";
  return title.c_str();
}();

using rexnative::NativeRenderer;

struct Choice {
  std::string label;
  std::string value;
};

// One cvar's value for a choice; `text` values are TOML strings in the configuration file.
struct Assignment {
  std::string_view cvar;
  std::string value;
  bool text = false;
};
using Assignments = std::vector<Assignment>;

struct Option {
  std::string_view page, id, label;
  std::vector<Choice> choices;
  bool restart;                                  // taken at start-up only
  std::string (*read)();                         // the value running now
  Assignments (*assign)(const std::string& v);   // its cvars
  void (*applied)() = nullptr;                   // after a live option's cvars were set
  const char* help = nullptr;
  bool (*shown)() = nullptr;                     // null: always; false hides the row
};

std::string Flag(std::string_view cvar) { return rex::cvar::GetFlagByName(cvar); }
int FlagInt(std::string_view cvar) { return std::atoi(Flag(cvar).c_str()); }

const std::vector<Option>& Options();
const Option& Find(std::string_view id) { return *std::ranges::find(Options(), id, &Option::id); }

// The choice whose value is nearest the number `n`.
std::string Nearest(const Option& o, double n) {
  const auto d = [n](const Choice& c) { return std::abs(std::atof(c.value.c_str()) - n); };
  return std::ranges::min(o.choices, {}, d).value;
}

Assignments Bool(std::string_view cvar, const std::string& v) { return {{cvar, v}}; }

// NVIDIA's options (DLSS, DLSS 5) only on an NVIDIA GPU, or while the GPU is not known yet: the
// Steam Deck's 800 lines then hold the rest without scrolling.
bool NvidiaGpu() {
  const uint32_t vendor = NativeRenderer::GpuVendor();
  return vendor == 0 || vendor == 0x10DE;
}

// The display refresh the native renderer paces the frames on (60 Hz: the Steam Deck's panel
// and most displays; the frame rate choices are its divisors).
int RefreshRate() { return 60; }

bool SteamDeck();

// How many displays the desktop has (user32's GetSystemMetrics(SM_CMONITORS), without windows.h
// and its min/max macros in this file).
extern "C" __declspec(dllimport) int __stdcall GetSystemMetrics(int index);
int Displays() { return GetSystemMetrics(80 /* SM_CMONITORS */); }

// The window's size now, as "WxH" (ui.window_width/height; 0 is the video mode's).
std::string WindowSize() {
  const int w = FlagInt("ui.window_width"), h = FlagInt("ui.window_height");
  return std::to_string(w > 0 ? w : FlagInt("ui.video_mode_width")) + "x" +
         std::to_string(h > 0 ? h : FlagInt("ui.video_mode_height"));
}

std::vector<Option> MakeOptions() {
  const std::vector<Choice> on_off = {{"Off", "false"}, {"On", "true"}};
  std::vector<Option> o;
  // Which renderer draws the game: live (the renderer switch, as F9, at the next Swap) and kept
  // for the next start (rexnative.classic: the Xenos plugin from the first frame). The value is
  // the choice, which F9 keeps in step; the automatic hand-over (rexnative.auto_handover) does
  // not change it. Under vkd3d-proton too, as the window keeps ReXNative's swap chain
  // (classic_frames.h).
  o.push_back({"Display", "renderer", "Renderer",
               {{"Native (ReXNative)", "native"}, {"Classic (Xenia)", "classic"}}, false,
               [] { return std::string(Flag("rexnative_classic") == "true" ? "classic" : "native"); },
               [](const std::string& v) {
                 return Bool("rexnative_classic", v == "classic" ? "true" : "false");
               },
               [] {
                 if (NativeRenderer* r = NativeRenderer::Get())
                   r->RequestRenderer(Flag("rexnative_classic") != "true");
               },
               "Native: ReXNative, with the settings below. Classic: Xenia's renderer, for a "
               "game the native one does not draw right yet. At once, and kept."});
  // The console tells the game it is on an HDTV; on a monitor or the Steam Deck's screen that
  // signal looks dark (present.cpp, rexnative_display_monitor). Both renderers, at once.
  o.push_back({"Display", "screen", "Screen", {{"TV (console)", "tv"}, {"PC monitor", "monitor"}},
               false,
               [] { return std::string(Flag("rexnative_display_monitor") == "true" ? "monitor" : "tv"); },
               [](const std::string& v) {
                 return Bool("rexnative_display_monitor", v == "monitor" ? "true" : "false");
               },
               nullptr,
               "TV: the picture as the console sends it to an HDTV, a little dark on a monitor "
               "or the Steam Deck. PC monitor: as a console connected to a monitor shows it, "
               "lighter in the shadows. At once."});
  // The game's screen-sized surfaces (the scene, its post-processing, the front buffer) at 2x or
  // 3x (--rexnative_resolution_scale, render_targets.h), as the Xbox One X (3x) and Series S (2x)
  // run Xbox 360 games; the upscaler works at that size. At the next start. Not on the Steam Deck,
  // whose 1280x800 screen shows a 1280x720 game nearly as it is.
  o.push_back({"Picture", "resolution", "Resolution",
               {{"1x (the game's)", "1"}, {"2x", "2"}, {"3x", "3"}}, true,
               [] { return std::to_string(std::clamp(FlagInt("rexnative_resolution_scale"), 1, 3)); },
               [](const std::string& v) {
                 return Assignments{{"rexnative_resolution_scale", v}};
               },
               nullptr,
               "The game drawn at 2x or 3x its resolution (1280x720: 2560x1440 or 3840x2160), as "
               "the Xbox One X and Series do: sharper, heavier on the GPU. DLSS / FSR work at "
               "that size. After a restart.",
               [] { return !SteamDeck(); }});
  o.push_back({"Picture", "antialiasing", "Antialiasing",
               {{"Off", "1"},
                {"MSAA 2x (console)", "2"},
                {"MSAA 4x", "4"},
                {"MSAA 8x", "8"},
                {"DLSS / FSR (Upscaler)", "upscaler"}},
               false,
               [] {
                 if (Flag("rexnative_upscaler") == "true") return std::string("upscaler");
                 const int msaa = FlagInt("rexnative_msaa");
                 return msaa == 1 || msaa == 4 || msaa == 8 ? std::to_string(msaa)
                                                            : std::string("2");
               },
               [](const std::string& v) {
                 if (v == "upscaler") return Assignments{{"rexnative_upscaler", "true"}};
                 return Assignments{{"rexnative_upscaler", "false"}, {"rexnative_msaa", v}};
               },
               [] {
                 if (NativeRenderer* r = NativeRenderer::Get()) r->RequestAntialiasing();
               },
               "The 3D scene's multisampling (most games draw 2x on the console), or the "
               "upscaler's temporal anti-aliasing (its options on the Upscaler page)."});
  // Under Antialiasing, which it acts on: the upscaler off on the battery (renderer.cpp,
  // WatchBattery), a third less of the APU's power on the Steam Deck in Overlord II. Both ways at
  // the next frame; Antialiasing shows when it holds the upscaler off.
  o.push_back({"Picture", "battery_saver", "Battery saver", {{"Off", "false"}, {"On", "true"}}, false,
               [] { return Flag("rexnative_battery_saver"); },
               [](const std::string& v) { return Bool("rexnative_battery_saver", v); },
               [] {
                 if (NativeRenderer* r = NativeRenderer::Get()) r->RequestBatteryCheck();
               },
               "On the battery, the upscaler waits for the charger and the console's anti-aliasing "
               "(MSAA) takes its place: less power, the battery lasts longer (Overlord II on the "
               "Steam Deck: 4.7 W against 6.2). Off: the upscaler on the battery too. At once."});
  // The finished picture (the front buffer, the game's HUD on it) scaled to a larger window
  // (present.cpp): FSR 1 or bilinear, only when the window is larger and the output is not HDR.
  // The upscaler (FSR 4, DLSS) works earlier, on the 3D scene alone, which has the depth and motion
  // it needs. Not on the Steam Deck, whose 1280x800 screen shows a 720p game at its own size: the
  // scaling never ran there (docked to a TV, gamescope scales the Deck's picture itself).
  o.push_back({"Picture", "upscaling", "Screen scaling", {{"Bilinear", "false"}, {"AMD FSR 1", "true"}},
               false, [] { return Flag("rexnative_fsr"); },
               [](const std::string& v) { return Bool("rexnative_fsr", v); }, nullptr,
               "The finished picture (the game's resolution, its HUD on it) scaled up to a larger "
               "window: FSR 1 keeps edges sharp, bilinear is softer. FSR 4 and DLSS work earlier, "
               "on the 3D scene; for them up to the screen's size, use Resolution 2x or 3x.",
               [] { return !SteamDeck(); }});
  o.push_back({"Picture", "sharpening", "FSR sharpening",
               {{"Soft", "1"}, {"Medium", "0.5"}, {"Sharp", "0.2"}, {"Sharpest", "0"}}, false,
               [] { return Nearest(Find("sharpening"), std::atof(Flag("rexnative_fsr_sharpness").c_str())); },
               [](const std::string& v) { return Assignments{{"rexnative_fsr_sharpness", v}}; },
               nullptr, "How much FSR 1 sharpens the picture it scales up to the window (RCAS).",
               [] { return !SteamDeck() && Flag("rexnative_fsr") == "true"; }});
  // Live: the draws take it from the next frame (DrawRenderer::EndFrame).
  o.push_back({"Picture", "anisotropy", "Texture filtering",
               {{"Game's", "1"}, {"2x", "2"}, {"4x", "4"}, {"8x", "8"}, {"16x", "16"}}, false,
               [] { return Nearest(Find("anisotropy"), FlagInt("rexnative_anisotropy")); },
               [](const std::string& v) { return Assignments{{"rexnative_anisotropy", v}}; },
               nullptr, "Anisotropic filtering: sharper ground seen at grazing angles. At once."});
  std::vector<Choice> frame_rates;
  for (int n = 1; n <= 2; ++n)
    frame_rates.push_back({std::to_string(RefreshRate() / n) + " fps", std::to_string(n)});
  o.push_back({"Display", "frame_rate", "Frame rate", std::move(frame_rates), false,
               [] { return Nearest(Find("frame_rate"), FlagInt("rexnative_present_interval")); },
               [](const std::string& v) {
                 return Assignments{{"rexnative_present_interval", v}};
               },
               [] {
                 if (NativeRenderer* r = NativeRenderer::Get()) r->RequestFrameRate();
               },
               "How often a frame is shown. Whether the game itself runs faster depends on "
               "the game."});
  o.push_back({"Display", "frame_latency", "Frame latency",
               {{"Auto (1-3)", "auto"}, {"1", "1"}, {"2", "2"}, {"3", "3"}}, false,
               [] {
                 const int n = FlagInt("rexnative_frame_latency");
                 // At 2 automatic is the automatic latency's 2, which may still go to 3.
                 if (n <= 2 && Flag("rexnative_frame_latency_auto") == "true")
                   return std::string("auto");
                 return std::to_string(std::clamp(n, 1, 3));
               },
               [](const std::string& v) {
                 if (v == "auto")
                   return Assignments{{"rexnative_frame_latency", "1"},
                                      {"rexnative_frame_latency_auto", "true"}};
                 return Assignments{{"rexnative_frame_latency", v},
                                    {"rexnative_frame_latency_auto", "false"}};
               },
               nullptr,
               "Frames the game may run ahead of the screen: 1 responds soonest (the least input "
               "delay), 3 is the steadiest when the GPU is near its limit. Auto: 1, and 2 for as "
               "long as frames would miss the screen at 1. Takes effect at once."});
  // This menu's text size (--rexnative_hud_scale; BuildFrame builds the font again), as Valve
  // asks of a Steam Deck game's text: legible at 30 cm, and the player's to make larger.
  o.push_back({"Display", "menu_size", "Menu size",
               {{"Normal", "100"}, {"Large", "115"}, {"Larger", "130"}}, false,
               [] { return Nearest(Find("menu_size"), FlagInt("rexnative_hud_scale")); },
               [](const std::string& v) { return Assignments{{"rexnative_hud_scale", v}}; },
               nullptr, "The size of this menu's text. At once."});
  // A frame rate counter while the game plays (--rexnative_hud_fps, DrawFps).
  o.push_back({"Display", "fps_counter", "FPS counter",
               {{"Off", "0"}, {"Top left", "1"}, {"Top right", "2"}}, false,
               [] { return std::to_string(std::clamp(FlagInt("rexnative_hud_fps"), 0, 2)); },
               [](const std::string& v) { return Assignments{{"rexnative_hud_fps", v}}; },
               nullptr,
               "The frames a second and the time of a frame (the last half second's mean) in a "
               "corner while the game plays. At once."});
  // The Steam Deck's GPU clock floor (--rexnative_gpu_floor): the game only keeps the setting in
  // its file, which deck/play.sh's watcher reads each second and sets the clock by (Linux's
  // sysfs, out of Proton's reach). The ReXNative Manager's GPU clock switch writes the same key.
  o.push_back({"Display", "gpu_clock", "GPU clock",
               {{"Steady (1000 MHz or more)", "1000"}, {"Automatic", "0"}}, false,
               [] { return std::string(FlagInt("rexnative_gpu_floor") > 0 ? "1000" : "0"); },
               [](const std::string& v) { return Assignments{{"rexnative_gpu_floor", v}}; },
               nullptr,
               "Steady keeps the GPU at 1000 MHz or more while the game plays, so that the CPU's "
               "bursts no longer take its power in the middle of frames (45-70 ms frames before, "
               "at the same power). Automatic is SteamOS's own clock. A GPU clock set in Steam's "
               "quick menu goes first. At once.",
               [] { return SteamDeck(); }});
  // The window: ReXGlue's own settings (ui.*), which it applies at once (window_settings.cpp) and
  // which are saved in the game's configuration file as the others ([ui]). Not on the Steam Deck,
  // where gamescope shows the game on the whole screen whatever the window is.
  o.push_back({"Display", "window_mode", "Window",
               {{"Windowed", "window"}, {"Full screen", "full"}, {"Full screen (exclusive)", "exclusive"}},
               false,
               [] {
                 if (Flag("ui.fullscreen") != "true") return std::string("window");
                 return std::string(Flag("ui.fullscreen_exclusive") == "true" ? "exclusive" : "full");
               },
               [](const std::string& v) {
                 if (v == "window") return Assignments{{"ui.fullscreen", "false"}};
                 return Assignments{{"ui.fullscreen_exclusive", v == "exclusive" ? "true" : "false"},
                                    {"ui.fullscreen", "true"}};
               },
               nullptr,
               "Full screen is a borderless window over the whole display; exclusive takes the "
               "display for the game alone (switching away with Alt+Tab is slower). At once.",
               [] { return !SteamDeck(); }});
  o.push_back({"Display", "window_size", "Window size",
               {{"1280x720", "1280x720"}, {"1600x900", "1600x900"}, {"1920x1080", "1920x1080"},
                {"2560x1440", "2560x1440"}},
               false,
               [] {
                 const std::string now = WindowSize();
                 const auto& cs = Find("window_size").choices;
                 const bool listed = std::ranges::any_of(cs, [&](const Choice& c) { return c.value == now; });
                 return listed ? now : std::string("1280x720");
               },
               [](const std::string& v) {
                 const size_t x = v.find('x');
                 return Assignments{{"ui.window_width", v.substr(0, x)}, {"ui.window_height", v.substr(x + 1)}};
               },
               nullptr, "The window's size on the desktop, when the game is not full screen.",
               [] { return !SteamDeck() && Flag("ui.fullscreen") != "true"; }});
  o.push_back({"Display", "monitor", "Display",
               {{"1", "0"}, {"2", "1"}, {"3", "2"}, {"4", "3"}},
               false,
               [] { return std::to_string(std::clamp(FlagInt("ui.monitor"), 0, 3)); },
               [](const std::string& v) { return Assignments{{"ui.monitor", v}}; },
               nullptr, "Which display the game is shown on (full screen).",
               [] { return !SteamDeck() && Displays() > 1; }});
  // The scene's upscaler (upscaler.h): NVIDIA DLSS (dlss.h) or AMD FSR 4 / 3.1, the mode, and
  // FSR frame generation (frame_generation.h). They work on the scene surface (game_layer.h's
  // kSceneSurface, or learned at run time: scene.h). The live ones make the upscaler again at
  // the next frame (RequestAntialiasing); the page's first line says what runs (UpscalerStatus).
  // The upscaler itself is switched on as the Picture page's Antialiasing (one row, not two).
  const auto remake = [] {
    if (NativeRenderer* r = NativeRenderer::Get()) r->RequestAntialiasing();
  };
  o.push_back({"Upscaler", "upscaler_backend", "Upscaler type",
               {{"Automatic", "auto"}, {"NVIDIA DLSS", "dlss"}, {"AMD FSR", "fsr"}}, false,
               [] { return Flag("rexnative_upscaler_backend"); },
               [](const std::string& v) {
                 return Assignments{{"rexnative_upscaler_backend", v, true}};
               },
               remake,
               "Automatic: DLSS on an NVIDIA RTX GPU, FSR on the others (the Steam Deck, AMD, "
               "Intel). FSR runs on every GPU.",
               NvidiaGpu});
  o.push_back({"Upscaler", "fsr_version", "FSR version",
               {{"Newest", "auto"}, {"FSR 4", "4"}, {"FSR 3.1", "3"}}, false,
               [] { return Flag("rexnative_fsr_version"); },
               [](const std::string& v) { return Assignments{{"rexnative_fsr_version", v, true}}; },
               remake,
               "FSR 4 (AI, sharper) needs an AMD GPU and AMD's driver library (on the Steam Deck, "
               "GE-Proton fetches it); FSR 3.1 is lighter and runs everywhere."});
  o.push_back({"Upscaler", "upscaler_mode", "Mode",
               {{"Native AA (DLAA)", "native"},
                {"Quality", "quality"},
                {"Balanced", "balanced"},
                {"Performance", "performance"},
                {"Ultra performance", "ultra"}},
               false,
               [] {
                 // --rexnative_upscaler_mode, or the older --rexnative_dlss_mode it falls back on.
                 std::string m = Flag("rexnative_upscaler_mode");
                 if (m.empty()) m = Flag("rexnative_dlss_mode");
                 return m == "dlaa" || m.empty() ? std::string("native") : m;
               },
               [](const std::string& v) {
                 return Assignments{{"rexnative_upscaler_mode", v, true}};
               },
               remake,
               "Native AA keeps the game's resolution and only anti-aliases; the others render "
               "smaller (faster) and rebuild the picture."});
  o.push_back({"Upscaler", "frame_generation", "Frame generation",
               {{"Off", "false"}, {"AMD FSR", "true"}, {"Reprojection (experimental)", "reproj"}},
               false,
               [] {
                 if (Flag("rexnative_frame_generation") != "true") return std::string("false");
                 return std::string(Flag("rexnative_frame_generation_extrapolate") == "true"
                                        ? "reproj"
                                        : "true");
               },
               [](const std::string& v) {
                 return Assignments{{"rexnative_frame_generation", v == "false" ? "false" : "true"},
                                    {"rexnative_frame_generation_extrapolate",
                                     v == "reproj" ? "true" : "false"}};
               },
               nullptr,
               "A frame between each two of the game's, for twice the frames shown (the game at "
               "half the screen's rate: 30 for 60 on the Steam Deck). Needs the upscaler; best "
               "from 30 fps up. AMD FSR: generated between the last two frames, so each frame is "
               "shown a little later. Reprojection (experimental): the last frame moved on along "
               "its motion, so nothing waits; what it uncovers is filled from around it. Takes "
               "effect at once."});
  o.push_back({"DLSS 5", "dlss5", "DLSS 5 neural rendering", on_off, false,
               [] { return Flag("rexnative_dlss5"); },
               [](const std::string& v) { return Bool("rexnative_dlss5", v); }, nullptr,
               "NVIDIA DLSS 5 neural rendering, with the upscaler on: an RTX GPU, its driver and "
               "nvngx_dlssnr.dll (beside the executable or in the common folder).",
               NvidiaGpu});
  o.push_back({"DLSS 5", "dlss5_stage", "DLSS 5 on",
               {{"Automatic", "auto"}, {"Finished image", "front"}, {"Scene (HDR)", "scene"}},
               false,
               [] {
                 const std::string v = Flag("rexnative_dlss5_stage");
                 return v == "front" || v == "scene" ? v : std::string("auto");
               },
               [](const std::string& v) { return Assignments{{"rexnative_dlss5_stage", v, true}}; },
               nullptr,
               "Finished image: the picture as you see it, before the HUD, as the ReShade "
               "add-ons run DLSS 5. Scene: the HDR scene before the game's colour grading, which "
               "then reworks DLSS 5's light. Automatic: the finished image where the game has "
               "one before its HUD.",
               NvidiaGpu});
  // The looks (native/dlss5_looks.h): one set of DLSS 5's settings per kind of game, the game's
  // own pick by default (python -m rexnative project); live.
  std::vector<Choice> looks;
  for (const rexnative::Dlss5Look& l : rexnative::kDlss5Looks) looks.push_back({l.label, l.id});
  looks.push_back({"Custom", "custom"});
  o.push_back({"DLSS 5", "dlss5_look", "DLSS 5 look", std::move(looks), false,
               [] {
                 const std::string v = Flag("rexnative_dlss5_look");
                 return rexnative::FindDlss5Look(v) ? v : std::string("custom");
               },
               [](const std::string& v) {
                 return Assignments{{"rexnative_dlss5_look", v, true}};
               },
               nullptr,
               "Cinematic: realistic games and racing. Cinematic, 2 passes: more change, twice the cost. "
               "Natural: nearer the game's colours. Stylized: cartoon or painterly 3D, its hues "
               "kept. Cel-shaded / 2D: gentle, flat colours kept. Strong: the most change.",
               NvidiaGpu});
  o.push_back({"DLSS 5", "dlss5_intensity", "DLSS 5 intensity",
               {{"Low", "0.5"}, {"Medium", "0.75"}, {"Full", "1"}}, false,
               [] {
                 return Nearest(Find("dlss5_intensity"),
                                std::atof(Flag("rexnative_dlss5_intensity").c_str()));
               },
               [](const std::string& v) {
                 return Assignments{{"rexnative_dlss5_intensity", v}};
               },
               nullptr, "How strongly DLSS 5 changes the picture, on top of the look's own.",
               NvidiaGpu});
  o.push_back({"DLSS 5", "dlss5_strength", "DLSS 5 strength",
               {{"Gentle", "0.75"}, {"Normal", "1"}, {"Strong", "1.5"}, {"Strongest", "2"}},
               false,
               [] {
                 return Nearest(Find("dlss5_strength"),
                                std::atof(Flag("rexnative_dlss5_strength").c_str()));
               },
               [](const std::string& v) { return Assignments{{"rexnative_dlss5_strength", v}}; },
               nullptr,
               "How far the picture goes toward DLSS 5's: Strong and Strongest take its change "
               "further than the model itself goes (its intensity stops at Full).",
               NvidiaGpu});
  o.push_back({"DLSS 5", "dlss5_reuse", "DLSS 5 speed",
               {{"Every frame", "0"}, {"Every 2nd frame", "1"}, {"Every 3rd frame", "2"}}, false,
               [] { return std::to_string(std::clamp(FlagInt("rexnative_dlss5_reuse"), 0, 2)); },
               [](const std::string& v) { return Assignments{{"rexnative_dlss5_reuse", v}}; },
               nullptr,
               "How often DLSS 5 runs. Between, its last change follows the scene's motion: every "
               "2nd frame nearly halves its cost, but what the camera uncovers and the fastest "
               "surfaces show the game's picture on the frames between (best for slower games).",
               NvidiaGpu});
  o.push_back({"DLSS 5", "dlss5_mv_check", "DLSS 5 motion check", on_off, false,
               [] { return Flag("rexnative_dlss5_mv_check"); },
               [](const std::string& v) { return Bool("rexnative_dlss5_mv_check", v); }, nullptr,
               "Checks the scene's motion against the picture before DLSS 5 gets it: where a "
               "wrong vector would smear or shimmer DLSS 5's picture, it gets no motion instead.",
               NvidiaGpu});
  o.push_back({"DLSS 5", "dlss5_hold", "DLSS 5 still hold",
               {{"Off", "0"}, {"Gentle", "0.8"}, {"Strong", "0.95"}}, false,
               [] {
                 return Nearest(Find("dlss5_hold"),
                                std::atof(Flag("rexnative_dlss5_hold").c_str()));
               },
               [](const std::string& v) { return Assignments{{"rexnative_dlss5_hold", v}}; },
               nullptr,
               "Where the game's picture stands still, DLSS 5's last answer is kept: no slow "
               "drift or shimmer when the camera stops. Moving things show DLSS 5 as it is.",
               NvidiaGpu});
  o.push_back({"Developer", "occlusion", "Occlusion queries", on_off, true,
               [] { return Flag("rexnative_occlusion"); },
               [](const std::string& v) { return Bool("rexnative_occlusion", v); }, nullptr,
               "The game's visibility tests counted on the GPU. Off: everything drawn; on can "
               "hide objects for a frame in games that read results in the same frame."});
  o.push_back({"Developer", "log_level", "Log level",
               {{"Errors", "error"}, {"Warnings", "warn"}, {"Info", "info"}, {"Debug", "debug"}},
               false, [] { return Flag("log_level"); },
               [](const std::string& v) { return Assignments{{"log_level", v, true}}; },
               nullptr,
               "How much the game writes to its log (the logs folder beside the executable): Info "
               "normally, Debug for a bug report."});
  return o;
}

const std::vector<Option>& Options() {
  static const std::vector<Option> options = MakeOptions();
  return options;
}

std::mutex g_mutex;  // the configuration file
std::filesystem::path g_file;
void NoteOwnWrite();  // the settings file watch (ReloadFromFile), after a write of ours
// Start-up options chosen since the start, by id: their cvars keep the running values.
std::map<std::string_view, std::string> g_pending;

std::string Value(const Option& o) {
  if (const auto it = g_pending.find(o.id); it != g_pending.end()) return it->second;
  return o.read();
}

void Set(const Option& o, const std::string& v) {
  if (o.restart) {
    if (v == o.read())
      g_pending.erase(o.id);
    else
      g_pending[o.id] = v;
    return;
  }
  for (const Assignment& a : o.assign(v))
    if (!rex::cvar::SetFlagByName(a.cvar, a.value))
      REXLOG_ERROR("ReXNative HUD: cannot set {} to {}", a.cvar, a.value);
  if (o.applied) o.applied();
}

std::string_view Trim(std::string_view s) {
  const size_t first = s.find_first_not_of(" \t");
  if (first == std::string_view::npos) return {};
  return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

// The `# comment` ending a `name = value` line from `from` on, outside a string, with the blanks
// before it; empty without one.
std::string_view Comment(std::string_view line, size_t from) {
  char quote = 0;
  for (size_t i = from; i < line.size(); ++i) {
    const char c = line[i];
    if (quote) {
      if (c == quote && !(quote == '"' && line[i - 1] == '\\')) quote = 0;
    } else if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '#') {
      const size_t text = line.substr(0, i).find_last_not_of(" \t");
      return line.substr(text == std::string_view::npos ? 0 : text + 1);
    }
  }
  return {};
}

struct Entry {
  std::string_view name, value;
};
std::optional<Entry> Parse(std::string_view line) {
  line = Trim(line);
  const size_t eq = line.find('=');
  if (line.starts_with('#') || line.starts_with('[') || eq == std::string_view::npos) return {};
  const Entry e{Trim(line.substr(0, eq)),
                Trim(line.substr(eq + 1, line.size() - eq - 1 - Comment(line, eq + 1).size()))};
  if (e.name.empty() || e.value.empty()) return {};
  return e;
}

using Lines = std::vector<std::pair<std::string, std::string>>;

// Where a setting goes in the configuration file, as ReXGlue v0.11 writes it: its full name's
// table and key ("rexnative_occlusion" -> [rexnative] occlusion, "log_level" -> [log] level).
struct Place {
  std::string table, key;
};
Place PlaceOf(std::string_view cvar) {
  const std::string full = rexnative::settings::FullName(cvar);
  const size_t dot = full.rfind('.');
  if (dot == std::string::npos) return {"", full};
  return {full.substr(0, dot), full.substr(dot + 1)};
}

// The table a `[name]` header line opens (its comment and a quoted name allowed:
// `[log] # note`, `["log"]`), "[[name]]" for an array of tables (no setting's table, but still
// where the table before it ends), or nullopt for any other line.
std::optional<std::string> TableOf(std::string_view line) {
  line = Trim(line);
  line = Trim(line.substr(0, line.size() - Comment(line, 0).size()));
  if (!line.starts_with('[') || !line.ends_with(']')) return {};
  const bool array = line.starts_with("[[") && line.ends_with("]]") && line.size() >= 4;
  std::string name(Trim(array ? line.substr(2, line.size() - 4) : line.substr(1, line.size() - 2)));
  if (name.size() >= 2 && (name.front() == '"' || name.front() == '\'') && name.back() == name.front())
    name = name.substr(1, name.size() - 2);
  return array ? "[[" + name + "]]" : name;
}

// How many brackets a value leaves open (its strings and comment aside): a multi-line array
// (`key = [` up to its `]`) is one value, after which a line may go.
int OpenBrackets(std::string_view value) {
  value = value.substr(0, value.size() - Comment(value, 0).size());
  int depth = 0;
  char quote = 0;
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (quote) {
      if (c == quote && !(quote == '"' && i && value[i - 1] == '\\')) quote = 0;
    } else if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '[') {
      ++depth;
    } else if (c == ']') {
      --depth;
    }
  }
  return depth;
}

// `set` written into the configuration file in place. Every line that sets a cvar takes its
// value, keeping its comment: its key in its table (how ReXGlue writes the file: the Deck's
// files have [rexnative] frame_latency and [log] level), and its old flat names before the
// first table (the command line's, which older menus wrote). Without one, a cvar whose value is
// not its default gets a line at the end of its table, or a new table under the menu's comment.
// Before, only the flat names were looked for: a value the file sets in a table won at the next
// start over the flat line the menu added (or that the menu left out, a default).
bool Write(const Lines& set) {
  std::lock_guard lock(g_mutex);
  if (g_file.empty()) return false;
  std::vector<std::string> lines;
  bool crlf = false;
  {
    std::ifstream f(g_file, std::ios::binary);
    for (std::string line; std::getline(f, line);) {
      if (line.ends_with('\r')) {
        line.pop_back();
        crlf = true;
      }
      lines.push_back(std::move(line));
    }
  }
  constexpr std::string_view kAdded = "# Set in the settings menu (F1, ReXNative).";
  for (const auto& [cvar, value] : set) {
    const Place place = PlaceOf(cvar);
    const std::string full = place.table.empty() ? place.key : place.table + "." + place.key;
    const char* old = rexnative::OldNameOf(cvar);
    // The lines that set it, and the last line of its table.
    std::vector<size_t> found;
    std::optional<size_t> table_end;
    std::string table;
    // Keys before the first table that are its table's dotted keys (`log.file = ...`): a [log]
    // table after them would not parse, so the setting goes beside them.
    bool dotted_root = false;
    int depth = 0;  // brackets a multi-line array left open
    for (size_t i = 0; i < lines.size(); ++i) {
      if (depth > 0) {  // a line of the array above: the value goes on
        depth += OpenBrackets(lines[i]);
        if (table == place.table && !place.table.empty()) table_end = i;
        continue;
      }
      if (std::optional<std::string> t = TableOf(lines[i])) {
        table = std::move(*t);
        if (table == place.table) table_end = i;
        continue;
      }
      const std::optional<Entry> e = Parse(lines[i]);
      if (!e) continue;
      depth = std::max(0, OpenBrackets(e->value));
      if (table.empty() && !place.table.empty() && e->name.starts_with(place.table + "."))
        dotted_root = true;
      if (table == place.table && !place.table.empty()) table_end = i;
      const bool flat = table.empty() &&
                        (e->name == cvar || e->name == full || (old && e->name == old));
      if (flat || (table == place.table && e->name == place.key)) found.push_back(i);
    }
    for (const size_t i : found) {
      std::string& line = lines[i];
      const size_t eq = line.find('=');
      line = std::string(Trim(std::string_view(line).substr(0, eq))) + " = " + value +
             std::string(Comment(line, eq + 1));
    }
    if (!found.empty()) continue;
    const rex::cvar::FlagEntry* flag = rex::cvar::GetFlagInfo(cvar);
    if (flag && ('"' + flag->default_value + '"' == value || flag->default_value == value))
      continue;
    if (place.table.empty() || (dotted_root && !table_end)) {
      // Before the first table: a key of no table, or a dotted key beside its table's others.
      size_t at = 0;
      while (at < lines.size() && !TableOf(lines[at])) ++at;
      lines.insert(lines.begin() + std::ptrdiff_t(at), (place.table.empty() ? place.key : full) +
                                                           " = " + value);
    } else if (table_end) {
      lines.insert(lines.begin() + std::ptrdiff_t(*table_end + 1), place.key + " = " + value);
    } else {
      if (!lines.empty() && !Trim(lines.back()).empty()) lines.emplace_back();
      lines.emplace_back(kAdded);
      lines.push_back("[" + place.table + "]");
      lines.push_back(place.key + " = " + value);
    }
  }
  std::string toml;
  for (const std::string& line : lines) toml += line + (crlf ? "\r\n" : "\n");
  const std::filesystem::path temp = std::filesystem::path(g_file) += ".new";
  if (std::ofstream f(temp, std::ios::binary | std::ios::trunc); !(f << toml)) {
    REXLOG_ERROR("ReXNative HUD: cannot write {}", temp.string());
    return false;
  }
  std::error_code ec;
  std::filesystem::rename(temp, g_file, ec);
  if (ec) {
    REXLOG_ERROR("ReXNative HUD: cannot write {}: {}", g_file.string(), ec.message());
    return false;
  }
  NoteOwnWrite();
  return true;
}

void Save(const Option& o) {
  Lines lines;
  for (const Assignment& a : o.assign(Value(o)))
    lines.emplace_back(a.cvar, a.text ? '"' + std::string(a.value) + '"' : a.value);
  Write(lines);
}

// ---------------------------------------------------------------------------------------------
// The settings file changed under the running game: the ReXNative Manager's Settings on the PC or
// the Steam Deck (in place of the menu), or an editor. The overlay looks at its time about once a
// second (OverlayFrameFor, WatchFile) and the UI thread reads it again (ReloadFromFile): each of
// the menu's options it changed is set as the menu sets it, a live one at once (its settings and
// its `applied`, as a step in the menu would), one taken at start-up kept for the next start
// (marked *). A key the file no longer has goes back to its default. The menu's own writes are
// not changes (NoteOwnWrite). Before, a setting chosen in the Manager while the game ran waited
// for the next start, and the Manager's Deck page sent the whole file again to get it there.

// Settings the menu has no row for that the Manager's Settings write and the game reads at each
// frame (the frame rate limit: NativeRenderer::FrontEndLimit).
constexpr std::string_view kLiveExtras[] = {"rexnative_menu_fps"};

// The settings file's time when last read or written here (file_time ticks), and the keys
// (full names) it had then (under g_mutex): a key gone since went back to its default.
std::atomic<int64_t> g_file_time{0};
std::set<std::string> g_file_keys;
std::atomic<bool> g_reload_queued{false};

int64_t FileTime() {
  std::error_code ec;
  const auto t = std::filesystem::last_write_time(g_file, ec);
  return ec ? 0 : int64_t(t.time_since_epoch().count());
}

std::map<std::string, std::string> ReadFileValues();

// After a write of ours (under g_mutex): its time is not a change, and its keys are the file's.
void NoteOwnWrite() {
  g_file_time.store(FileTime(), std::memory_order_relaxed);
  g_file_keys.clear();
  for (const auto& [name, value] : ReadFileValues()) g_file_keys.insert(name);
}

// The file's settings: {full name: value}, a string's quotes taken off. Under g_mutex.
std::map<std::string, std::string> ReadFileValues() {
  std::map<std::string, std::string> out;
  std::ifstream f(g_file, std::ios::binary);
  std::string table;
  for (std::string line; std::getline(f, line);) {
    if (line.ends_with('\r')) line.pop_back();
    if (const auto t = TableOf(line)) {
      table = *t;
      continue;
    }
    const auto e = Parse(line);
    if (!e) continue;
    std::string value(e->value);
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
        value.back() == value.front())
      value = value.substr(1, value.size() - 2);
    out[table.empty() ? std::string(e->name) : table + "." + std::string(e->name)] = value;
  }
  return out;
}

// Two settings' values as the same: as numbers (0.2 and 0.20, 1 and 1.0) or as words (True and
// true).
bool SameValue(std::string_view a, std::string_view b) {
  char* end_a = nullptr;
  char* end_b = nullptr;
  const std::string sa(a), sb(b);
  const double na = std::strtod(sa.c_str(), &end_a), nb = std::strtod(sb.c_str(), &end_b);
  if (!sa.empty() && !sb.empty() && *end_a == 0 && *end_b == 0) return std::abs(na - nb) < 1e-6;
  return sa.size() == sb.size() &&
         std::equal(sa.begin(), sa.end(), sb.begin(), [](char x, char y) {
           return std::tolower(uint8_t(x)) == std::tolower(uint8_t(y));
         });
}

// What the file says for `cvar` now: its value, its default when the key went away since the last
// read, nullopt when the file never had it (as it was at the start).
std::optional<std::string> FileValue(const std::map<std::string, std::string>& file,
                                     const std::set<std::string>& keys_before,
                                     std::string_view cvar) {
  const std::string full = rexnative::settings::FullName(cvar);
  if (const auto it = file.find(full); it != file.end()) return it->second;
  if (!keys_before.contains(full)) return std::nullopt;
  const rex::cvar::FlagEntry* flag = rex::cvar::GetFlagInfo(cvar);
  if (!flag) return std::nullopt;
  return flag->default_value;
}

// UI thread.
void ReloadFromFile() {
  g_reload_queued.store(false, std::memory_order_relaxed);
  std::map<std::string, std::string> file;
  std::set<std::string> keys_before;
  {
    std::lock_guard lock(g_mutex);
    if (g_file.empty()) return;
    g_file_time.store(FileTime(), std::memory_order_relaxed);
    file = ReadFileValues();
    if (file.empty()) return;  // being written, or gone: the next look reads it again
    keys_before = g_file_keys;
    g_file_keys.clear();
    for (const auto& [name, value] : file) g_file_keys.insert(name);
  }
  const auto FileValue = [&](std::string_view cvar) {
    return rexnative::hud::FileValue(file, keys_before, cvar);
  };
  for (const Option& o : Options()) {
    std::vector<std::string_view> cvars;
    for (const Choice& c : o.choices)
      for (const Assignment& a : o.assign(c.value))
        if (std::ranges::find(cvars, a.cvar) == cvars.end()) cvars.push_back(a.cvar);
    std::vector<std::pair<std::string_view, std::string>> changed;
    for (const std::string_view cvar : cvars)
      if (const auto want = FileValue(cvar); want && !SameValue(*want, Flag(cvar)))
        changed.emplace_back(cvar, *want);
    if (o.restart) {
      // The choice the file makes, kept for the next start (the menu's * and its value).
      for (const Choice& c : o.choices) {
        bool all = true;
        for (const Assignment& a : o.assign(c.value)) {
          const auto have = FileValue(a.cvar);
          if (!SameValue(have ? *have : Flag(a.cvar), a.value)) {
            all = false;
            break;
          }
        }
        if (all) {
          if (c.value != Value(o)) {
            Set(o, c.value);
            REXLOG_INFO("ReXNative: {} changed in the settings file: {} after a restart", o.label,
                        c.label);
          }
          break;
        }
      }
      continue;
    }
    if (changed.empty()) continue;
    for (const auto& [cvar, value] : changed)
      if (!rex::cvar::SetFlagByName(cvar, value))
        REXLOG_WARN("ReXNative: settings file: cannot set {} to {}", cvar, value);
    if (o.applied) o.applied();
    REXLOG_INFO("ReXNative: {} changed in the settings file: {}, at once", o.label, o.read());
  }
  for (const std::string_view cvar : kLiveExtras)
    if (const auto want = FileValue(cvar); want && !SameValue(*want, Flag(cvar))) {
      rex::cvar::SetFlagByName(cvar, *want);
      REXLOG_INFO("ReXNative: {} changed in the settings file: {}, at once", cvar, *want);
    }
}

// From the overlay, at each frame presented: about once a second, whether the file's time moved
// since it was last read or written here; if so the UI thread reads it again.
void WatchFile() {
  static uint32_t frames = 0;
  if (++frames % 60 != 0 || g_file.empty()) return;
  const int64_t t = FileTime();
  if (!t || t == g_file_time.load(std::memory_order_relaxed)) return;
  if (!g_reload_queued.exchange(true) && !rexnative::host::PostToUIThread(ReloadFromFile))
    g_reload_queued.store(false);
}


// ---------------------------------------------------------------------------------------------
// The menu. Dear ImGui keeps one current context in rexruntime.dll, which ReXGlue's UI thread
// switches to its own in its window event handlers, so the menu's context is only used on the UI
// thread too: the native renderer's Swap (guest thread) asks it for a frame (CallInUIThread) and
// draws the triangles of the last one over the game (native/overlay.h). The game keeps running
// behind the menu; while it is up the game's pad reads see a neutral pad.

using rexnative::OverlayDraw;
using rexnative::OverlayFont;
using rexnative::OverlayFrame;
using rexnative::OverlayVertex;

constexpr uint16_t kPadUp = 0x0001, kPadDown = 0x0002, kPadLeft = 0x0004, kPadRight = 0x0008,
                   kPadStart = 0x0010, kPadBack = 0x0020, kPadA = 0x1000, kPadB = 0x2000,
                   kPadY = 0x8000;
constexpr uint16_t kChord = kPadStart | kPadBack;
// A lone Back or Start is held back from the game this long, in case it begins the chord.
constexpr auto kChordWait = std::chrono::milliseconds(120);
// A lone Back or Start released within kChordWait is shown to the game this long afterwards.
constexpr auto kTapReplay = std::chrono::milliseconds(100);

std::atomic<bool> g_open{false};
bool g_ready = false;  // Initialize ran (the app's UI is up)
ImGuiContext* g_context = nullptr;  // UI thread only

// The back buffer the frames are built for (guest thread -> UI thread).
std::atomic<uint32_t> g_display_width{0}, g_display_height{0};
std::atomic<bool> g_frame_queued{false};
std::mutex g_frame_mutex;
OverlayFrame g_frame;  // the last frame built, g_frame_mutex held
bool g_frame_ready = false;

std::mutex g_font_mutex;
OverlayFont g_font;

// The pads' buttons and pad 0's left stick, raw (guest thread -> UI thread).
std::atomic<uint32_t> g_pad_buttons[4];
// The game's pad reads reach FilterPad (the layer hooks XInputGetState): the chord works.
std::atomic<bool> g_pad_seen{false};
std::atomic<int32_t> g_pad_lx{0}, g_pad_ly{0};

// Makes the menu's context current for the scope (UI thread).
class Scope {
 public:
  Scope() : previous_(ImGui::GetCurrentContext()) { ImGui::SetCurrentContext(g_context); }
  ~Scope() { ImGui::SetCurrentContext(previous_); }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  ImGuiContext* previous_;
};

void Toggle() {
  const bool open = !g_open.load(std::memory_order_relaxed);
  g_open.store(open, std::memory_order_relaxed);
  REXLOG_INFO("ReXNative HUD {}", open ? "opened" : "closed");
}

// The first of the fonts found, at a size the Deck's 7" screen reads from arm's length.
void AddFont(ImGuiIO& io, float size) {
  std::filesystem::path fonts = "C:\\Windows\\Fonts";
  if (const char* windir = std::getenv("WINDIR")) fonts = std::filesystem::path(windir) / "Fonts";
  ImFontConfig config;
  config.OversampleH = 2;
  config.OversampleV = 1;
  static const ImWchar ranges[] = {0x0020, 0x00FF, 0};
  // segoeui: Windows; arial (Liberation Sans) and tahoma: Proton's and Wine's.
  for (const char* name : {"segoeui.ttf", "arial.ttf", "tahoma.ttf"}) {
    const std::filesystem::path path = fonts / name;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) continue;
    if (io.Fonts->AddFontFromFileTTF(path.string().c_str(), size, &config, ranges)) {
      REXLOG_INFO("ReXNative HUD font: {}", path.string());
      return;
    }
  }
  config.SizePixels = size;
  io.Fonts->AddFontDefault(&config);
}

// The style at 26 px text (the Deck's 800 lines); BuildFont scales it with the font.
ImGuiStyle g_base_style;
float g_font_size = 0.0f;  // the atlas's, UI thread
constexpr float kBaseFont = 26.0f;

// The atlas and the style at `size` px text, the font handed to the overlay.
void BuildFont(float size) {
  ImGuiIO& io = ImGui::GetIO();
  io.Fonts->Clear();
  AddFont(io, size);
  unsigned char* pixels = nullptr;
  int width = 0, height = 0;
  io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
  io.Fonts->SetTexID(ImTextureID(1));
  {
    std::lock_guard lock(g_font_mutex);
    g_font.rgba.assign(pixels, pixels + size_t(width) * size_t(height) * 4);
    g_font.width = uint32_t(width);
    g_font.height = uint32_t(height);
    ++g_font.version;
  }
  ImGuiStyle& style = ImGui::GetStyle();
  style = g_base_style;
  style.ScaleAllSizes(1.6f * size / kBaseFont);
  style.FontSizeBase = size;
  g_font_size = size;
}

void CreateContext() {
  g_context = ImGui::CreateContext();  // keeps ReXGlue's context current
  Scope scope;
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  io.BackendPlatformName = "rexnative_hud";
  io.BackendRendererName = "rexnative_overlay";
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
  io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
  ImGuiStyle& style = g_base_style;
  ImGui::StyleColorsDark(&style);
  style.WindowRounding = 6.0f;
  style.FrameRounding = 4.0f;
  style.WindowBorderSize = 0.0f;
  // The title on the left: its right side holds the status line (StatusLine).
  style.WindowTitleAlign = ImVec2(0.0f, 0.5f);
  ImVec4* c = style.Colors;
  // Nearly opaque: over the game's bright skies the text lost its contrast at 0.90.
  c[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.06f, 0.05f, 0.96f);
  c[ImGuiCol_TitleBgActive] = ImVec4(0.45f, 0.28f, 0.10f, 1.0f);
  c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive];
  c[ImGuiCol_Header] = ImVec4(0.55f, 0.35f, 0.12f, 0.45f);
  c[ImGuiCol_HeaderHovered] = ImVec4(0.65f, 0.42f, 0.15f, 0.70f);
  c[ImGuiCol_HeaderActive] = ImVec4(0.75f, 0.50f, 0.18f, 0.85f);
  c[ImGuiCol_NavCursor] = ImVec4(1.0f, 0.78f, 0.35f, 1.0f);
  c[ImGuiCol_Button] = c[ImGuiCol_Header];
  c[ImGuiCol_ButtonHovered] = c[ImGuiCol_HeaderHovered];
  c[ImGuiCol_ButtonActive] = c[ImGuiCol_HeaderActive];
  c[ImGuiCol_Separator] = ImVec4(0.55f, 0.40f, 0.20f, 0.6f);
  // The pages' tabs in the same browns (StyleColorsDark's are blue).
  c[ImGuiCol_Tab] = ImVec4(0.30f, 0.19f, 0.07f, 0.85f);
  c[ImGuiCol_TabHovered] = c[ImGuiCol_HeaderHovered];
  c[ImGuiCol_TabSelected] = ImVec4(0.62f, 0.39f, 0.13f, 1.0f);
  c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_NavCursor];
  c[ImGuiCol_TabDimmed] = c[ImGuiCol_Tab];
  c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabSelected];
  c[ImGuiCol_TabDimmedSelectedOverline] = c[ImGuiCol_TabSelected];
  BuildFont(kBaseFont);
}

// Left and Right (the D-pad, the left stick, the arrow keys) since the last frame: the steps of
// the focused row's value (Row), which they never reach as ImGui keys. ImGui's navigation takes
// them first, as moves: in the menu's one column ImGui 1.92 moved the focus to the row below, and
// IsKeyPressed then saw nothing. UI thread.
int g_step = 0;

// Y (the Snapshot button) pressed since the last frame. Not an ImGui key: ImGui 1.92 takes the
// gamepad's Y as ImGuiKey_NavGamepadInput, which activates the focused row as A does, so each
// snapshot also stepped the first row, the Renderer, to Classic (Halo, 2026-11-28: two snapshots
// of the Xenos plugin's frame instead of the native one the player saw). UI thread.
bool g_snapshot_pressed = false;

// The pads' buttons since the last frame as ImGui gamepad keys (Left and Right as g_step, Y as
// g_snapshot_pressed); `reset`: the ones held now (the chord that opened the menu) are not presses.
void FeedPad(ImGuiIO& io, bool reset) {
  static uint32_t fed = 0;
  static int stick = 0;  // the left stick's side past half its travel: -1, 0 or 1
  uint32_t buttons = 0;
  for (const auto& b : g_pad_buttons) buttons |= b.load(std::memory_order_relaxed);
  if (reset) {
    fed = buttons;
    g_snapshot_pressed = false;
  }
  static const std::pair<uint32_t, ImGuiKey> kKeys[] = {
      {kPadUp, ImGuiKey_GamepadDpadUp},   {kPadDown, ImGuiKey_GamepadDpadDown},
      {kPadStart, ImGuiKey_GamepadStart}, {kPadBack, ImGuiKey_GamepadBack},
      {0x0100, ImGuiKey_GamepadL1},       {0x0200, ImGuiKey_GamepadR1},
      {kPadA, ImGuiKey_GamepadFaceDown},  {kPadB, ImGuiKey_GamepadFaceRight},
      {0x4000, ImGuiKey_GamepadFaceLeft}};
  for (const auto& [bit, key] : kKeys)
    if ((buttons ^ fed) & bit) io.AddKeyEvent(key, (buttons & bit) != 0);
  const uint32_t pressed = buttons & ~fed;
  if (pressed & kPadLeft) --g_step;
  if (pressed & kPadRight) ++g_step;
  if (pressed & kPadY) g_snapshot_pressed = true;
  fed = buttons;
  // The left stick as a D-pad, past XInput's dead zone (7849 of 32767).
  const auto travel = [](int32_t v) {
    return std::clamp((std::abs(float(v)) - 7849.0f) / (32767.0f - 7849.0f), 0.0f, 1.0f);
  };
  const int32_t lx = g_pad_lx.load(), ly = g_pad_ly.load();
  const int side = travel(lx) > 0.5f ? (lx < 0 ? -1 : 1) : 0;
  if (side && side != stick && !reset) g_step += side;
  stick = side;
  // Left or Right held, on the D-pad or the stick: the value steps again after 0.4 s and then
  // every 0.12 s, as a console's menus repeat (the press itself stepped above). The keyboard's
  // arrows repeat as the system repeats keys (Key).
  // A direction already held when the menu opens (the stick that walked the player) is not a
  // press and does not repeat either, until let go: its repeat stepped the first row, the
  // Renderer, to Classic half a second after the menu opened (Halo, a snapshot on the wrong
  // renderer).
  static int held = 0;
  static bool from_open = false;
  static std::chrono::steady_clock::time_point next_step;
  const int dpad = (buttons & kPadLeft) ? -1 : (buttons & kPadRight) ? 1 : 0;
  const int now_held = dpad ? dpad : side;
  const auto now = std::chrono::steady_clock::now();
  if (reset) {
    held = now_held;
    from_open = now_held != 0;
  } else if (now_held != held) {
    held = now_held;
    from_open = false;
    next_step = now + std::chrono::milliseconds(400);
  } else if (held && !from_open && now >= next_step) {
    g_step += held;
    next_step = now + std::chrono::milliseconds(120);
  }
  const float f = travel(ly);
  io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, ly < 0 && f > 0.5f, ly < 0 ? f : 0.0f);
  io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, ly > 0 && f > 0.5f, ly > 0 ? f : 0.0f);
}

bool Pressed(std::initializer_list<ImGuiKey> keys, bool repeat = true) {
  for (ImGuiKey k : keys)
    if (ImGui::IsKeyPressed(k, repeat)) return true;
  return false;
}

// The menu's pages, a tab each, in this order (every option's page is one of them). The one shown
// is kept while the game runs (UI thread).
constexpr std::string_view kPages[] = {"Display", "Picture", "Upscaler", "DLSS 5", "Developer"};
std::string_view g_page = kPages[0];

bool Shown(const Option& o) { return !o.shown || o.shown(); }

// The Upscaler page's first line: what runs now, the upscaler and FSR version the GPU took, its
// mode and sizes.
void UpscalerLine() {
  const std::string status = NativeRenderer::UpscalerStatus();
  if (NativeRenderer::UpscalerOffOnBattery()) {
    ImGui::TextDisabled("Now: off on the battery (Battery saver, Picture page): the console's MSAA");
    return;
  }
  ImGui::TextDisabled("Now: %s", !status.empty() ? status.c_str()
                                 : Flag("rexnative_upscaler") == "true"
                                     ? "waiting for the game's 3D scene, or unavailable (see the log)"
                                     : "off (on: Picture, Antialiasing)");
}

// One option as a row: its label, and its value between arrows. Left and Right (D-pad, stick,
// keys) step the value; A, Enter or a click (a tap) step it forward, a right click back.
void Row(const Option& o, const Option** focused) {
  const std::string value = Value(o), running = o.read();
  size_t shown = 0;
  for (size_t i = 0; i < o.choices.size(); ++i)
    if (o.choices[i].value == value) shown = i;
  std::string text = o.choices[shown].label;
  if (o.restart && o.choices[shown].value != running) text += " *";
  // The upscaler chosen, held off by the Battery saver on the battery: what runs now.
  if (o.id == "antialiasing" && value == "upscaler" && NativeRenderer::UpscalerOffOnBattery())
    text += " - MSAA on the battery";
  ImGui::PushID(o.id.data(), o.id.data() + o.id.size());
  const float height = ImGui::GetFrameHeight();
  const bool clicked = ImGui::Selectable("##row", false, 0, ImVec2(0.0f, height));
  const bool is_focused = ImGui::IsItemFocused();
  const bool hovered = ImGui::IsItemHovered();
  const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
  ImDrawList* draw = ImGui::GetWindowDrawList();
  const float pad = ImGui::GetStyle().FramePadding.x;
  const float y = min.y + (height - ImGui::GetFontSize()) * 0.5f;
  draw->AddText(ImVec2(min.x + pad, y), ImGui::GetColorU32(ImGuiCol_Text),
                std::string(o.label).c_str());
  const std::string arrows = "<   " + text + "   >";
  const float w = ImGui::CalcTextSize(arrows.c_str()).x;
  draw->AddText(ImVec2(max.x - pad - w, y),
                is_focused || hovered ? IM_COL32(255, 210, 120, 255) : IM_COL32(230, 220, 200, 255),
                arrows.c_str());
  int step = 0;
  if (is_focused && g_step) {
    step = g_step < 0 ? -1 : 1;
    g_step = 0;
  }
  if (clicked) step = 1;
  if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) step = -1;
  if (step) {
    const size_t n = o.choices.size();
    const size_t next = (shown + n + (step > 0 ? 1 : n - 1)) % n;
    Set(o, o.choices[next].value);
    Save(o);
  }
  if (is_focused || (hovered && !*focused)) *focused = &o;
  ImGui::PopID();
}

// The most lines any shown option's help takes at `wrap` pixels (2 to 4): the help's space below
// the rows, kept at that so the window does not change size as the focus or the page moves (the
// Picture page's Resolution took 3 lines in a space for 2, and the window grew).
int HelpLines(float wrap) {
  static float cached_wrap = 0.0f, cached_font = 0.0f;
  static int lines = 2;
  if (wrap == cached_wrap && ImGui::GetFontSize() == cached_font) return lines;
  cached_wrap = wrap;
  cached_font = ImGui::GetFontSize();
  lines = 2;
  for (const Option& o : Options()) {
    if (!o.help || !Shown(o)) continue;
    const float h = ImGui::CalcTextSize(o.help, nullptr, false, wrap).y;
    lines = std::max(lines, int(std::lround(h / ImGui::GetTextLineHeight())));
  }
  return std::min(lines, 4);
}

// A pad button as the Xbox pad and the Steam Deck draw it, then what it does: a coloured disc with
// its letter (A green, B red, Y yellow) or a rounded box (the bumpers). With `click`, a click or
// a tap on it does the same (true); else it is only shown. One item of the footer's line.
bool Hint(const char* button, ImU32 color, bool disc, const char* action, bool click) {
  ImDrawList* d = ImGui::GetWindowDrawList();
  // The style's alpha on the colours too (the start-up hint fades out).
  const float alpha = ImGui::GetStyle().Alpha;
  const auto fade = [alpha](ImU32 c) {
    const ImU32 a = ImU32(float((c >> IM_COL32_A_SHIFT) & 0xFF) * alpha + 0.5f);
    return (c & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
  };
  color = fade(color);
  const float h = ImGui::GetFontSize();
  const ImVec2 at = ImGui::GetCursorScreenPos();
  const ImVec2 letters = ImGui::CalcTextSize(button);
  const float box = disc ? h * 1.15f : letters.x + h * 0.6f;
  const float gap = h * 0.35f;
  const float action_w = action[0] ? ImGui::CalcTextSize(action).x : 0.0f;
  const ImVec2 size(box + (action[0] ? gap + action_w : 0.0f), ImGui::GetFrameHeight());
  ImGui::PushID(button);
  bool clicked = false, hovered = false;
  if (click) {
    clicked = ImGui::InvisibleButton("##hint", size);
    hovered = ImGui::IsItemHovered();
  } else {
    ImGui::Dummy(size);
  }
  ImGui::PopID();
  const float cy = at.y + size.y * 0.5f;
  if (disc)
    d->AddCircleFilled(ImVec2(at.x + box * 0.5f, cy), box * 0.5f, color);
  else
    d->AddRectFilled(ImVec2(at.x, cy - h * 0.55f), ImVec2(at.x + box, cy + h * 0.55f), color,
                     h * 0.3f);
  d->AddText(ImVec2(at.x + (box - letters.x) * 0.5f, cy - letters.y * 0.5f),
             fade(IM_COL32(255, 255, 255, 255)), button);
  if (action[0])
    d->AddText(ImVec2(at.x + box + gap, cy - letters.y * 0.5f),
               fade(hovered ? IM_COL32(255, 210, 120, 255) : IM_COL32(230, 220, 200, 255)), action);
  return clicked;
}

// The title bar's right side: how the game runs now (the frames' recent mean) and the battery.
void StatusLine() {
  std::string text;
  if (const double ms = NativeRenderer::RecentFrameMs(); ms > 0.5)
    text = std::to_string(int(std::lround(1000.0 / ms))) + " fps   " +
           std::to_string(int(ms)) + "." + std::to_string(int(ms * 10.0) % 10) + " ms";
  if (const std::string power = NativeRenderer::PowerStatus(); !power.empty())
    text += (text.empty() ? "" : "   ·   ") + power;
  if (text.empty()) return;
  const ImGuiStyle& style = ImGui::GetStyle();
  const ImVec2 pos = ImGui::GetWindowPos();
  const float title_h = ImGui::GetFontSize() + style.FramePadding.y * 2.0f;
  const ImVec2 size = ImGui::CalcTextSize(text.c_str());
  // Left of the close button (a square of the title's height).
  const float right = pos.x + ImGui::GetWindowWidth() - title_h - style.FramePadding.x * 2.0f;
  ImGui::GetForegroundDrawList()->AddText(
      ImVec2(right - size.x, pos.y + (title_h - size.y) * 0.5f), IM_COL32(245, 225, 190, 255),
      text.c_str());
}

// The menu's window; false when it was closed.
bool DrawMenu(ImGuiIO& io, bool appearing) {
  const float width = std::min(760.0f * g_font_size / kBaseFont, io.DisplaySize.x - 40.0f);
  ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                          ImGuiCond_Always, ImVec2(0.5f, 0.5f));
  ImGui::SetNextWindowSize(ImVec2(width, 0.0f), ImGuiCond_Always);
  if (appearing) ImGui::SetNextWindowFocus();
  bool open = true;
  ImGui::Begin(kTitle, &open,
               ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                   ImGuiWindowFlags_NoSavedSettings);
  StatusLine();
  // The pages, a tab each, those with a row to show (DLSS 5 only on an NVIDIA GPU); the most rows
  // one has sizes the rows' region, so the window keeps its size from page to page.
  std::vector<std::string_view> pages;
  size_t most = 1;
  for (const std::string_view p : kPages) {
    const size_t n = size_t(std::ranges::count_if(
        Options(), [&](const Option& o) { return o.page == p && Shown(o); }));
    if (!n) continue;
    pages.push_back(p);
    most = std::max(most, n + (p == "Upscaler" ? 1 : 0));  // its first line, what runs
  }
  size_t current = size_t(std::ranges::find(pages, g_page) - pages.begin());
  if (current >= pages.size()) current = 0;
  // LB / RB (Page Up / Down, Q / E) turn the page; a click on a tab, or A on it, picks one. A tab
  // picked with SetSelected shows from the next frame: until then its page is drawn here.
  bool turned = false;
  if (Pressed({ImGuiKey_GamepadL1, ImGuiKey_PageUp, ImGuiKey_Q}, false)) {
    current = (current + pages.size() - 1) % pages.size();
    turned = true;
  } else if (Pressed({ImGuiKey_GamepadR1, ImGuiKey_PageDown, ImGuiKey_E}, false)) {
    current = (current + 1) % pages.size();
    turned = true;
  }
  if (ImGui::BeginTabBar("##pages", ImGuiTabBarFlags_NoTooltip)) {
    for (size_t i = 0; i < pages.size(); ++i) {
      const bool pick = (turned || appearing) && i == current;
      if (ImGui::BeginTabItem(std::string(pages[i]).c_str(), nullptr,
                              pick ? ImGuiTabItemFlags_SetSelected : 0)) {
        if (!turned && !appearing && i != current) {  // a click
          current = i;
          turned = true;
        }
        ImGui::EndTabItem();
      }
    }
    ImGui::EndTabBar();
  }
  g_page = pages[current];
  // The rows scroll in a region that leaves the help and the footer on the screen: the Steam
  // Deck's 800 lines (720 on a TV) may hold fewer rows than a page has. Its height at most: the
  // screen less the window's title, the tabs, padding and a margin, less what follows the rows
  // (the help's lines, the footer's line, the separators and spacing between them).
  const ImGuiStyle& style = ImGui::GetStyle();
  const int help_lines = HelpLines(ImGui::GetContentRegionAvail().x);
  const float below = style.ItemSpacing.y * 6.0f + 2.0f +
                      ImGui::GetTextLineHeightWithSpacing() * float(help_lines) +
                      ImGui::GetFrameHeight();
  const float rows_max = io.DisplaySize.y - style.WindowPadding.y * 4.0f -
                         ImGui::GetFrameHeight() * 2.0f - style.ItemSpacing.y - below;
  const float rows = std::min(float(most) * ImGui::GetFrameHeightWithSpacing(),
                              std::max(rows_max, ImGui::GetFrameHeight() * 3.0f));
  const Option* focused = nullptr;
  bool first = true;
  ImGui::BeginChild("##rows", ImVec2(0.0f, rows), ImGuiChildFlags_NavFlattened);
  if (g_page == "Upscaler") UpscalerLine();
  for (const Option& o : Options()) {
    if (o.page != g_page || !Shown(o)) continue;
    if (first && (appearing || turned)) {
      ImGui::SetKeyboardFocusHere();
      // The focus box on the first row at once: ImGui hides its cursor after a key that is not a
      // move (the page's LB / RB, the chord that opened the menu), and the pad has no hover.
      ImGui::SetNavCursorVisible(true);
    }
    first = false;
    Row(o, &focused);
  }
  g_step = 0;  // no row was focused to take it
  ImGui::EndChild();
  ImGui::Spacing();
  ImGui::Separator();
  // The focused option's help (the pad has no hover tooltips), in a space kept for the longest
  // help's lines (HelpLines) so the window does not change size as the focus moves.
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.85f, 0.80f, 0.70f, 1.0f));
  ImGui::PushTextWrapPos(0.0f);
  const float top = ImGui::GetCursorPosY();
  ImGui::TextUnformatted(focused && focused->help ? focused->help : "");
  const float lines = top + ImGui::GetTextLineHeightWithSpacing() * float(help_lines);
  if (ImGui::GetCursorPosY() < lines) ImGui::SetCursorPosY(lines);
  ImGui::PopTextWrapPos();
  ImGui::PopStyleColor();
  ImGui::Separator();
  // The pad's buttons for what the menu does, as the Steam Deck names its bumpers (L1, R1) or the
  // Xbox pad does; Snapshot and Close are clicks and taps too.
  const float space = ImGui::GetFontSize() * 0.9f;
  const ImU32 bumper = IM_COL32(95, 90, 85, 255);
  Hint("A", IM_COL32(80, 160, 60, 255), true, "Change", false);
  ImGui::SameLine(0.0f, space);
  Hint(SteamDeck() ? "L1" : "LB", bumper, false, "", false);
  ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.2f);
  Hint(SteamDeck() ? "R1" : "RB", bumper, false, "Page", false);
  ImGui::SameLine(0.0f, space);
  bool snap = Hint("Y", IM_COL32(215, 165, 25, 255), true, "Snapshot", true);
  ImGui::SameLine(0.0f, space);
  if (Hint("B", IM_COL32(200, 55, 45, 255), true, "Close", true)) open = false;
  if (!g_pending.empty()) {
    const char* note = "* after a restart";
    ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(note).x);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("%s", note);
  }
  ImGui::End();
  // B or Escape closes (the rows open no popups for them to close first).
  if (Pressed({ImGuiKey_GamepadFaceRight, ImGuiKey_Escape})) open = false;
  // Y: a debug snapshot of the game as it is (snapshot.h), taken once the menu is gone. FeedPad
  // keeps Y from ImGui, which would also change the focused row with it.
  if (g_snapshot_pressed) snap = true;
  g_snapshot_pressed = false;
  if (snap) {
    rexnative::snapshot::Request("the settings menu");
    open = false;
  }
  return open;
}

// The start-up hint (--rexnative_hud_hint): from the first frame presented, for kHintTime,
// fading out over its last second. g_hint_end: steady_clock ticks, 0 before the first frame.
constexpr auto kHintTime = std::chrono::seconds(15);
std::atomic<int64_t> g_hint_end{0};

float HintAlpha(std::chrono::steady_clock::time_point now) {
  const int64_t end = g_hint_end.load(std::memory_order_relaxed);
  if (!end) return 0.0f;
  const std::chrono::steady_clock::time_point at{std::chrono::steady_clock::duration(end)};
  return std::clamp(std::chrono::duration<float>(at - now).count(), 0.0f, 1.0f);
}

// On the Steam Deck (Steam sets SteamDeck=1 for its games) the pad's Back and Start are View and
// Menu and there is no F1; without the pad hook only F1 opens the menu. A game started otherwise
// than from Steam's Play button had no SteamDeck=1 (2026-11-25: the Deck's menu showed the PC's
// Resolution and Window rows): under Proton the Deck's firmware says so too, Valve's board in
// Linux's DMI through Wine's Z: drive.
bool SteamDeck() {
  static const bool deck = [] {
    if (const char* v = std::getenv("SteamDeck"); v && std::strcmp(v, "1") == 0) return true;
    std::ifstream vendor("Z:\\sys\\class\\dmi\\id\\board_vendor");
    std::string name;
    return vendor && std::getline(vendor, name) && name == "Valve";
  }();
  return deck;
}

// The last snapshot's message (snapshot.h), shown for kToastTime from when it was set.
constexpr auto kToastTime = std::chrono::seconds(6);

float ToastAlpha(std::chrono::steady_clock::time_point now, std::string* text) {
  int64_t at = 0;
  *text = rexnative::snapshot::Message(&at);
  if (!at || text->empty()) return 0.0f;
  const std::chrono::steady_clock::time_point end =
      std::chrono::steady_clock::time_point{std::chrono::steady_clock::duration(at)} + kToastTime;
  return std::clamp(std::chrono::duration<float>(end - now).count(), 0.0f, 1.0f);
}

// The start-up hint, or a snapshot's message (`toast`): in the bottom left corner, fading out.
// The hint shows the keys as the menu's footer does: View + Menu on the Steam Deck, Back + Start
// (and F1) on a pad elsewhere, F1 before the game has read a pad.
void DrawHint(ImGuiIO& io, float alpha, const char* toast) {
  const float margin = ImGui::GetStyle().WindowPadding.x;
  ImGui::SetNextWindowPos(ImVec2(margin, io.DisplaySize.y - margin), ImGuiCond_Always,
                          ImVec2(0.0f, 1.0f));
  ImGui::SetNextWindowBgAlpha(0.65f);
  ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
  ImGui::Begin("##rexnative_hint", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                   ImGuiWindowFlags_NoFocusOnAppearing);
  const ImU32 key = IM_COL32(95, 90, 85, 255);
  if (toast) {
    ImGui::TextUnformatted(toast);
  } else if (!g_pad_seen.load(std::memory_order_relaxed)) {
    Hint("F1", key, false, SteamDeck() ? "Settings (keyboard)" : "Settings", false);
  } else {
    Hint(SteamDeck() ? "View" : "Back", key, false, "", false);
    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.25f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("+");
    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.25f);
    Hint(SteamDeck() ? "Menu" : "Start", key, false, "Settings and snapshots", false);
    if (!SteamDeck()) {
      ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.6f);
      Hint("F1", key, false, "", false);
    }
  }
  ImGui::End();
  ImGui::PopStyleVar();
}

// The FPS counter's corner (--rexnative_hud_fps): 0 none, 1 top left, 2 top right. Any thread.
int FpsCorner() { return std::clamp(REXCVAR_GET(rexnative_hud_fps), 0, 2); }

// The FPS counter while the game plays: the frames' recent mean (RecentFrameMs) as frames a
// second and ms, over a dark box in the corner the player picked.
void DrawFps(ImGuiIO& io, int corner) {
  const double ms = NativeRenderer::RecentFrameMs();
  if (ms <= 0.5) return;
  char text[48];
  std::snprintf(text, sizeof(text), "%d fps   %.1f ms", int(std::lround(1000.0 / ms)), ms);
  const float margin = ImGui::GetStyle().WindowPadding.x * 0.6f;
  ImGui::SetNextWindowPos(ImVec2(corner == 2 ? io.DisplaySize.x - margin : margin, margin),
                          ImGuiCond_Always, ImVec2(corner == 2 ? 1.0f : 0.0f, 0.0f));
  ImGui::SetNextWindowBgAlpha(0.55f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(margin, margin * 0.4f));
  ImGui::Begin("##rexnative_fps", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                   ImGuiWindowFlags_NoFocusOnAppearing);
  ImGui::TextColored(ImVec4(1.0f, 0.92f, 0.70f, 1.0f), "%s", text);
  ImGui::End();
  ImGui::PopStyleVar();
}

void BuildFrame() {
  g_frame_queued.store(false, std::memory_order_relaxed);
  static bool was_open = false;
  const auto now = std::chrono::steady_clock::now();
  const bool menu = g_open.load(std::memory_order_relaxed);
  std::string toast_text;
  const float toast = menu ? 0.0f : ToastAlpha(now, &toast_text);
  const float hint = menu ? 0.0f : std::max(HintAlpha(now), toast);
  const int fps = menu ? 0 : FpsCorner();
  if (!g_context || (!menu && hint <= 0.0f && !fps)) {
    was_open = false;
    return;
  }
  Scope scope;
  ImGuiIO& io = ImGui::GetIO();
  static auto last = std::chrono::steady_clock::now();
  io.DisplaySize = ImVec2(float(g_display_width.load()), float(g_display_height.load()));
  if (io.DisplaySize.x <= 0 || io.DisplaySize.y <= 0) return;
  // Text 26 px on the Deck's 1280x800, as tall for its height elsewhere (47 at 1440p), times the
  // player's Menu size (--rexnative_hud_scale).
  const float scale = float(std::clamp(REXCVAR_GET(rexnative_hud_scale), 80, 160)) / 100.0f;
  const float font =
      std::clamp(std::round(io.DisplaySize.y * (kBaseFont / 800.0f) * scale), 16.0f, 96.0f);
  if (font != g_font_size) BuildFont(font);
  const bool appearing = menu && !was_open;
  was_open = menu;
  if (appearing) io.ClearInputKeys();
  io.DeltaTime = std::clamp(std::chrono::duration<float>(now - last).count(), 1e-4f, 0.25f);
  last = now;
  if (menu) FeedPad(io, appearing);
  ImGui::NewFrame();
  bool open = true;
  // The game dimmed behind the menu, which stands out from it as a console's pause menu does.
  if (menu)
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0.0f, 0.0f), io.DisplaySize,
                                                  IM_COL32(0, 0, 0, 110));
  if (menu) {
    open = DrawMenu(io, appearing);
  } else {
    if (hint > 0.0f) DrawHint(io, hint, toast > 0.0f ? toast_text.c_str() : nullptr);
    if (fps) DrawFps(io, fps);
  }
  ImGui::Render();
  OverlayFrame frame;
  const ImDrawData* data = ImGui::GetDrawData();
  for (const ImDrawList* list : data->CmdLists) {
    const uint32_t first_vertex = uint32_t(frame.vertices.size());
    const uint32_t first_index = uint32_t(frame.indices.size());
    for (const ImDrawVert& v : list->VtxBuffer)
      frame.vertices.push_back({v.pos.x, v.pos.y, v.uv.x, v.uv.y, v.col});
    for (const ImDrawIdx i : list->IdxBuffer) frame.indices.push_back(uint16_t(i));
    for (const ImDrawCmd& cmd : list->CmdBuffer) {
      if (cmd.UserCallback || !cmd.ElemCount) continue;
      frame.draws.push_back({{int32_t(cmd.ClipRect.x), int32_t(cmd.ClipRect.y),
                              int32_t(std::ceil(cmd.ClipRect.z)),
                              int32_t(std::ceil(cmd.ClipRect.w))},
                             cmd.ElemCount,
                             first_index + cmd.IdxOffset,
                             first_vertex + cmd.VtxOffset});
    }
  }
  {
    std::lock_guard lock(g_frame_mutex);
    g_frame = std::move(frame);
    g_frame_ready = true;
  }
  if (menu && !open) {
    was_open = false;
    g_open.store(false, std::memory_order_relaxed);
    REXLOG_INFO("ReXNative HUD closed");
  }
}

// The window's mouse, touch and keys while the menu is up (UI thread), ahead of ReXGlue's
// listeners (host.h). F1 goes on to its key binding, which closes the menu.
bool Usable() { return g_context && g_open.load(std::memory_order_relaxed); }
// Window pixels to back buffer pixels (the swapchain can differ from the window).
float ScaleX(float x) {
  uint32_t w = 0, h = 0;
  rexnative::host::WindowSize(&w, &h);
  return w ? x * float(g_display_width.load()) / float(w) : x;
}
float ScaleY(float y) {
  uint32_t w = 0, h = 0;
  rexnative::host::WindowSize(&w, &h);
  return h ? y * float(g_display_height.load()) / float(h) : y;
}
bool Key(const rex::InputEvent& e, bool down) {
  using rex::VirtualKey;
  if (!Usable() || e.key == VirtualKey::kF1) return false;
  ImGuiKey key = ImGuiKey_None;
  switch (e.key) {
    // The keypad's arrows too (also what SendKeys' arrows arrive as: no extended-key flag).
    case VirtualKey::kUp:
    case VirtualKey::kNumpad8: key = ImGuiKey_UpArrow; break;
    case VirtualKey::kDown:
    case VirtualKey::kNumpad2: key = ImGuiKey_DownArrow; break;
    case VirtualKey::kLeft:
    case VirtualKey::kNumpad4:
      if (down) --g_step;  // the value's step, not ImGui's navigation (g_step)
      return true;
    case VirtualKey::kRight:
    case VirtualKey::kNumpad6:
      if (down) ++g_step;
      return true;
    case VirtualKey::kReturn: key = ImGuiKey_Enter; break;
    case VirtualKey::kSpace: key = ImGuiKey_Space; break;
    // The pages (DrawMenu): Page Up / Down, or Q / E as in many games' menus.
    case VirtualKey::kPrior: key = ImGuiKey_PageUp; break;
    case VirtualKey::kNext: key = ImGuiKey_PageDown; break;
    case VirtualKey::kQ: key = ImGuiKey_Q; break;
    case VirtualKey::kE: key = ImGuiKey_E; break;
    case VirtualKey::kEscape: key = ImGuiKey_Escape; break;
    case VirtualKey::kTab: key = ImGuiKey_Tab; break;
    default: break;
  }
  if (key != ImGuiKey_None) {
    Scope scope;
    ImGui::GetIO().AddKeyEvent(key, down);
  }
  return true;
}
// down: 1 pressed, 0 released, -1 a move.
bool Mouse(const rex::InputEvent& e, int down) {
  if (!Usable()) return false;
  Scope scope;
  ImGuiIO& io = ImGui::GetIO();
  io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
  io.AddMousePosEvent(ScaleX(e.x), ScaleY(e.y));
  if (down >= 0) {
    int button = -1;
    if (e.button == rex::MouseButton::kLeft) button = 0;
    if (e.button == rex::MouseButton::kRight) button = 1;
    if (button >= 0) io.AddMouseButtonEvent(button, down != 0);
  }
  return true;
}
bool OnInput(rex::InputEvent& e) {
  using Type = rex::InputEvent::Type;
  switch (e.type) {
    case Type::kKeyDown: return Key(e, true);
    case Type::kKeyUp: return Key(e, false);
    case Type::kKeyChar: return Usable();
    case Type::kButtonDown: return Mouse(e, 1);
    case Type::kButtonUp: return Mouse(e, 0);
    case Type::kMotion: return Mouse(e, -1);
    case Type::kWheel: {
      if (!Usable()) return false;
      Scope scope;
      ImGui::GetIO().AddMouseWheelEvent(0.0f, e.scroll_y);
      return true;
    }
    default: return false;
  }
}
constexpr int kInputOrder = 128;  // ahead of the game's own handlers

// Per pad: the Back+Start chord and what the game is kept from seeing.
struct PadState {
  bool latched = false;  // the chord toggled the menu: Back and Start hidden until released
  uint16_t lone = 0;     // a lone Back or Start, hidden since lone_at in case it begins the chord
  std::chrono::steady_clock::time_point lone_at{}, replay_until{};
  uint16_t replay = 0;  // a lone tap released while hidden, shown to the game until replay_until
  uint16_t hidden = 0;  // buttons held when the menu closed, hidden until released
  bool was_open = false;
};

}  // namespace

void SetConfigPath(const std::filesystem::path& config) {
  std::lock_guard lock(g_mutex);
  g_file = config;
  // The file as the game started with it: the watch's starting point (WatchFile).
  g_file_time.store(FileTime(), std::memory_order_relaxed);
  g_file_keys.clear();
  for (const auto& [name, value] : ReadFileValues()) g_file_keys.insert(name);
  // The GPU clock floor play.sh keeps when the file has none: a deck.env's REXNATIVE_GPU_FLOOR
  // (play.sh exports it to the game), so that the menu shows the clock the game has.
  const char* env = std::getenv("REXNATIVE_GPU_FLOOR");
  if (env && *env && std::strspn(env, "0123456789") == std::strlen(env) &&
      !g_file_keys.contains(rexnative::settings::FullName("rexnative_gpu_floor")))
    rex::cvar::SetFlagByName("rexnative_gpu_floor", env);
}

bool SaveSetting(const std::string& cvar, const std::string& value) {
  return Write({{cvar, value}});
}

void Initialize() {
  if (g_file.empty()) {
    // The app's configuration file (app.config_file), unless the game's app set another. Its
    // value resolved: the text is "{app.root}/{app.name}.toml" on ReXGlue v0.11, which no file
    // is (every setting the menu changed, log level and occlusion queries among them, was lost:
    // "cannot write {app.root}/{app.name}.toml.new").
    const std::filesystem::path config = rexnative::settings::Path("app.config_file");
    if (!config.empty()) SetConfigPath(config);
  }
  g_ready = true;
  rexnative::host::RunOnUIThread([] { CreateContext(); });
  rexnative::host::AddInputHandler(&g_ready, kInputOrder, OnInput);
  rexnative::host::RegisterBind("bind_rexnative_hud", "F1",
                                "ReXNative: the settings menu (pad: Back+Start)",
                                [] { Toggle(); });
}

void Shutdown() {
  rexnative::host::UnregisterBind("bind_rexnative_hud");
  g_open.store(false);
  rexnative::host::RemoveInputHandler(&g_ready);
  g_ready = false;
  if (g_context) {
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::DestroyContext(g_context);
    ImGui::SetCurrentContext(previous == g_context ? nullptr : previous);
    g_context = nullptr;
  }
}

bool MenuOpen() { return g_open.load(std::memory_order_relaxed); }

bool FilterPad(uint32_t user, uint8_t* pad) {
  static PadState states[4];
  static std::mutex lock;
  if (user >= 4) return false;
  std::lock_guard guard(lock);
  PadState& s = states[user];
  const auto now = std::chrono::steady_clock::now();
  const uint16_t buttons = uint16_t(pad[0] << 8 | pad[1]);
  g_pad_buttons[user].store(buttons, std::memory_order_relaxed);
  if (!g_pad_seen.exchange(true, std::memory_order_relaxed))
    REXLOG_INFO("ReXNative HUD: the game's pad reads pass here (Back+Start opens the menu)");
  if (user == 0) {
    g_pad_lx.store(int16_t(pad[4] << 8 | pad[5]), std::memory_order_relaxed);
    g_pad_ly.store(int16_t(pad[6] << 8 | pad[7]), std::memory_order_relaxed);
  }
  uint16_t out = buttons;
  const uint16_t chord = buttons & kChord;
  if (s.latched) {
    if (!chord) s.latched = false;
    out &= uint16_t(~kChord);
  } else if (chord == kChord) {
    s.latched = true;
    s.lone = 0;
    s.replay = 0;
    out &= uint16_t(~kChord);
    if (g_context) Toggle();
  } else if (chord) {
    if (s.lone != chord) {
      s.lone = chord;
      s.lone_at = now;
    }
    if (now - s.lone_at < kChordWait) out &= uint16_t(~kChord);
  } else {
    if (s.lone && now - s.lone_at < kChordWait) {
      s.replay = s.lone;
      s.replay_until = now + kTapReplay;
    }
    s.lone = 0;
  }
  if (s.replay) {
    if (now < s.replay_until)
      out |= s.replay;
    else
      s.replay = 0;
  }
  const bool open = g_open.load(std::memory_order_relaxed);
  if (s.was_open && !open) s.hidden = buttons;  // e.g. the B that closed the menu
  s.was_open = open;
  s.hidden &= buttons;
  out &= uint16_t(~s.hidden);
  if (open) {
    std::memset(pad, 0, 12);  // the game sees a neutral pad behind the menu
    return true;
  }
  pad[0] = uint8_t(out >> 8);
  pad[1] = uint8_t(out);
  return false;
}

}  // namespace rexnative::hud

namespace rexnative {

bool OverlayFrameFor(uint32_t width, uint32_t height, OverlayFrame* frame) {
  using namespace rexnative::hud;
  WatchFile();
  const auto now = std::chrono::steady_clock::now();
  if (!g_hint_end.load(std::memory_order_relaxed) && REXCVAR_GET(rexnative_hud_hint))
    g_hint_end.store((now + kHintTime).time_since_epoch().count(), std::memory_order_relaxed);
  std::string toast;
  if (!g_ready || (!g_open.load(std::memory_order_relaxed) && HintAlpha(now) <= 0.0f &&
                   ToastAlpha(now, &toast) <= 0.0f && !FpsCorner())) {
    std::lock_guard lock(g_frame_mutex);
    g_frame_ready = false;
    return false;
  }
  g_display_width.store(width);
  g_display_height.store(height);
  if (!g_frame_queued.exchange(true) && !rexnative::host::PostToUIThread(BuildFrame))
    g_frame_queued.store(false);
  std::lock_guard lock(g_frame_mutex);
  if (!g_frame_ready) return false;
  *frame = g_frame;
  return true;
}

bool OverlayFontIfChanged(uint32_t version, OverlayFont* font) {
  using namespace rexnative::hud;
  std::lock_guard lock(g_font_mutex);
  if (!g_font.version || g_font.version == version) return false;
  *font = g_font;
  return true;
}

}  // namespace rexnative
