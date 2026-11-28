// ReXNative renderer: the frame journal, the last seconds of the renderer kept in memory for a
// snapshot (snapshot.h) to save: what a glitch of one frame or two leaves behind, when the player
// presses the snapshot buttons a second after seeing it.
//
// Always on (--rexnative_journal), on the render thread (the guest thread without one), and
// cheap: a row of numbers a frame (kRows of them), a few loads and compares a draw, and an event
// only where a draw went wrong:
//   - a row per frame: its draws, clears and resolves, the draws skipped while their pipelines
//     compile, drawn on their unspecialized shaders, failed or unsupported, the textures missing
//     or stale, whether it was held back or shown with draws missing, its time and the GPU's,
//     the textures uploaded, two hashes of its draw list (in order, and as a set of shader
//     pairs), the pad, and whether the settings menu was up;
//   - an event per draw that was skipped or went wrong (at most kEventsPerFrame a frame): its
//     index in the frame (the draw log's and RenderDoc's d<index>), its shaders' ucode hashes, its
//     primitive and count, its render target (RB_SURFACE_INFO, RB_COLOR_INFO), and what happened.
// The presenter keeps the image side (frame_signature.h). A snapshot writes both into its folder:
// journal.csv, events.csv, tiles.bin and thumbs.bin, which scripts/triage.py reads.
#pragma once

#include <cstdint>
#include <filesystem>

namespace rexnative::journal {

constexpr uint32_t kRows = 1024;          // ~34 s at 30 frames a second
constexpr uint32_t kEvents = 8192;
constexpr uint32_t kEventsPerFrame = 48;  // then counted only (the row's events_dropped)

enum class Kind : uint8_t {
  kPending = 1,      // skipped: its pipeline still compiles (rexnative_async_pipelines)
  kGeneric,          // drawn with its unspecialized shaders' pipeline while the specialization compiles
  kFailed,           // a shader, pipeline, render target or upload failure
  kUnsupported,      // something the renderer does not draw (logged once per reason)
  kTextureMissing,   // a null texture bound (its guest data was not there or not handled)
  kTextureStale,     // a texture bound for a draw queued before a newer guest write to it
  kTestSkip,         // left out on purpose (--rexnative_journal_test_skip)
};

struct Row {
  uint64_t frame = 0;
  uint64_t t_us = 0;  // the Swap, on the renderer's clock (NowNs / 1000)
  uint32_t frame_us = 0, gpu_us = 0;  // the frame's time; the GPU's for the frame before
  uint32_t draws = 0, host_draws = 0, clears = 0, resolves = 0;
  uint32_t skipped = 0;  // dropped as the plugin does (nothing to draw), not a fault
  uint32_t pending = 0, generic = 0, failed = 0, unsupported = 0, state_fail = 0;
  uint32_t tex_missing = 0, tex_stale = 0, test_skipped = 0, tex_uploads = 0, tex_created = 0;
  uint32_t pso_created = 0, translations = 0, watch_faults = 0, upload_kb = 0;
  uint32_t events = 0, events_dropped = 0;
  uint32_t front_base = 0;  // the front buffer's guest address (0: none found)
  uint8_t held = 0, partial = 0, generated = 0, menu = 0, classic = 0, shown = 0;
  // Every draw's shaders (where their ucode is), primitive and count, in order; and the sum of a
  // hash of each draw's shader pair (order does not count).
  uint64_t list_hash = 0;
  uint64_t set_hash = 0;
  uint64_t pad = 0;        // rex_xam_take_frame_pad's layout (FrameStats::pad)
};

struct Event {
  uint64_t frame = 0;
  uint64_t vs = 0, ps = 0;  // ucode hashes (0: none, or not loaded yet)
  uint32_t draw = ~0u;      // the draw's index in the frame (~0: before it got one)
  uint32_t guest_draw = 0;  // the guest's draws before it in the frame
  uint32_t surface_info = 0, color_info = 0, depth_info = 0;
  uint32_t count = 0;
  uint8_t primitive = 0;
  Kind kind = Kind::kPending;
};

// --rexnative_journal (read once).
bool On();

// The renderer's thread, at each draw that counted a fault (Kind), and once a frame.
void Note(const Event& e);
void EndFrame(const Row& row);

// Any thread: the journal goes into `dir` (journal.csv, events.csv) at the EndFrame `after`
// frames from now (0: the next one), and the presenter's rings (frame_signature.h) at the Swap
// after it: a snapshot once its trace has its frames (snapshot.h), so that the frames it traced
// are in the journal too, or the trace player (--rexnative_trace_play_journal).
void RequestDump(const std::filesystem::path& dir, uint32_t after = 0);
// The presenter, at each Swap: true once with the folder of a dump that is due.
bool TakeImageDump(std::filesystem::path* dir);
// The renderer's thread: waits until the journal's files are written (the trace player's end).
void Flush();

// Hashes for Row::list_hash and Row::set_hash, per draw (inline: every draw).
inline uint64_t Mix(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdull;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ull;
  return x ^ (x >> 33);
}

}  // namespace rexnative::journal
