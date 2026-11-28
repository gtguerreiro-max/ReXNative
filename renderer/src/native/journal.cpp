#include "journal.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

REXCVAR_DEFINE_BOOL(rexnative_journal, true, "ReXNative",
                    "Keep the last frames' numbers, the draws that went wrong in them and a "
                    "small picture of each in memory, for a snapshot to save (journal.h, "
                    "scripts/triage.py)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rexnative::journal {
namespace {

const char* KindName(Kind k) {
  switch (k) {
    case Kind::kPending: return "pending";
    case Kind::kGeneric: return "generic";
    case Kind::kFailed: return "failed";
    case Kind::kUnsupported: return "unsupported";
    case Kind::kTextureMissing: return "texture_missing";
    case Kind::kTextureStale: return "texture_stale";
    case Kind::kTestSkip: return "test_skip";
  }
  return "?";
}

// The renderer's thread only, but for the dump request.
struct Journal {
  std::vector<Row> rows = std::vector<Row>(kRows);
  std::vector<Event> events = std::vector<Event>(kEvents);
  uint64_t row_count = 0, event_count = 0;
  uint32_t frame_events = 0, frame_dropped = 0;
};
Journal* g = nullptr;

std::mutex g_dump_mutex;
std::filesystem::path g_dump_dir, g_image_dir;  // g_dump_mutex
uint32_t g_dump_after = 0;                       // g_dump_mutex
std::atomic<bool> g_dump{false}, g_image{false};
std::thread g_writer;  // the renderer's thread

// Rows and events copied out of the rings, oldest first, written off the renderer's thread.
struct Copy {
  std::vector<Row> rows;
  std::vector<Event> events;
  uint64_t dropped_before = 0;  // events of the rows kept that the event ring no longer had
};

Copy Take() {
  Copy c;
  const uint64_t rows = std::min<uint64_t>(g->row_count, kRows);
  c.rows.reserve(size_t(rows));
  for (uint64_t i = g->row_count - rows; i < g->row_count; ++i) c.rows.push_back(g->rows[i % kRows]);
  const uint64_t first_frame = c.rows.empty() ? 0 : c.rows.front().frame;
  const uint64_t events = std::min<uint64_t>(g->event_count, kEvents);
  for (uint64_t i = g->event_count - events; i < g->event_count; ++i) {
    const Event& e = g->events[i % kEvents];
    if (e.frame >= first_frame) c.events.push_back(e);
  }
  return c;
}

void Write(const Copy& c, const std::filesystem::path& dir) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (std::FILE* f = _wfopen((dir / "journal.csv").c_str(), L"w")) {
    std::fputs(
        "frame,t_ms,frame_ms,gpu_ms,draws,host_draws,clears,resolves,skipped,pending,generic,"
        "failed,unsupported,state_fail,tex_missing,tex_stale,test_skipped,tex_uploads,tex_created,pso_created,"
        "translations,watch_faults,upload_kb,events,events_dropped,held,partial,generated,menu,"
        "classic,shown,front_base,list_hash,set_hash,pad_buttons,pad_lt,pad_rt,pad_lx,pad_ly,"
        "pad_rx,pad_ry\n",
        f);
    for (const Row& r : c.rows)
      std::fprintf(
          f,
          "%llu,%.3f,%.3f,%.3f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,"
          "%u,%u,%u,%u,%08X,%016llX,%016llX,%04X,%u,%u,%d,%d,%d,%d\n",
          (unsigned long long)r.frame, r.t_us / 1000.0, r.frame_us / 1000.0, r.gpu_us / 1000.0,
          r.draws, r.host_draws, r.clears, r.resolves, r.skipped, r.pending, r.generic, r.failed,
          r.unsupported, r.state_fail, r.tex_missing, r.tex_stale, r.test_skipped, r.tex_uploads, r.tex_created,
          r.pso_created, r.translations, r.watch_faults, r.upload_kb, r.events, r.events_dropped,
          r.held, r.partial, r.generated, r.menu, r.classic, r.shown, r.front_base,
          (unsigned long long)r.list_hash, (unsigned long long)r.set_hash,
          unsigned(r.pad & 0xFFFF), unsigned(uint8_t(r.pad >> 16)), unsigned(uint8_t(r.pad >> 24)),
          int(int8_t(r.pad >> 32)), int(int8_t(r.pad >> 40)), int(int8_t(r.pad >> 48)),
          int(int8_t(r.pad >> 56)));
    std::fclose(f);
  }
  if (std::FILE* f = _wfopen((dir / "events.csv").c_str(), L"w")) {
    std::fputs("frame,draw,guest_draw,kind,vs,ps,primitive,count,surface_info,color_info,"
               "depth_info\n",
               f);
    for (const Event& e : c.events)
      std::fprintf(f, "%llu,%d,%u,%s,%016llX,%016llX,%u,%u,%08X,%08X,%08X\n",
                   (unsigned long long)e.frame, e.draw == ~0u ? -1 : int(e.draw), e.guest_draw,
                   KindName(e.kind), (unsigned long long)e.vs, (unsigned long long)e.ps,
                   unsigned(e.primitive), e.count, e.surface_info, e.color_info, e.depth_info);
    std::fclose(f);
  }
  REXLOG_INFO("ReXNative journal: frames {}-{} ({}) and {} events written to {}",
              c.rows.empty() ? 0 : c.rows.front().frame, c.rows.empty() ? 0 : c.rows.back().frame,
              c.rows.size(), c.events.size(), dir.string());
}

}  // namespace

bool On() {
  static const bool on = [] {
    const bool want = REXCVAR_GET(rexnative_journal);
    if (want) g = new Journal();  // for the process's life
    return want;
  }();
  return on;
}

void Note(const Event& e) {
  if (!g) return;
  if (g->frame_events >= kEventsPerFrame) {
    ++g->frame_dropped;
    return;
  }
  ++g->frame_events;
  g->events[g->event_count++ % kEvents] = e;
}

void EndFrame(const Row& row) {
  if (!g) return;
  Row& r = g->rows[g->row_count++ % kRows];
  r = row;
  r.events = g->frame_events + g->frame_dropped;
  r.events_dropped = g->frame_dropped;
  g->frame_events = g->frame_dropped = 0;
  if (g_dump.load(std::memory_order_acquire)) [[unlikely]] {
    std::filesystem::path dir;
    {
      std::lock_guard lock(g_dump_mutex);
      if (g_dump_after) {
        --g_dump_after;
        return;
      }
      dir.swap(g_dump_dir);
      g_dump.store(false, std::memory_order_relaxed);
      g_image_dir = dir;
      g_image.store(true, std::memory_order_release);
    }
    if (!dir.empty()) {
      if (g_writer.joinable()) g_writer.join();
      g_writer = std::thread([c = Take(), dir] { Write(c, dir); });
    }
  }
}

void RequestDump(const std::filesystem::path& dir, uint32_t after) {
  if (!On()) return;
  std::lock_guard lock(g_dump_mutex);
  g_dump_dir = dir;
  g_dump_after = after;
  g_dump.store(true, std::memory_order_release);
}

bool TakeImageDump(std::filesystem::path* dir) {
  if (!g_image.load(std::memory_order_acquire)) [[likely]]
    return false;
  std::lock_guard lock(g_dump_mutex);
  g_image.store(false, std::memory_order_relaxed);
  dir->swap(g_image_dir);
  g_image_dir.clear();
  return !dir->empty();
}

void Flush() {
  if (g_writer.joinable()) g_writer.join();
}

}  // namespace rexnative::journal
