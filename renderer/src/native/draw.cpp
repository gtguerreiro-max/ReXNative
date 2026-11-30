// ReXNative renderer: guest draws -> host D3D12 draws. See draw.h.
//
// Ports (BSD-3, Xenia / ReXGlue): d3d12::PipelineCache::GetCurrentStateDescription and
// CreateD3D12Pipeline (pipeline state), D3D12CommandProcessor::IssueDraw,
// UpdateFixedFunctionState, UpdateSystemConstantValues and UpdateBindings (host render target
// path, bindless), rex::gpu::draw_state::GetHostViewportInfo / GetScissor / GetNormalizedDepthControl /
// GetNormalizedColorMask / IsRasterizationPotentiallyDone / GetPreferredFacePolygonOffset /
// AddMemExportRanges, the memexport readback of IssueDraw (Xenia Canary's snapshot and diff),
// D3D12TextureCache::GetSamplerParameters / WriteSampler, and the DMA index path of
// PrimitiveProcessor::Process. Copyright Ben Vanik and Xenia developers; adapted by Tom Clay
// for ReXGlue; adapted here for the native renderer.
#include "draw.h"
#include "trace.h"
#include "debug_tools.h"
#include "memexport.h"

#include "cmd_replay.h"
#include "geometry_shader.h"
#include "hook_args.h"
#include "log.h"
#include "motion_history.h"
#include "occlusion.h"
#include "pipeline_store.h"
#include "profile.h"
#include "render_targets.h"
#include "renderer.h"
#include "resolve.h"
#include "shader_cache.h"
#include "shader_specialize.h"
#include "shader_translate.h"
#include "textures.h"
#include "upload_pool.h"
#include "upscaler.h"

#include "native/sdk.h"
#include "gpu/xenos/draw_state.h"
#include <rex/cvar.h>
#include <rex/logging.h>
#include "host.h"
#include <rex/kernel/heap.h>

#include <xxhash.h>
#include <simde/x86/sse2.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <type_traits>
#include <bit>
#include <cfloat>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

bool RexNativeGameWorldStepped();  // frame_rate.cpp

REXCVAR_DEFINE_BOOL(rexnative_trace_camera, false, "ReXNative",
                    "Debug: log, once per frame, the view-projection matrix in vertex shader "
                    "constants c28-c31 of the first full-width draw that reads c8, c11 and c28-c31 "
                    "(where From Dust keeps its camera; another game may keep it elsewhere)");
REXCVAR_DEFINE_BOOL(rexnative_async_pipelines, true, "ReXNative",
                    "Compile new pipeline states on worker threads, the frame's draws that need "
                    "them skipped, instead of compiling each at its draw");
REXCVAR_DEFINE_INT32(rexnative_pipeline_threads, 0, "ReXNative",
                     "Pipeline compile threads with --rexnative_async_pipelines (0: a quarter "
                     "of the hardware threads, 1 to 4)");
REXCVAR_DEFINE_BOOL(rexnative_pipeline_wait, true, "ReXNative",
                    "With --rexnative_async_pipelines, a frame whose draws need pipelines still "
                    "compiling is not shown and waits for them at its end, up to 0.5 s (false: "
                    "show it without those draws)");
REXCVAR_DEFINE_INT32(rexnative_pipeline_hold_min, 8, "ReXNative",
                     "With --rexnative_pipeline_wait, a frame is held back (the previous one "
                     "stays on screen while it waits) only when at least this many of its draws' "
                     "pipelines are still compiling, as on a scene's first frame; a frame with "
                     "fewer is shown without those draws, which appear a frame or a few later, "
                     "so a new effect mid-game does not stutter (1: hold every such frame)");
REXCVAR_DEFINE_INT32(rexnative_journal_test_skip, 0, "ReXNative",
                     "Debug: every this many frames, leave out one draw of the frame (another each "
                     "time) and note it in the frame journal: a glitch of one frame made on "
                     "purpose, to measure what scripts/triage.py finds (0: off; live)");
REXCVAR_DEFINE_BOOL(rexnative_generic_pipelines, true, "ReXNative",
                    "With --rexnative_async_pipelines, a draw whose bool or texture-sign "
                    "specialization is still compiling uses the pipeline of its unspecialized "
                    "shaders when that one is ready (false: it waits for the specialization)");
REXCVAR_DEFINE_BOOL(rexnative_pipeline_cache, true, "ReXNative",
                    "Keep the shaders and pipelines the native renderer creates under "
                    "<cache_root>\\rexnative and compile them at start-up in later runs "
                    "(prewarm, plus a D3D12 pipeline library)");
REXCVAR_DEFINE_INT32(rexnative_pipeline_prewarm_sessions, 0, "ReXNative",
                     "With --rexnative_pipeline_cache, the stored pipelines compiled at start-up "
                     "in the background: those the last N sessions used (0: all of them, most "
                     "recently used first, at most 4096)");
REXCVAR_DEFINE_INT32(rexnative_pipeline_keep_sessions, 0, "ReXNative",
                     "With --rexnative_pipeline_cache, a stored pipeline no session used in N "
                     "sessions is forgotten (0: never; the store keeps at most 16384, the least "
                     "recently used go first)");
REXCVAR_DEFINE_STRING(rexnative_watch_trace, "", "ReXNative",
                      "Binary log of vertex write-watch events (arms and faults, one 64-bit "
                      "record each, see WatchTrace) for offline analysis of the watch policy");
REXCVAR_DEFINE_BOOL(rexnative_dynamic_depth_bias, true, "ReXNative",
                    "Set the polygon offset with RSSetDepthBias instead of baking it into the "
                    "pipeline state, where the driver supports it (the game animates it, which "
                    "made hundreds of pipelines per shader pair)");
REXCVAR_DEFINE_STRING(rexnative_pixel_constant_override, "", "ReXNative",
                      "Testing: pixel shader float constants replaced, as <ucode hash>:c<register>"
                      ".<x|y|z|w>=<value>, several joined by ';'; not the console's emulation");
REXCVAR_DEFINE_BOOL(rexnative_independent_stencil_ref, true, "ReXNative",
                    "Give back faces their own stencil reference (RB_STENCILREFMASK_BF) where the "
                    "driver supports it (D3D12 options 14), instead of the front face's");
REXCVAR_DEFINE_BOOL(rexnative_bool_specialize, true, "ReXNative",
                    "Translate shaders whose control flow tests bool constants for each draw's "
                    "values, without the branches (shader_specialize.h)");
REXCVAR_DEFINE_BOOL(rexnative_coherency_check, false, "ReXNative",
                    "Debug: keep a CPU copy of what shared memory holds and compare the vertex and "
                    "index ranges draws read with guest memory, per request and again at the Swap "
                    "(stale pages: a write the page watch missed; late pages: data rewritten after "
                    "a draw of the frame read it), and check copy segments against every read. "
                    "Slow (512 MB of host memory, a memcmp of every range read)");
REXCVAR_DEFINE_INT32(rexnative_draw_log_from, -1, "ReXNative",
                     "Debug: from this native frame on, log the draws of each frame to "
                     "<capture dir>/draws-f<frame>.txt, as bit 16 of <capture dir>/draw-debug.txt "
                     "does from when it is set (-1: off)");
REXCVAR_DEFINE_INT32(rexnative_draw_log_frames, 1, "ReXNative",
                     "Frames one draw log trigger (--rexnative_draw_log_from or draw-debug.txt "
                     "bit 16) covers");
REXCVAR_DEFINE_INT32(rexnative_anisotropy, 16, "ReXNative",
                     "Anisotropic filtering of the game's linearly filtered textures with mips, "
                     "at least this many samples per pixel (2, 4, 8 or 16; 1: the game's own)");
REXCVAR_DEFINE_BOOL(rexnative_gamma_targets, true, "ReXNative",
                    "Write k_8_8_8_8_GAMMA render targets in the console's piecewise-linear "
                    "gamma, as its EDRAM holds them (resolves and the front buffer then match "
                    "the Xenos plugin); false: linear values, darker mid-tones");
REXCVAR_DEFINE_BOOL(rexnative_gamma_blend_pwl, true, "ReXNative",
                    "A draw that blends into a k_8_8_8_8_GAMMA render target stores the console's "
                    "PWL gamma value (exact where it covers the pixel); false: the sRGB curve's "
                    "value, too bright near black");
REXCVAR_DEFINE_BOOL(rexnative_memexport, true, "ReXNative",
                    "Run the draws whose shaders write guest memory (memexport: Bink video, GPU "
                    "particles), with shared memory as a UAV (false: skip them)");
REXCVAR_DEFINE_BOOL(rexnative_memexport_readback, true, "ReXNative",
                    "Write what memexport draws changed back into guest memory: before a draw "
                    "reads a texture from it (the frame so far is submitted and waited for) and "
                    "after the Swap (--rexnative_memexport_readback_async); false: only the GPU "
                    "sees it, textures over it and the game's CPU code see the old memory");
REXCVAR_DEFINE_INT32(rexnative_depth_float24, 0, "ReXNative",
                     "Float24 (D24FS8) depth in the console's precision, converted in the pixel "
                     "shader: 0 off, 1 truncated, 2 rounded. A game that draws the same "
                     "geometry again with an EQUAL or GREATER_EQUAL depth test needs it (Halo: "
                     "Combat Evolved Anniversary); it costs early depth testing on those targets")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(rexnative_gpu_memcpy, true, "ReXNative",
                    "Do the known GPU memory copies (a memexport shader that moves 64-byte blocks: "
                    "Iron Brigade's engine moves resources with it every frame, Halo: Combat "
                    "Evolved Anniversary its streamed textures) in guest memory when the game "
                    "issues them, instead of on the GPU with a readback");
REXCVAR_DEFINE_INT32(rexnative_memexport_log, 24, "ReXNative",
                     "How many distinct memexport destination ranges to log (debug)");
REXCVAR_DEFINE_BOOL(rexnative_memexport_readback_async, false, "ReXNative",
                    "Experimental: the Swap's memexport readback without waiting for the GPU, for "
                    "ranges the game kept writing over the last frames (their results reach guest "
                    "memory once the GPU has finished the frame). Off: the Swap waits (on the "
                    "Steam Deck 7 to 17 ms a frame in Iron Brigade, whose engine copies memory "
                    "with the GPU to new places every frame, so it would wait anyway)");
REXCVAR_DECLARE(std::string, rexnative_capture_dir);
REXCVAR_DECLARE(bool, rexnative_upscaler_depth_test);
REXCVAR_DECLARE(bool, rexnative_upscaler_redraws);

// The plugin's float24 depth conversion pixel shaders (rexnative.depth_float24), compiled bytecode.
using BYTE = unsigned char;
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/float24_round_ps.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/float24_truncate_ps.h"
// Tessellation: the plugin's hull shaders and the vertex shaders that pass a patch's index or
// edge factors on to them (PipelineCache::CreateD3D12Pipeline).
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/adaptive_quad_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/adaptive_triangle_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_quad_1cp_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_quad_4cp_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_triangle_1cp_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/continuous_triangle_3cp_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_quad_1cp_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_quad_4cp_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_triangle_1cp_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/discrete_triangle_3cp_hs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/tessellation_adaptive_vs.h"
#include "src/gpu/xenos/shaders/bytecode/d3d12_5_1/tessellation_indexed_vs.h"

// thirdparty/dxbc/DXBCChecksum.cpp (rexnative_shader_xlate).
void CalculateDXBCChecksum(unsigned char* pData, unsigned int dwSize, unsigned int dwHash[4]);

namespace rexnative {
namespace {
// "ok", "BAD" (the stored DXBC checksum is not the bytecode's) or "-" (no shader).
const char* DxbcHashState(const D3D12_SHADER_BYTECODE& b) {
  if (!b.pShaderBytecode || b.BytecodeLength < 32) return "-";
  std::vector<unsigned char> copy(static_cast<const unsigned char*>(b.pShaderBytecode),
                                  static_cast<const unsigned char*>(b.pShaderBytecode) +
                                      b.BytecodeLength);
  unsigned int hash[4];
  CalculateDXBCChecksum(copy.data(), unsigned(copy.size()), hash);
  return std::memcmp(hash, copy.data() + 4, 16) == 0 ? "ok" : "BAD";
}
// A pipeline D3D12 refused (E_INVALIDARG): what it was asked for, for the first few.
void LogRefusedPipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, HRESULT hr) {
  static std::atomic<uint32_t> refused{0};
  const uint32_t n = refused.fetch_add(1, std::memory_order_relaxed);
  if (n >= 8) return;
  std::string rts;
  for (UINT i = 0; i < d.NumRenderTargets && i < 8; ++i)
    rts += std::to_string(int(d.RTVFormats[i])) + (i + 1 < d.NumRenderTargets ? "," : "");
  REXLOG_WARN("ReXNative draw: pipeline {} refused ({:08X}): vs {} bytes ({}), gs {} bytes ({}), "
              "ps {} bytes ({}), {} targets "
              "[{}], depth {}, samples {}, blend0 {} write {:X}, topology {}, inputs {}",
              n + 1, uint32_t(hr), d.VS.BytecodeLength, DxbcHashState(d.VS),
              d.GS.BytecodeLength, DxbcHashState(d.GS), d.PS.BytecodeLength, DxbcHashState(d.PS),
              d.NumRenderTargets, rts, int(d.DSVFormat), d.SampleDesc.Count,
              d.BlendState.RenderTarget[0].BlendEnable ? "on" : "off",
              d.BlendState.RenderTarget[0].RenderTargetWriteMask,
              int(d.PrimitiveTopologyType), d.InputLayout.NumElements);
}
}  // namespace

// Memexport destinations (memexport.h): the ranges memexport draws write (the first ones are
// logged), so a texture read from one can say so.
namespace xenos = rex::graphics::xenos;
namespace reg = rex::graphics::reg;
namespace {
struct MemexportRange {
  uint32_t base, bytes;
  uint32_t format, count;
  uint64_t vs_hash, ps_hash;
};
std::mutex g_memexport_mutex;
std::vector<MemexportRange> g_memexport_ranges;
uint32_t g_memexport_logged = 0;
}  // namespace

void NoteMemexportDraw(const rex::graphics::RegisterFile& regs, const rex::gpu::Shader& vs,
                       const rex::gpu::Shader* ps) {
  namespace rg = rex::graphics;
  std::lock_guard lock(g_memexport_mutex);
  for (const rex::gpu::Shader* sh : {&vs, ps}) {
    if (!sh || !sh->GetMemExportEMWritten()) continue;
    const uint32_t base_const = sh->GetType() == xenos::ShaderType::kVertex
                                    ? regs.Get<reg::SQ_VS_CONST>().base
                                    : regs.Get<reg::SQ_PS_CONST>().base;
    for (uint32_t c : sh->GetMemExportStreamConstants()) {
      const xenos::MemExportStream st = regs.GetMemExportStream(base_const + c);
      if (st.const_0x1 != 1 || st.const_0x4b0 != 0x4B0 || st.const_0x96 != 0x96 ||
          !st.index_count)
        continue;
      const rg::FormatInfo* fi = rg::FormatInfo::Get(xenos::TextureFormat(st.format));
      const uint32_t bytes = st.index_count * std::max(1u, fi->bits_per_pixel >> 3);
      const MemexportRange r{uint32_t(st.base_address) << 2, bytes, uint32_t(st.format),
                             uint32_t(st.index_count), vs.GetUcodeDataHash(),
                             ps ? ps->GetUcodeDataHash() : 0};
      bool known = false;
      for (const MemexportRange& k : g_memexport_ranges)
        known |= k.base == r.base && k.bytes == r.bytes;
      if (known) continue;
      if (g_memexport_ranges.size() >= 64) g_memexport_ranges.erase(g_memexport_ranges.begin());
      g_memexport_ranges.push_back(r);
      if (int32_t(g_memexport_logged++) < REXCVAR_GET(rexnative_memexport_log))
        REXLOG_INFO("ReXNative memexport: {} shader {:016X} writes {:08X}..{:08X} ({} x {}, "
                    "{} bytes){}", sh->GetType() == xenos::ShaderType::kVertex ? "vertex" : "pixel",
                    sh->GetUcodeDataHash(), r.base, r.base + r.bytes, r.count, fi->name, r.bytes,
                    ps && sh == &vs ? " (with a pixel shader)" : "");
    }
  }
}

bool MemexportRangeOf(uint32_t address, uint32_t* base, uint32_t* bytes) {
  std::lock_guard lock(g_memexport_mutex);
  for (const MemexportRange& r : g_memexport_ranges)
    if (address >= r.base && address < r.base + r.bytes) {
      *base = r.base;
      *bytes = r.bytes;
      return true;
    }
  return false;
}

namespace xenos = rex::graphics::xenos;
namespace reg = rex::graphics::reg;
using rex::graphics::RegisterFile;
using rex::gpu::Shader;
using rex::gpu::draw_state::Scissor;
using ViewportInfo = rex::gpu::draw_state::HostViewport;
namespace texture_util = rex::graphics::texture_util;

namespace {

constexpr uint32_t kSharedMemorySize = 512u << 20;  // guest physical address space
// Shared memory is a reserved buffer whose 4 MB chunks get memory when a range in them is first
// requested (the Xenos plugin's shared memory does the same): a committed 512 MB buffer took half
// of a Steam Deck's 1 GB of VRAM, of which a race touches a fraction.
constexpr uint32_t kSharedChunkShift = 22;
constexpr uint32_t kSharedChunkCount = kSharedMemorySize >> kSharedChunkShift;
constexpr uint32_t kPageShift = 12;
constexpr uint32_t kPageCount = kSharedMemorySize >> kPageShift;
// The memory unwatches at most the 4 MB-aligned block around a write fault
// (PhysicalHeap::TriggerCallbacks), so the invalidation callback looks no further.
constexpr uint32_t kUnwatchWindow = 4u << 20;
// The Xenos plugin's invalidation callbacks let the memory unwatch at most the 256 KB-aligned
// block around a fault: the pages of one 64-bit word of the valid bits.
constexpr uint32_t kPluginUnwatchBlock = 256u << 10;
static_assert(kPluginUnwatchBlock == 64u << kPageShift);
constexpr uint32_t kViewHeapSize = 65536;
constexpr uint32_t kSamplerHeapSize = 2048;
// View heap: 0 shared memory SRV, 1 shared memory UAV, then the bindless table (descriptor
// indices in b4 count from here): 0 null 2D array, 1 null 3D, 2 null cube, then textures.
constexpr uint32_t kViewTableStart = 2;
constexpr uint32_t kNull2DArray = 0, kNull3D = 1, kNullCube = 2, kFirstTexture = 3;
// The null view standing in for a view of dimension `dim`.
constexpr uint32_t NullView(D3D12_SRV_DIMENSION dim) {
  return dim == D3D12_SRV_DIMENSION_TEXTURECUBE ? kNullCube
         : dim == D3D12_SRV_DIMENSION_TEXTURE3D ? kNull3D
                                                : kNull2DArray;
}
// ... and for a texture binding of fetch dimension `dim`.
constexpr uint32_t NullView(xenos::FetchOpDimension dim) {
  return dim == xenos::FetchOpDimension::kCube          ? kNullCube
         : dim == xenos::FetchOpDimension::k3DOrStacked ? kNull3D
                                                        : kNull2DArray;
}
constexpr D3D12_RESOURCE_STATES kSharedReadState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                                   D3D12_RESOURCE_STATE_INDEX_BUFFER;

// The RTV format of a draw that blends into a k_8_8_8_8_GAMMA target (BuildPipelineKey).
constexpr DXGI_FORMAT kGammaBlendFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

// SDK patch 0043's flag (the PWL color decoded with the sRGB curve for an sRGB view), 0 with an
// SDK source tree that lacks it: such a build keeps writing linear color through the view.
template <typename T, typename = void>
struct GammaSrgbViewFlagOf : std::integral_constant<uint32_t, 0> {};
template <typename T>
struct GammaSrgbViewFlagOf<T, std::void_t<decltype(T::kSysFlagColor0GammaSrgbView)>>
    : std::integral_constant<uint32_t, uint32_t(T::kSysFlagColor0GammaSrgbView)> {};
constexpr uint32_t kGammaSrgbViewFlag = GammaSrgbViewFlagOf<DxbcShaderTranslator>::value;

// reg::RB_COLOR_INFO / RB_BLENDCONTROL::rt_register_indices live in the plugin DLL (not exported).
constexpr uint32_t kColorInfoRegs[4] = {
    XE_GPU_REG_RB_COLOR_INFO, XE_GPU_REG_RB_COLOR1_INFO, XE_GPU_REG_RB_COLOR2_INFO,
    XE_GPU_REG_RB_COLOR3_INFO};
constexpr uint32_t kBlendControlRegs[4] = {
    XE_GPU_REG_RB_BLENDCONTROL0, XE_GPU_REG_RB_BLENDCONTROL1, XE_GPU_REG_RB_BLENDCONTROL2,
    XE_GPU_REG_RB_BLENDCONTROL3};

// ---- draw_util ports (host render targets, no resolution scale) ----

// rex::gpu::draw_state::AddMemExportRanges (the SDK does not export it): the ranges a shader's memexport
// stream constants name, an existing range grown when a stream has the same base.
void AppendMemExportRanges(const RegisterFile& regs, const Shader& shader,
                           std::vector<rex::gpu::draw_state::MemExportRange>& out) {
  if (!shader.GetMemExportEMWritten()) return;  // eA writes, but no real exports
  const uint32_t base = shader.GetType() == xenos::ShaderType::kVertex
                            ? regs.Get<reg::SQ_VS_CONST>().base
                            : regs.Get<reg::SQ_PS_CONST>().base;
  for (uint32_t constant : shader.GetMemExportStreamConstants()) {
    const xenos::MemExportStream stream = regs.GetMemExportStream(base + constant);
    // Constants not set up when the export is not on the control flow path taken (the hardware
    // validates the upper bits of eA).
    if (stream.const_0x1 != 0x1 || stream.const_0x4b0 != 0x4B0 || stream.const_0x96 != 0x96 ||
        !stream.index_count)
      continue;
    const rex::graphics::FormatInfo& info =
        *rex::graphics::FormatInfo::Get(xenos::TextureFormat(stream.format));
    if (info.type != rex::graphics::FormatType::kResolvable) {
      REXNATIVE_WARN_ONCE("ReXNative memexport: unsupported format {}", info.name);
      continue;
    }
    const uint32_t size = stream.index_count * (info.bits_per_pixel >> 3);
    bool reused = false;
    for (auto& range : out)
      if (range.base_address_dwords == stream.base_address) {
        range.size_bytes = std::max(range.size_bytes, size);
        reused = true;
        break;
      }
    if (!reused) out.emplace_back(uint32_t(stream.base_address), size);
  }
}

bool IsRasterizationPotentiallyDone(const RegisterFile& regs, bool primitive_polygonal) {
  xenos::EDRAMMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode != xenos::EDRAMMode::kColorDepth && edram_mode != xenos::EDRAMMode::kDepthOnly) {
    return false;
  }
  if (regs.Get<reg::SQ_PROGRAM_CNTL>().vs_export_mode ==
          xenos::VertexShaderExportMode::kMultipass ||
      !regs.Get<reg::RB_SURFACE_INFO>().surface_pitch) {
    return false;
  }
  if (primitive_polygonal) {
    auto sc = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
    if (sc.cull_front && sc.cull_back) return false;
  }
  return true;
}

reg::RB_DEPTHCONTROL GetNormalizedDepthControl(const RegisterFile& regs) {
  xenos::EDRAMMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode != xenos::EDRAMMode::kColorDepth && edram_mode != xenos::EDRAMMode::kDepthOnly) {
    reg::RB_DEPTHCONTROL disabled;
    disabled.value = 0;
    return disabled;
  }
  reg::RB_DEPTHCONTROL depthcontrol = regs.Get<reg::RB_DEPTHCONTROL>();
  if (depthcontrol.z_enable && !depthcontrol.z_write_enable &&
      depthcontrol.zfunc == xenos::CompareFunction::kAlways) {
    depthcontrol.z_enable = 0;
  }
  return depthcontrol;
}

void GetPreferredFacePolygonOffset(const RegisterFile& regs, bool primitive_polygonal,
                                   float& scale_out, float& offset_out) {
  float scale = 0.0f, offset = 0.0f;
  auto sc = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  if (primitive_polygonal) {
    if (sc.poly_offset_front_enable && !sc.cull_front) {
      scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
      offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
    }
    if (sc.poly_offset_back_enable && !sc.cull_back && !scale && !offset) {
      scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_SCALE);
      offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET);
    }
  } else if (sc.poly_offset_para_enable) {
    scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
    offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
  }
  scale_out = scale;
  offset_out = offset;
}

uint32_t GetNormalizedColorMask(const RegisterFile& regs, uint32_t ps_writes_color_targets) {
  if (regs.Get<reg::RB_MODECONTROL>().edram_mode != xenos::EDRAMMode::kColorDepth) return 0;
  uint32_t normalized = 0;
  uint32_t rb_color_mask = regs[XE_GPU_REG_RB_COLOR_MASK];
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (!(ps_writes_color_targets & (1u << i))) continue;
    uint32_t format_mask = (1u << xenos::GetColorRenderTargetFormatComponentCount(
                                regs.Get<reg::RB_COLOR_INFO>(kColorInfoRegs[i]).color_format)) -
                           1;
    uint32_t rt_mask = (rb_color_mask >> (4 * i)) & format_mask;
    if (!rt_mask) continue;
    rt_mask |= 0b1111 & ~format_mask;
    normalized |= rt_mask << (4 * i);
  }
  return normalized;
}

// GetHostViewportInfo with origin_bottom_left = true, x/y max = D3D12_VIEWPORT_BOUNDS_MAX, no
// reverse Z, no float24 conversion, resolution scale 1 and half_pixel_offset on (the plugin's
// settings), and full_float24_in_0_to_1 = false: the host depth buffers here are not shared
// with EDRAM ownership transfers, so depth stays in 0...1 (the Clear values RenderTargets uses,
// and the shader-written depth: the system flags never carry kSysFlagDepthFloat24).
void HostViewportInfo(const RegisterFile& regs, bool pixel_shader_writes_depth, ViewportInfo& out) {
  auto clip = regs.Get<reg::PA_CL_CLIP_CNTL>();
  auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  auto sc = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  auto vtx = regs.Get<reg::PA_SU_VTX_CNTL>();
  float scale_xy[] = {
      vte.vport_x_scale_ena ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XSCALE) : 1.0f,
      vte.vport_y_scale_ena ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YSCALE) : 1.0f,
  };
  float scale_z = vte.vport_z_scale_ena ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_ZSCALE) : 1.0f;
  float offset_base_xy[] = {
      vte.vport_x_offset_ena ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XOFFSET) : 0.0f,
      vte.vport_y_offset_ena ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YOFFSET) : 0.0f,
  };
  float offset_z = vte.vport_z_offset_ena ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_ZOFFSET) : 0.0f;
  float offset_add_xy[2] = {};
  if (sc.vtx_window_offset_enable) {
    auto wo = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
    offset_add_xy[0] += float(wo.window_x_offset);
    offset_add_xy[1] += float(wo.window_y_offset);
  }
  if (vtx.pix_center == xenos::PixelCenter::kD3DZero) {
    offset_add_xy[0] += 0.5f;
    offset_add_xy[1] += 0.5f;
  }
  const uint32_t xy_max[] = {D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX};
  float z_min, z_max, ndc_scale[3], ndc_offset[3];
  if (clip.clip_disable) {
    for (uint32_t i = 0; i < 2; ++i) {
      out.xy_offset[i] = 0;
      uint32_t extent = std::min(xenos::kTexture2DCubeMaxWidthHeight, xy_max[i]);
      out.xy_extent[i] = extent;
      float extent_f = float(extent);
      float px_to_ndc = 2.0f / extent_f;
      ndc_scale[i] = scale_xy[i] * px_to_ndc;
      ndc_offset[i] = (offset_base_xy[i] - extent_f * 0.5f + offset_add_xy[i]) * px_to_ndc;
    }
    z_min = 0.0f;
    z_max = 1.0f;
    ndc_scale[2] = scale_z;
    ndc_offset[2] = offset_z;
  } else {
    for (uint32_t i = 0; i < 2; ++i) {
      float offset_axis = offset_base_xy[i] + offset_add_xy[i];
      float scale_axis = scale_xy[i];
      float scale_abs = std::abs(scale_axis);
      float max_f = float(xy_max[i]);
      uint32_t a0 = uint32_t(std::clamp(offset_axis - scale_abs, 0.0f, max_f));
      uint32_t a1 = uint32_t(std::clamp(offset_axis + scale_abs, 0.0f, max_f));
      uint32_t extent = a1 - a0;
      out.xy_offset[i] = a0;
      out.xy_extent[i] = extent;
      if (extent) {
        float extent_f = float(extent);
        ndc_scale[i] = scale_axis * 2.0f / extent_f;
        ndc_offset[i] = (offset_axis - (float(a0) + extent_f * 0.5f)) * 2.0f / extent_f;
      } else {
        ndc_scale[i] = 1.0f;
        ndc_offset[i] = 0.0f;
      }
    }
    float host_offset_z, host_scale_z;
    if (clip.dx_clip_space_def) {
      host_offset_z = offset_z;
      host_scale_z = scale_z;
      ndc_scale[2] = 1.0f;
      ndc_offset[2] = 0.0f;
    } else {
      host_offset_z = offset_z - scale_z;
      host_scale_z = scale_z * 2.0f;
      ndc_scale[2] = 0.5f;
      ndc_offset[2] = 0.5f;
    }
    if (pixel_shader_writes_depth) {
      z_min = 0.0f;
      z_max = 1.0f;
    } else {
      z_min = std::clamp(host_offset_z, 0.0f, 1.0f);
      z_max = std::clamp(host_offset_z + host_scale_z, 0.0f, 1.0f);
      if (z_min > z_max) {
        std::swap(z_min, z_max);
        ndc_scale[2] = -ndc_scale[2];
        ndc_offset[2] = 1.0f - ndc_offset[2];
      }
    }
  }
  out.z_min = z_min;
  out.z_max = z_max;
  ndc_scale[1] = -ndc_scale[1];  // origin_bottom_left
  ndc_offset[1] = -ndc_offset[1];
  for (uint32_t i = 0; i < 3; ++i) {
    out.ndc_scale[i] = ndc_scale[i];
    out.ndc_offset[i] = ndc_offset[i];
  }
}

// surface_width: the host surface's width (RenderTargets::WidthFor), the pitch unless predicated
// tiles lie side by side on it (Double Dragon Neon: four of 480 on a 1920-wide scene, drawn
// once over all of it).
void HostScissor(const RegisterFile& regs, Scissor& out, uint32_t surface_width) {
  auto tl = regs.Get<reg::PA_SC_WINDOW_SCISSOR_TL>();
  auto br = regs.Get<reg::PA_SC_WINDOW_SCISSOR_BR>();
  int32_t tl_x = int32_t(tl.tl_x), tl_y = int32_t(tl.tl_y);
  int32_t br_x = int32_t(br.br_x), br_y = int32_t(br.br_y);
  if (!tl.window_offset_disable) {
    auto wo = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
    tl_x += wo.window_x_offset;
    tl_y += wo.window_y_offset;
    br_x += wo.window_x_offset;
    br_y += wo.window_y_offset;
  }
  auto stl = regs.Get<reg::PA_SC_SCREEN_SCISSOR_TL>();
  auto sbr = regs.Get<reg::PA_SC_SCREEN_SCISSOR_BR>();
  tl_x = std::max(tl_x, int32_t(stl.tl_x));
  tl_y = std::max(tl_y, int32_t(stl.tl_y));
  br_x = std::min(br_x, int32_t(sbr.br_x));
  br_y = std::min(br_y, int32_t(sbr.br_y));
  const uint32_t pitch = std::max(regs.Get<reg::RB_SURFACE_INFO>().surface_pitch, surface_width);
  tl_x = std::min(tl_x, int32_t(pitch));
  br_x = std::min(br_x, int32_t(pitch));
  tl_x = std::max(tl_x, 0);
  tl_y = std::max(tl_y, 0);
  br_x = std::max(br_x, tl_x);
  br_y = std::max(br_y, tl_y);
  out.offset[0] = uint32_t(tl_x);
  out.offset[1] = uint32_t(tl_y);
  out.extent[0] = uint32_t(br_x - tl_x);
  out.extent[1] = uint32_t(br_y - tl_y);
}

// ---- pipeline description ----

struct PipelineKey {
  const void* vs;  // translation objects (stable for the cache's lifetime)
  const void* ps;
  uint32_t gs_key;
  uint8_t topology_type;  // D3D12_PRIMITIVE_TOPOLOGY_TYPE
  uint8_t strip_cut;      // 0 none, 1 0xFFFF, 2 0xFFFFFFFF
  uint8_t cull;           // D3D12_CULL_MODE
  uint8_t wireframe;
  uint8_t front_ccw;
  uint8_t depth_clip;
  uint8_t samples;
  uint8_t disable_raster;
  int32_t depth_bias;
  float slope_scaled_depth_bias;
  uint8_t depth_enable, depth_write, depth_func, stencil_enable;
  uint8_t stencil_read_mask, stencil_write_mask;
  uint8_t front[4], back[4];  // fail, depth fail, pass, func (D3D12 values)
  uint8_t num_rts;
  uint8_t tessellation;  // 0 none, else 1 + xenos::TessellationMode (the vertex shader is a domain one)
  uint8_t pad[4];
  DXGI_FORMAT dsv;
  DXGI_FORMAT rtv[4];
  struct Rt {
    uint8_t blend, src, dst, op, src_a, dst_a, op_a, mask;
  } rt[4];
  uint8_t pad_end[4];
};
// No implicit padding: keys are hashed and stored as bytes, and a copy need not carry padding.
static_assert(offsetof(PipelineKey, depth_bias) == 28 && offsetof(PipelineKey, dsv) == 56 &&
              offsetof(PipelineKey, rt) == 76 && sizeof(PipelineKey) == 112);
// Bump when PipelineKey's layout or the meaning of a field changes: keys are stored on disk
// (PipelineStore) and an old file is then discarded.
// 2: depth bias zero with dynamic depth bias; 3: pixel shaders specialized for unsigned textures;
// 4: tessellation; 5: SDK patches 0049-0055 (the pixel modification bit that was textures_unorm8
// is now rt0_premult_rgb_src_alpha, and the translation of every shader changed)
// (4 again with a kit before 0049: its translations are the ones version 4 stored.)
constexpr uint32_t kPipelineKeyVersion = REXNATIVE_SDK_0049 ? 5 : 4;

enum class BlendFactor : uint8_t {
  kZero,
  kOne,
  kSrcColor,
  kInvSrcColor,
  kSrcAlpha,
  kInvSrcAlpha,
  kDestColor,
  kInvDestColor,
  kDestAlpha,
  kInvDestAlpha,
  kBlendFactor,
  kInvBlendFactor,
  kSrcAlphaSat,
};
constexpr BlendFactor kBlendFactorMap[32] = {
    BlendFactor::kZero,        BlendFactor::kOne,
    BlendFactor::kZero,        BlendFactor::kZero,
    BlendFactor::kSrcColor,    BlendFactor::kInvSrcColor,
    BlendFactor::kSrcAlpha,    BlendFactor::kInvSrcAlpha,
    BlendFactor::kDestColor,   BlendFactor::kInvDestColor,
    BlendFactor::kDestAlpha,   BlendFactor::kInvDestAlpha,
    BlendFactor::kBlendFactor, BlendFactor::kInvBlendFactor,
    BlendFactor::kBlendFactor, BlendFactor::kInvBlendFactor,
    BlendFactor::kSrcAlphaSat,
};
constexpr BlendFactor kBlendFactorAlphaMap[32] = {
    BlendFactor::kZero,        BlendFactor::kOne,
    BlendFactor::kZero,        BlendFactor::kZero,
    BlendFactor::kSrcAlpha,    BlendFactor::kInvSrcAlpha,
    BlendFactor::kSrcAlpha,    BlendFactor::kInvSrcAlpha,
    BlendFactor::kDestAlpha,   BlendFactor::kInvDestAlpha,
    BlendFactor::kDestAlpha,   BlendFactor::kInvDestAlpha,
    BlendFactor::kBlendFactor, BlendFactor::kInvBlendFactor,
    BlendFactor::kBlendFactor, BlendFactor::kInvBlendFactor,
    BlendFactor::kSrcAlphaSat,
};
// A render target's blending as RB_BLENDCONTROL<i> sets it: none is one, zero, add.
struct RtBlend {
  BlendFactor src = BlendFactor::kOne, dst = BlendFactor::kZero, src_a = BlendFactor::kOne,
              dst_a = BlendFactor::kZero;
  uint32_t op = 0, op_a = 0;
  bool Blends() const {
    return src != BlendFactor::kOne || dst != BlendFactor::kZero || op != 0 ||
           src_a != BlendFactor::kOne || dst_a != BlendFactor::kZero || op_a != 0;
  }
};
RtBlend GetRtBlend(const RegisterFile& regs, uint32_t i) {
  const auto bc = regs.Get<reg::RB_BLENDCONTROL>(kBlendControlRegs[i]);
  return {kBlendFactorMap[uint32_t(bc.color_srcblend) & 31],
          kBlendFactorMap[uint32_t(bc.color_destblend) & 31],
          kBlendFactorAlphaMap[uint32_t(bc.alpha_srcblend) & 31],
          kBlendFactorAlphaMap[uint32_t(bc.alpha_destblend) & 31],
          uint32_t(bc.color_comb_fcn),
          uint32_t(bc.alpha_comb_fcn)};
}
constexpr D3D12_BLEND kD3DBlend[] = {
    D3D12_BLEND_ZERO,          D3D12_BLEND_ONE,
    D3D12_BLEND_SRC_COLOR,     D3D12_BLEND_INV_SRC_COLOR,
    D3D12_BLEND_SRC_ALPHA,     D3D12_BLEND_INV_SRC_ALPHA,
    D3D12_BLEND_DEST_COLOR,    D3D12_BLEND_INV_DEST_COLOR,
    D3D12_BLEND_DEST_ALPHA,    D3D12_BLEND_INV_DEST_ALPHA,
    D3D12_BLEND_BLEND_FACTOR,  D3D12_BLEND_INV_BLEND_FACTOR,
    D3D12_BLEND_SRC_ALPHA_SAT,
};
constexpr D3D12_BLEND_OP kD3DBlendOp[8] = {
    D3D12_BLEND_OP_ADD,          D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX,
    D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_OP_ADD,      D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_ADD};

// ---- samplers ----

// Every sampler field the guest's fetch constant and shader binding select, packed losslessly.
struct SamplerKey {
  uint32_t clamp_x : 3 = 0, clamp_y : 3 = 0, clamp_z : 3 = 0;  // xenos::ClampMode
  uint32_t border : 2 = 0;                                     // xenos::BorderColor
  uint32_t aniso : 3 = 0;                                      // xenos::AnisoFilter
  uint32_t mag_linear : 1 = 0, min_linear : 1 = 0, mip_linear : 1 = 0, mip_base_map : 1 = 0;
  uint32_t mip_min_level : 4 = 0;  // below xenos::kTextureMaxMips
  // Negative LOD bias in quarter levels, of linearly filtered textures with mips only (the
  // upscaler's scene, Upscaler::mip_bias_quarters).
  uint32_t lod_bias : 4 = 0;
  uint32_t force_bc_w_to_max : 1 = 0;  // border alpha 1 (Xenia Canary d0dd989)
  uint32_t reserved : 5 = 0;
  uint32_t value() const { return std::bit_cast<uint32_t>(*this); }
};
static_assert(sizeof(SamplerKey) == sizeof(uint32_t));

xenos::ClampMode NormalizeClampMode(xenos::ClampMode m) {
  if (m == xenos::ClampMode::kClampToHalfway) return xenos::ClampMode::kClampToEdge;
  if (m == xenos::ClampMode::kMirrorClampToHalfway || m == xenos::ClampMode::kMirrorClampToBorder)
    return xenos::ClampMode::kMirrorClampToEdge;
  return m;
}

// `min_aniso`: --rexnative_anisotropy (DrawRenderer::Impl::min_aniso); `lod_bias`: the
// draw's SamplerKey::lod_bias.
SamplerKey GetSamplerKey(const RegisterFile& regs, const DxbcShader::SamplerBinding& binding,
                         xenos::AnisoFilter min_aniso, uint32_t lod_bias) {
  xenos::TextureFetch fetch = regs.GetTextureFetch(binding.fetch_constant);
  SamplerKey k{};
  xenos::ClampMode cx, cy, cz;
  texture_util::GetClampModesForDimension(fetch, cx, cy, cz);
  cx = NormalizeClampMode(cx);
  cy = NormalizeClampMode(cy);
  cz = NormalizeClampMode(cz);
  k.clamp_x = uint32_t(cx);
  k.clamp_y = uint32_t(cy);
  k.clamp_z = uint32_t(cz);
  k.border = (xenos::ClampModeUsesBorder(cx) || xenos::ClampModeUsesBorder(cy) ||
              xenos::ClampModeUsesBorder(cz))
                 ? uint32_t(fetch.border_color)
                 : uint32_t(xenos::BorderColor::k_ABGR_Black);
  k.force_bc_w_to_max = (xenos::ClampModeUsesBorder(cx) || xenos::ClampModeUsesBorder(cy) ||
                         xenos::ClampModeUsesBorder(cz)) &&
                        fetch.force_bc_w_to_max;
  uint32_t base_page, mip_min_level, mip_max_level;
  texture_util::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, &base_page,
                                                 nullptr, &mip_min_level, &mip_max_level);
  k.mip_min_level = mip_min_level;
  auto mag = binding.mag_filter == xenos::TextureFilter::kUseFetchConst ? fetch.mag_filter
                                                                        : binding.mag_filter;
  auto min = binding.min_filter == xenos::TextureFilter::kUseFetchConst ? fetch.min_filter
                                                                        : binding.min_filter;
  auto mip = binding.mip_filter == xenos::TextureFilter::kUseFetchConst ? fetch.mip_filter
                                                                        : binding.mip_filter;
  auto aniso = binding.aniso_filter == xenos::AnisoFilter::kUseFetchConst ? fetch.aniso_filter
                                                                          : binding.aniso_filter;
  aniso = std::min(aniso, xenos::AnisoFilter::kMax161);
  // Linearly filtered textures with mips get at least `min_aniso`; render targets, lookup
  // tables and other point-sampled or single-level textures keep the game's filtering.
  if (mag == xenos::TextureFilter::kLinear && min == xenos::TextureFilter::kLinear &&
      mip != xenos::TextureFilter::kBaseMap && mip_max_level > mip_min_level) {
    aniso = std::max(aniso, min_aniso);
    k.lod_bias = lod_bias;
  }
  k.aniso = uint32_t(aniso);
  if (aniso != xenos::AnisoFilter::kDisabled) {
    k.mag_linear = k.min_linear = k.mip_linear = 1;
  } else {
    k.mag_linear = mag == xenos::TextureFilter::kLinear;
    k.min_linear = min == xenos::TextureFilter::kLinear;
    k.mip_linear = mip == xenos::TextureFilter::kLinear;
  }
  k.mip_base_map = mip == xenos::TextureFilter::kBaseMap;
  // The base map of a texture with a base page is level 0 (Xenia Canary 4a863a0).
  if (k.mip_base_map && base_page) k.mip_min_level = 0;
  return k;
}

D3D12_SAMPLER_DESC SamplerDesc(const SamplerKey& k) {
  D3D12_SAMPLER_DESC d = {};
  if (xenos::AnisoFilter(k.aniso) != xenos::AnisoFilter::kDisabled) {
    d.Filter = D3D12_FILTER_ANISOTROPIC;
    d.MaxAnisotropy = 1u << (uint32_t(k.aniso) - 1);
  } else {
    d.Filter =
        D3D12_ENCODE_BASIC_FILTER(k.min_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                  k.mag_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                  k.mip_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                  D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    d.MaxAnisotropy = 1;
  }
  static const D3D12_TEXTURE_ADDRESS_MODE kAddress[] = {
      D3D12_TEXTURE_ADDRESS_MODE_WRAP,   D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
      D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
      D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
  };
  d.AddressU = kAddress[k.clamp_x];
  d.AddressV = kAddress[k.clamp_y];
  d.AddressW = kAddress[k.clamp_z];
  d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  switch (xenos::BorderColor(k.border)) {
    case xenos::BorderColor::k_ABGR_White:
      d.BorderColor[0] = d.BorderColor[1] = d.BorderColor[2] = d.BorderColor[3] = 1.0f;
      break;
    case xenos::BorderColor::k_ACBYCR_Black:
      d.BorderColor[0] = 0.5f;
      d.BorderColor[2] = 0.5f;
      break;
    case xenos::BorderColor::k_ACBCRY_Black:
      d.BorderColor[1] = 0.5f;
      d.BorderColor[2] = 0.5f;
      break;
    default:
      break;
  }
  if (k.force_bc_w_to_max) d.BorderColor[3] = 1.0f;
  d.MipLODBias = float(k.lod_bias) * -0.25f;
  d.MinLOD = float(k.mip_min_level);
  if (k.mip_base_map) {
    d.MaxLOD = d.MinLOD;
    if (xenos::AnisoFilter(k.aniso) == xenos::AnisoFilter::kDisabled) d.MaxLOD += 0.25f;
  } else {
    d.MaxLOD = FLT_MAX;
  }
  return d;
}

// Whether `size` bytes at `a` and `b` are equal: 16 bytes at a time, four per round, no
// ordering (cheaper than memcmp).
inline bool Equal(const void* a, const void* b, uint32_t size) {
  auto* x = static_cast<const uint8_t*>(a);
  auto* y = static_cast<const uint8_t*>(b);
  auto load = [](const uint8_t* p) {
    return simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(p));
  };
  auto zero = [](simde__m128i v) {
    return simde_mm_movemask_epi8(simde_mm_cmpeq_epi8(v, simde_mm_setzero_si128())) == 0xFFFF;
  };
  uint32_t i = 0;
  for (; i + 64 <= size; i += 64) {
    const simde__m128i d = simde_mm_or_si128(
        simde_mm_or_si128(simde_mm_xor_si128(load(x + i), load(y + i)),
                          simde_mm_xor_si128(load(x + i + 16), load(y + i + 16))),
        simde_mm_or_si128(simde_mm_xor_si128(load(x + i + 32), load(y + i + 32)),
                          simde_mm_xor_si128(load(x + i + 48), load(y + i + 48))));
    if (!zero(d)) return false;
  }
  for (; i + 16 <= size; i += 16)
    if (!zero(simde_mm_xor_si128(load(x + i), load(y + i)))) return false;
  return i == size || std::memcmp(x + i, y + i, size - i) == 0;
}

// A constant buffer that is re-uploaded only when its bytes change within a frame. `last`
// holds the bytes of the current upload (the largest CBV is 256 float4 = 4 KB): new data is
// compared with it, and an upload streams it into upload memory that the CPU never reads back.
// gpu == 0: nothing current uploaded.
struct CachedCbv {
  static constexpr uint32_t kMaxSize = 256 * 16;
  alignas(16) uint8_t last[kMaxSize];
  uint32_t size = 0;
  D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
  D3D12_GPU_VIRTUAL_ADDRESS bound = 0;  // list state (ResetListState)
  // Forgets the upload, whose memory may be recycled: the next commit uploads `last` again.
  void Reset() {
    size = 0;
    gpu = 0;
  }
};

// Float constants packed by a shader's constant_register_map (UpdateBindings) straight into
// `cb.last`, compared with what was there on the way (one register = 16 bytes = one SSE
// load/store, no calls); 16 zero bytes for no shader or no constants (a CBV needs some data).
void PackFloats(CachedCbv& cb, const DxbcShader* shader, const uint32_t* regs, uint32_t reg_base) {
  const Shader::ConstantRegisterMap* map = shader ? &shader->GetConstantRegisterMap() : nullptr;
  const uint32_t n = map ? map->float_count : 0;  // the bitmap's population count
  if (!n) {
    static constexpr uint8_t kZero[16] = {};
    if (cb.size != 16 || !Equal(cb.last, kZero, 16)) {
      std::memset(cb.last, 0, 16);
      cb.size = 16;
      cb.gpu = 0;
    }
    return;
  }
  const uint32_t size = n * 16;
  const bool resized = cb.size != size;
  cb.size = size;
  simde__m128i* out = reinterpret_cast<simde__m128i*>(cb.last);
  simde__m128i diff = simde_mm_setzero_si128();
  for (uint32_t i = 0; i < 4; ++i) {
    uint64_t bits = map->float_bitmap[i];
    const uint32_t* base = regs + reg_base + (i << 8);
    while (bits) {
      const uint32_t b = uint32_t(std::countr_zero(bits));
      bits &= bits - 1;
      const simde__m128i v =
          simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(base + (b << 2)));
      diff = simde_mm_or_si128(diff, simde_mm_xor_si128(v, simde_mm_load_si128(out)));
      simde_mm_store_si128(out++, v);
    }
  }
  if (resized ||
      simde_mm_movemask_epi8(simde_mm_cmpeq_epi8(diff, simde_mm_setzero_si128())) != 0xFFFF)
    cb.gpu = 0;
}

}  // namespace

struct DrawRenderer::Impl {
  NativeRenderer& r;
  DrawRenderer::Stats& stats;
  ID3D12Device* device = nullptr;
  rex::kernel::GuestAddressSpace* memory = nullptr;
  const uint8_t* membase = nullptr;
  ShaderCache shaders;
  uint64_t translations_seen = 0;  // shaders.stats() at the previous EndFrame
  double translate_us_seen = 0;
  BoolSpecializer vs_bools{shaders}, ps_bools{shaders};
  bool bool_specialize = REXCVAR_GET(rexnative_bool_specialize);
  ComPtr<ID3D12RootSignature> root_signature;
  // Its twin for tessellated draws: the vertex constants visible to the domain shader.
  ComPtr<ID3D12RootSignature> root_signature_ds;
  ID3D12RootSignature* bound_root_signature = nullptr;  // list state (ResetListState)
  uint64_t root_signature_hash = 0;  // names in the pipeline library depend on it

  // Shared memory: guest physical memory mirror and its page validity (cleared by CPU writes).
  ComPtr<ID3D12Resource> shared;
  // Its state in the list being recorded. Buffers are created in the common state and decay to
  // it when ExecuteCommandLists completes, so every new list starts from there (SyncListFrame,
  // and InvalidateListState after a submission).
  D3D12_RESOURCE_STATES shared_state = D3D12_RESOURCE_STATE_COMMON;
  D3D12_GPU_VIRTUAL_ADDRESS shared_gpu = 0;
  // Reserved shared buffer: which chunks have memory (set under shared_map_mutex, read without
  // it), and the tile heaps behind them. False: a committed buffer.
  bool shared_tiled = false;
  std::atomic<uint64_t> shared_mapped[kSharedChunkCount / 64] = {};
  std::mutex shared_map_mutex;
  std::vector<ComPtr<ID3D12Heap>> shared_heaps;
  uint32_t shared_mapped_chunks = 0;
  std::unique_ptr<std::atomic<uint64_t>[]> valid;
  void* invalidation_handle = nullptr;
  // Memexport: pages a memexport draw writes, one bit per page, set in guest order by
  // RequestMemexport (Prepare). RequestRange copies nothing into them, so guest memory older than
  // the export never overwrites what the GPU wrote; a guest write that faults on one clears its
  // bit (InvalidationThunk) and the page is copied again as usual. The readback writes guest
  // memory through the physical membase, which no watch sees.
  std::unique_ptr<std::atomic<uint64_t>[]> gpu_written;
  std::atomic<bool> gpu_written_any{false};
  uint8_t* guest_physical = nullptr;  // membase, written by the memexport readback
  bool memexport_on = REXCVAR_GET(rexnative_memexport);
  bool memexport_readback = REXCVAR_GET(rexnative_memexport_readback);
  bool memexport_draw_logged = false, memexport_flush_logged = false;
  // Prepare: the draw after a memexport draw starts a copy segment, so its copies are not
  // recorded ahead of the export.
  bool segment_after_memexport = false;
  // Destination ranges (rex::gpu::draw_state::AddMemExportRanges): RequestMemexport's (guest thread with
  // the render thread) and Draw's (render thread).
  std::vector<rex::gpu::draw_state::MemExportRange> prep_memexport_ranges,
      draw_memexport_ranges;
  // Readback batch (render thread). Each range's bytes before the batch's first export to it are
  // copied to memexport_before at `offset` (SnapshotMemexport); FlushMemexport copies the ranges
  // again into memexport_after, submits the frame so far, waits for it and writes the bytes that
  // differ into guest memory, as Xenia Canary's readback does per draw: the ranges are larger
  // than what the shaders write, and the rest may have been written by the CPU meanwhile.
  struct MemexportPending {
    uint32_t start, size, offset;
    // memexport_issue holds the range's guest bytes at the draw's issue, at `offset`.
    bool issued;
  };
  std::vector<MemexportPending> memexport_pending;
  // Guest memory under the pending ranges when the game issued their first draws (DrawPrep::
  // memexport_guest), at their readback offsets; MergeMemexport.
  std::vector<uint8_t> memexport_issue;
  // Prepare: where RequestMemexport copies the destinations' guest bytes (null: not wanted).
  std::vector<uint8_t>* prep_memexport_guest = nullptr;
  uint32_t memexport_used = 0, memexport_capacity = 0;  // bytes of each readback buffer
  ComPtr<ID3D12Resource> memexport_before, memexport_after;
  // The asynchronous readback (--rexnative_memexport_readback_async): at the Swap the frame's
  // ranges are copied into its `after` buffer at the end of the frame and handed over here with
  // their buffers, and merged into guest memory once the frame's fence has passed (before a
  // texture or a synchronous readback needs them, waiting then). The next frame records into
  // the other pair of buffers (`spare`), so the two alternate.
  struct MemexportInFlight {
    bool active = false;
    uint64_t fence = 0;
    std::vector<MemexportPending> pending;
    std::vector<uint8_t> issue;
    uint32_t used = 0, capacity = 0;
    ComPtr<ID3D12Resource> before, after;
  } memexport_inflight;
  uint32_t memexport_spare_capacity = 0;
  ComPtr<ID3D12Resource> memexport_spare_before, memexport_spare_after;
  // Ranges the Swap's readbacks held lately, with the last frame of each (DeferMemexport).
  struct MemexportRecent {
    uint32_t start, size;
    uint64_t frame;
  };
  std::vector<MemexportRecent> memexport_recent;
  static constexpr uint64_t kMemexportSteadyFrames = 8;
  bool memexport_async =REXCVAR_GET(rexnative_memexport_readback_async);
  enum MemexportFlush : uint32_t { kFlushTextures, kFlushFull, kFlushSwap, kFlushReasons };
  // Indexed memexport draws: shared memory is a UAV for them and cannot be their index buffer
  // too, so their indices are copied here first (like the Xenos backend's scratch buffer).
  ComPtr<ID3D12Resource> memexport_indices;
  uint32_t memexport_indices_size = 0;
  D3D12_RESOURCE_STATES memexport_indices_state = D3D12_RESOURCE_STATE_COMMON;
  std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> memexport_retired;  // (fence, buffer)
  // Summed over --rexnative_memexport's summary window (MemexportFrame).
  struct MemexportCounters {
    uint64_t frames = 0, draws = 0, flushes = 0, flush_by[kFlushReasons] = {};
    uint64_t bytes = 0, changed = 0, kept = 0, wait_ns = 0, wait_max_ns = 0;
    uint64_t async_waits = 0;  // asynchronous readbacks that had to wait
  } mx;
  // Without the render thread: the copies of the draw being recorded. With it, Prepare
  // (guest thread) writes into the batch's vector instead: this one is the render thread's.
  std::vector<VertexCopy> copies;
  // Fence (or Prepare's tag) RequestRange tags vertex upload memory with.
  uint64_t upload_fence = 0;
  // Render thread mode: vertex_upload belongs to the guest thread (Prepare/EndFramePrepare).
  bool threaded = false;
  uint64_t prep_upload_bytes = 0, prep_uploads = 0;
  PrepareDiag prep_diag;  // the guest thread's, until EndFramePrepare hands it over
  // Copy segments (DrawRenderer::Prepare): what the current segment's draws read. Watched
  // ranges are copied in whole pages, so their reads are kept one bit per page, valid in the
  // 64-page words whose epoch is the segment's. Unwatched ranges (inline vertices, packed
  // back to back in the guest's command buffer and often several to a page) are copied to the
  // byte, so their reads are kept as byte intervals.
  struct Read {
    uint32_t begin, end;
    bool exact;
  };
  // This many exact intervals end the segment: the overlap test scans them all.
  static constexpr size_t kSegmentExactLimit = 64;
  uint32_t segment_epoch = 1;
  std::unique_ptr<uint32_t[]> segment_word_epoch;
  std::unique_ptr<uint64_t[]> segment_pages;
  std::vector<std::pair<uint32_t, uint32_t>> segment_exact;
  // The draw being prepared: its ranges, and whether one of its copies overwrites memory the
  // segment reads.
  std::vector<Read> draw_reads;
  bool preparing = false, segment_conflict = false;
  static uint64_t PageMask(uint32_t w, uint32_t first, uint32_t last) {
    uint64_t m = ~0ull;
    if (w == first >> 6) m &= ~0ull << (first & 63);
    if (w == last >> 6) m &= ~0ull >> (63 - (last & 63));
    return m;
  }
  void NewSegment() {
    ++segment_epoch;
    segment_exact.clear();
    if (coherency) coherency->segment_reads.clear();
  }
  bool SegmentReads(uint32_t begin, uint32_t end) const {
    for (const auto& [b, e] : segment_exact)
      if (b < end && begin < e) return true;
    const uint32_t first = begin >> kPageShift, last = (end - 1) >> kPageShift;
    for (uint32_t w = first >> 6; w <= last >> 6; ++w)
      if (segment_word_epoch[w] == segment_epoch && (segment_pages[w] & PageMask(w, first, last)))
        return true;
    return false;
  }
  void SegmentAdd(const Read& read) {
    if (read.exact) {
      // Successive inline blocks are separated by the draw packets and constant writes around
      // them: the merged interval covers those too, which no draw copies.
      constexpr uint32_t kMergeGap = 16 << 10;
      if (!segment_exact.empty() && segment_exact.back().second + kMergeGap >= read.begin &&
          read.end + kMergeGap >= segment_exact.back().first) {
        auto& last = segment_exact.back();
        last = {std::min(last.first, read.begin), std::max(last.second, read.end)};
      } else {
        segment_exact.emplace_back(read.begin, read.end);
      }
      return;
    }
    const uint32_t first = read.begin >> kPageShift, last = (read.end - 1) >> kPageShift;
    for (uint32_t w = first >> 6; w <= last >> 6; ++w) {
      if (segment_word_epoch[w] != segment_epoch) {
        segment_word_epoch[w] = segment_epoch;
        segment_pages[w] = 0;
      }
      segment_pages[w] |= PageMask(w, first, last);
    }
  }

  UploadPool vertex_upload{16u << 20};
  // Write-back pages, written with streaming stores (CommitCbv).
  UploadPool constant_upload{4u << 20, /*cpu_cached=*/true};

  // Descriptors.
  ComPtr<ID3D12DescriptorHeap> view_heap, sampler_heap;
  uint32_t view_stride = 0, sampler_stride = 0;
  D3D12_CPU_DESCRIPTOR_HANDLE view_cpu{}, sampler_cpu{};
  D3D12_GPU_DESCRIPTOR_HANDLE view_gpu{}, sampler_gpu{};
  uint32_t views_allocated = kViewTableStart + kFirstTexture;  // heap indices handed out so far
  std::vector<uint32_t> free_views;  // heap indices of evicted textures' views
  uint32_t samplers_allocated = 0;
  // Each texture resource's views: (XXH3 of the SRV desc, table index). The views of a texture
  // the cache evicts go back to free_views (ReleaseViews).
  std::unordered_map<ID3D12Resource*, std::vector<std::pair<uint64_t, uint32_t>>> srv_views;
  std::unordered_map<uint32_t, uint32_t> sampler_indices;  // SamplerKey::value()
  // Direct-mapped memo in front of srv_views: (resource, component mapping, signed, fetch
  // dimension) -> descriptor index; a hit skips TextureDescriptor's desc build, XXH3 and map
  // lookup. Every other field of the SRV desc (format, view dimension, mips, array size) is fixed
  // per resource, so the key determines the index while the resource lives; ReleaseViews drops
  // the entries of evicted ones, whose addresses new resources may reuse.
  struct SrvMemo {
    ID3D12Resource* resource = nullptr;
    uint32_t mapping = 0;
    uint8_t is_signed = 0, dimension = 0xFF;
    uint32_t index = 0;
  };
  static constexpr uint32_t kSrvMemoBits = 12;
  std::unique_ptr<SrvMemo[]> srv_memo = std::make_unique<SrvMemo[]>(size_t(1) << kSrvMemoBits);
  // Direct-mapped memo in front of GetSamplerKey + sampler_indices: (6 fetch dwords, binding
  // mag/min/mip/aniso) -> sampler index; the sampler key is a function of exactly those.
  struct SamplerMemo {
    uint32_t fetch[6] = {};
    uint8_t filters[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    uint32_t lod_bias = 0;
    uint32_t index = 0;
  };
  static constexpr uint32_t kSamplerMemoBits = 10;
  std::unique_ptr<SamplerMemo[]> sampler_memo =
      std::make_unique<SamplerMemo[]>(size_t(1) << kSamplerMemoBits);
  xenos::AnisoFilter min_aniso = xenos::AnisoFilter::kDisabled;  // --rexnative_anisotropy
  int32_t aniso_samples = 0;  // the value min_aniso was made from (EndFrame follows a change)
  // Fetch constants a shader reads (texture and sampler bindings), its descriptor table size and
  // its last BindMemo entry (checked before hashing), direct-mapped by shader.
  struct BindMemo;
  struct ShaderSlots {
    const DxbcShader* shader = nullptr;
    uint32_t mask = 0;   // fetch constants read
    uint32_t count = 0;  // bits in mask
    uint32_t n = 0;      // descriptor table entries (max bindless index + 1, at most 64)
    BindMemo* last = nullptr;
    // Takes the slot for `shader`. Cold and out of line: its loops vectorize with 256-bit
    // loads, and inlined they would make Draw run VZEROUPPER before its calls (build.sh).
    [[gnu::cold, gnu::noinline]] void Assign(const DxbcShader& shader);
  };
  ShaderSlots shader_slots[512];
  // Whole-shader binding memo, 2-way set-associative by (shader, the fetch constants it reads):
  // the descriptor table the shader's textures and samplers resolved to and the texture signs it
  // set. Valid while every texture it bound is unchanged (TextureCache::Unchanged: no guest
  // write, no resolve into it); `epoch` is the TextureCache::change_epoch at which that was last
  // known, so while the epoch stays the same the per-texture checks are skipped. A hit skips
  // TextureCache::Get and the descriptor memos for the whole shader. Keying on the fetch
  // constants keeps one entry per texture set a shader is drawn with (one entry per shader missed
  // ~900 times per frame on the race). Shaders with a missing texture are not memoized.
  struct BindMemo {
    static constexpr uint32_t kMaxSlots = 16, kMaxBound = 32, kMaxIndices = 64;
    // Fields a hit reads, packed so a hit reads one contiguous run (entry[] only when the epoch
    // moved, or at its first hit in a frame).
    const DxbcShader* shader = nullptr;
    uint32_t lod_bias = 0;  // the samplers' (TextureBindContext::lod_bias)
    uint64_t epoch = 0;
    uint64_t used = 0;  // bind_clock at the last fill or set lookup (the set's replacement order)
    uint64_t touched = 0;  // the frame fence its textures were last marked used with
    uint32_t bound = 0;    // textures bound, in order: their cache entries and signs[] writes
    uint32_t textures = 0;
    // The shader's fetch constants in ShaderSlots::mask order (count x 6 dwords), then its
    // descriptor table (n), then one signs[] write per bound texture (slot | value << 8).
    uint32_t data[kMaxSlots * 6 + kMaxIndices + kMaxBound];
    TextureHandle entry[kMaxBound];
  };
  static constexpr uint32_t kBindMemoSetBits = 11;
  std::unique_ptr<BindMemo[]> bind_memo =
      std::make_unique<BindMemo[]>(size_t(2) << kBindMemoSetBits);
  uint64_t bind_clock = 0;

  // Pipelines by PipelineKey hash. With --rexnative_async_pipelines new ones compile on
  // pso_threads and the draws that need them are skipped until they are ready
  // (stats.pso_pending). With pipeline_wait such a frame is not shown (FrameIncomplete): the
  // previous frame stays on screen while this one waits at its end for every pipeline its
  // draws skipped (WaitForPipelines, at most kPipelineWaitBudget per frame), compiled meanwhile
  // on all but two hardware threads, so no frame is shown with draws missing. A scene's first
  // frame needs many at once (180 at race start); a frame mid-race seldom needs more than one.
  // Waiting at each draw instead compiled one pipeline at a time, as the next draw requested
  // its own only once the previous one's was ready. Entries are never removed.
  // With --rexnative_pipeline_cache every new pipeline is recorded in `store`; the next run
  // translates and creates the recently used ones at start-up (Prewarm, a slice per frame) and
  // the workers load them from `library` instead of compiling them again. A record no recent
  // session used leaves the store: it stays the size of what the player plays.
  enum : uint8_t { kCompiling, kReady, kFailed };
  struct Pipeline {
    ComPtr<ID3D12PipelineState> pso;
    std::atomic<uint8_t> state{kCompiling};
    // The store record the pipeline was prewarmed from: the first draw that uses it touches the
    // record (marked used this session), then this is kNoEntry again (draw thread only).
    uint32_t store_entry = PipelineStore::kNoEntry;
    bool prewarm = false;  // its job was queued in prewarm_jobs (draw thread only)
    // A specialization whose draws use their unspecialized shaders' pipeline until it is ready
    // (draw thread only).
    bool behind_generic = false;
    uint64_t pending_frame = ~0ull;  // last frame it was added to frame_pending (draw thread)
  };
  std::unordered_map<uint64_t, std::unique_ptr<Pipeline>> pipelines;
  struct PipelineJob {
    Pipeline* target;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;  // bytecode and root signature outlive the job
    bool logged = false;                      // a draw needed it new: its compile time is logged
  };
  std::vector<std::thread> pso_threads;
  std::mutex pso_mutex;
  std::condition_variable pso_cv;        // background workers: a job was queued
  std::condition_variable pso_wait_cv;   // wait workers: a frame began waiting
  std::condition_variable pso_ready_cv;  // a job finished (notified under pso_mutex)
  bool pso_waiting = false;              // WaitForPipelines is waiting (under pso_mutex)
  std::deque<PipelineJob> pso_jobs;      // a draw is waiting for these
  std::deque<PipelineJob> prewarm_jobs;  // taken only when pso_jobs is empty
  bool pso_stopping = false;
  static constexpr std::chrono::milliseconds kPipelineWaitBudget{500};
  static constexpr std::chrono::milliseconds kPipelineMustWait{10000};
  bool pipeline_wait = false;
  // --rexnative_pipeline_hold_min: a frame is held (and waits at its end) only when this many of
  // its draws' pipelines still compile, a scene's first frame (180 at a race start); a frame
  // mid-game with a new effect or two is shown without them instead of stuttering (50 to 170 ms
  // a pipeline on the Steam Deck: Overlord II's levels held frame after frame).
  uint32_t hold_min = 1;
  bool Holds() const { return pipeline_wait && frame_pending.size() >= hold_min; }
  bool generic_pipelines = false;        // --rexnative_generic_pipelines (with worker threads)
  std::vector<Pipeline*> frame_pending;  // pipelines of the frame's skipped draws, once each
  PipelineStore store;
  // What made the pipelines created while running new (logged, kNewPipelineLog lines): a
  // shader pair or a render state no pipeline had before, bool or texture-sign variants.
  // Counted only while those lines are logged: nothing reads them afterwards.
  std::unordered_map<uint64_t, uint32_t> pipeline_states, pipeline_pairs;  // digest -> pipelines
  uint32_t new_pipelines_logged = 0;
  static constexpr uint32_t kNewPipelineLog = 64;
  static uint64_t StateDigest(const PipelineKey& key) {
    PipelineKey k = key;
    k.vs = k.ps = nullptr;
    return XXH3_64bits(&k, sizeof(k));
  }
  static uint64_t PairDigest(const PipelineKey& key) {
    const void* pair[2] = {key.vs, key.ps};
    return XXH3_64bits(pair, sizeof(pair));
  }
  std::once_flag library_open;
  PipelineLibrary library;  // pipeline workers only
  // D3D12 OPTIONS16 dynamic depth bias: pipelines are created with
  // D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS and keyed with a zero bias, and draws set it
  // with RSSetDepthBias.
  bool dynamic_depth_bias = false;
  // A stencil reference for each face (D3D12_OPTIONS14): a two-sided draw with its own back-face
  // reference (RB_STENCILREFMASK_BF) writes it, as on Xenos (Forza Horizon's foliage: 0x81 for
  // front faces, 0 for back faces, nothing culled). With one for both, the back faces wrote the
  // front's (Xenia's D3D12 backend the same). docs/NOTES.md: it does not change Forza's picture.
  bool independent_stencil_ref = false;
  // --rexnative_pixel_constant_override, parsed at Initialize.
  struct PixelOverride {
    uint64_t hash;
    uint32_t index;  // dword in the 256 constants: register * 4 + component
    uint32_t bits;
  };
  std::vector<PixelOverride> pixel_overrides;
  std::filesystem::path library_path;
  size_t prewarm_next = 0;  // into store.loaded_pipelines()
  uint32_t prewarm_failed = 0, prewarm_frames = 0;
  double prewarm_ms = 0;
  std::unordered_map<uint32_t, std::vector<uint32_t>> geometry_shaders;

  // Shader lookup memo, direct-mapped by ucode address and size (plus the immediate load
  // sequence and the vertex shader variant's binding): a hit skips ShaderCache::Load's XXH3
  // over the whole ucode. An entry also keeps the first and last dwords of the ucode it was
  // made from, so a different shader loaded at the same address with the same size misses.
  // A race binds a few hundred shaders a frame.
  struct ShaderMemo {
    static constexpr uint32_t kBits = 8, kEntries = 1u << kBits, kSample = 16;
    static uint32_t Slot(const ShaderRef& ref) {
      return ((ref.ucode ^ (ref.dwords << 16)) * 0x9E3779B1u) >> (32 - kBits);  // Fibonacci
    }
    uint32_t ucode = 0, dwords = 0, immediate_seq = 0;
    uint64_t binding = 0;
    uint32_t sample[kSample] = {};
    DxbcShader* shader = nullptr;
  };
  ShaderMemo vs_memo[ShaderMemo::kEntries], ps_memo[ShaderMemo::kEntries];
  ShaderMemo* vs_last = nullptr;  // the entry the previous draw used
  ShaderMemo* ps_last = nullptr;
  // Shaders loaded by replayed command buffers (ShaderRef::immediate_seq kReplayedShaderSeq),
  // apart from the API's: keyed by address, size and the content hash their `binding` holds, so
  // no memory is sampled and a buffer recorded again over the same addresses never evicts the
  // API's entries or reads as a shader rebound in place.
  ShaderMemo replay_vs_memo[ShaderMemo::kEntries], replay_ps_memo[ShaderMemo::kEntries];
  ShaderMemo* replay_vs_last = nullptr;
  ShaderMemo* replay_ps_last = nullptr;
  // SelectModifications is a function of the two shaders and these registers: the last call.
  struct ModsMemo {
    const DxbcShader* vs = nullptr;
    const DxbcShader* ps = nullptr;
    ShaderDrawRegs sdr;
    ShaderModifications mods;
    uint32_t ps_textures = 0;  // fetch constants the pixel shader reads (bit per constant)
  } mods_memo;
  const uint64_t signed_is_unsigned_formats = SignedViewIsUnsignedFormats();
  // Translation per shader, direct-mapped by shader: the last modification it was translated
  // with (valid translations only; they live as long as the shader cache).
  struct TranslationMemo {
    const DxbcShader* shader = nullptr;
    uint64_t modification = 0;
    DxbcShader::Translation* translation = nullptr;
  };
  TranslationMemo translation_memo[256];
  // Ready pipelines by PipelineKey hash, direct-mapped, in front of GetPipeline's map (ready
  // pipelines are never replaced or freed).
  struct PsoMemo {
    uint64_t hash = 0;
    ID3D12PipelineState* pso = nullptr;
  };
  PsoMemo pso_memo[1024];

  // Draw path counters, logged every 300 frames with --rexnative_profile.
  struct Diag {
    uint64_t frames = 0, draws = 0, mods_hits = 0, translation_hits = 0, pso_hits = 0, flushes = 0;
    PrepareDiag prep;  // with the render thread, added at each Swap (AddPrepareCounters)
    uint64_t cbv_uploads[16] = {}, cbv_bytes[16] = {};  // by root parameter
    // Textures bound, by the fetch constant state the shaders read at run time: swizzled signs
    // all unsigned, gamma RGB + unsigned A, all gamma, all signed, other; then exponent bias
    // set, LOD bias set (any signs).
    uint64_t fetch_classes[7] = {};
    // Motion vector draws, those with previous constants, those told apart from copies of their
    // mesh, and those moved with the camera (MotionHistory::Found).
    uint64_t motion_draws = 0, motion_matched = 0, motion_copies = 0, motion_camera = 0;
    uint64_t motion_moved = 0;    // previous vertices read at the previous first vertex
    uint64_t motion_nearest = 0;  // told apart from draws as alike by their first vertex
    uint64_t motion_far = 0;      // refused the nearest previous draw: its first vertex too far
    uint64_t motion_other_buffers = 0;  // moved with the camera: another mesh's buffer found
    // Draws given the camera's motion by a draw of their shader later in the frame
    // (MotionHistory::pendable), and those left without motion.
    uint64_t motion_late = 0, motion_unresolved = 0;
  } diag;
  // Where Prepare's counters go: with the render thread, which owns diag, the guest thread's own.
  PrepareDiag& PrepDiag() { return threaded ? prep_diag : diag.prep; }

  // List state.
  uint64_t list_frame = UINT64_MAX;
  uint32_t motion_ordinal = 0;  // this frame's motion draws so far (kDebugLogMotion)
  bool list_dirty = true;
  ID3D12PipelineState* bound_pso = nullptr;
  D3D_PRIMITIVE_TOPOLOGY bound_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
  D3D12_VIEWPORT bound_viewport{};
  D3D12_RECT bound_scissor{};
  float bound_blend[4] = {};
  uint32_t bound_stencil_ref = UINT32_MAX, bound_stencil_ref_back = UINT32_MAX;
  float bound_depth_bias = NAN, bound_slope_bias = NAN;
  D3D12_CPU_DESCRIPTOR_HANDLE bound_rtv[DxbcShaderTranslator::kMotionVectorRenderTarget + 1] = {};
  D3D12_CPU_DESCRIPTOR_HANDLE bound_dsv{};
  uint32_t bound_rt_count = UINT32_MAX;
  D3D12_INDEX_BUFFER_VIEW bound_ibv{};
  CachedCbv cb_system, cb_float_vs, cb_float_ps, cb_bool_loop, cb_fetch, cb_desc_vs, cb_desc_ps;
  // The motion vector pass's previous constants (b5, b6) as bound in the list.
  D3D12_GPU_VIRTUAL_ADDRESS bound_previous_float = 0, bound_previous_fetch = 0;
  MotionHistory motion_history;
  std::array<CachedCbv*, 7> Cbvs() {
    return {&cb_system, &cb_float_vs, &cb_float_ps, &cb_bool_loop,
            &cb_fetch,  &cb_desc_vs,  &cb_desc_ps};
  }

  // Oracle toggles from <capture dir>\draw-debug.txt (with --rexnative_capture_dir)
  // ("<mask> [max_draws] [skip_from] [skip_to] [shader hash]..."), read every 15 frames.
  // max_draws > 0 issues only the first N draws of a frame; draws whose vertex or pixel shader
  // ucode hash is listed are skipped (selected with kDebugOnlyListed). Hashes stay stable across
  // frames where draw indices do not.
  enum DebugBit : uint32_t {
    kDebugNoDepth = 1,  // depth and stencil off
    kDebugNoCull = 2,
    kDebugNoBlend = 4,
    kDebugNoAlphaTest = 8,
    kDebugLogDraws = 16,  // log the next frames' draws
    kDebugUploadEveryDraw = 32,
    kDebugNoDepthBias = 64,
    kDebugOnlyListed = 128,  // issue only the draws the hashes select
    kDebugSnapshots = 256,   // snap_pending (below)
    kDebugNoStencil = 512,     // stencil off, depth as the guest has it
    kDebugDepthAlways = 1024,  // depth test always passes (writes and stencil kept)
    kDebugReadDepthAlways = 2048,  // the same for the draws that test depth without writing it
    // Draws replayed from recorded command buffers (cmd_replay.h): skipped, or the only ones
    // issued. Tested before render targets are bound, so a skipped draw changes no target.
    kDebugNoCommandBuffers = 4096,
    kDebugOnlyCommandBuffers = 8192,
    kDebugNoJitter = 16384,  // the upscaler's scene drawn without its jitter
    kDebugNoMotion = 32768,  // and without its motion pipelines (with [skip_from, skip_to): those
                             // draws only, none skipped)
    kDebugNoAnchor = 65536,  // motion: no first vertex tie-break (MotionHistory::Nearer)
    kDebugLogMotion = 262144,  // log every motion draw's match while set (MotionHistory)
    kDebugNoBufferMatch = 524288,  // motion: matches not told apart by their vertex buffers
    kDebugAlternateMotion = 1048576,  // the motion bits in even frames only (A/B in one run)
    kDebugNoLateCamera = 2097152,     // motion: no camera from later in the frame (pendable)
    kDebugNoAnchor16 = 4194304,  // motion: no first vertex of 16-bit components
  };
  uint32_t debug_mask = 0, debug_max_draws = 0, frame_draws = 0, debug_poll = 0;
  // The last Draw's shaders and index, for the journal (DrawRenderer::last_draw).
  const DxbcShader* last_vs = nullptr;
  const DxbcShader* last_ps = nullptr;
  uint32_t last_index = ~0u;
  // --rexnative_journal_test_skip: the frame's draw to leave out (~0u: none), and how many were
  // left out so far.
  uint32_t test_skip_draw = ~0u, test_skips = 0;
  std::atomic<bool> upload_every_draw{false};  // kDebugUploadEveryDraw, for RequestRange's thread
  uint32_t debug_skip_from = 0, debug_skip_to = 0;
  std::string debug_path;  // empty without --rexnative_capture_dir: not polled
  std::array<uint64_t, 8> debug_hashes{};
  uint32_t debug_hash_count = 0;
  uint32_t draw_log_left = 0;  // frames still to log
  std::FILE* draw_log = nullptr;
  // 256: snapshots instead of skips. After the first draw of the next frame that uses each
  // listed hash (or, with none listed, after draw skip_from), the draw's bound single-sampled
  // targets are read back to <capture dir>\snap-f<frame>-d<draw>-{depth,c<i>}.bin, each with a
  // .txt holding "width height row_bytes dxgi_format".
  struct Snap {
    std::string stem;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12Resource> resolved;  // a multisampled target's resolve, read back instead
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    uint32_t rows = 0;
    uint64_t row_bytes = 0;
  };
  std::vector<Snap> snaps;
  uint64_t snap_fence = 0;
  uint32_t snap_pending = 0;  // bit i: listed hash i (bit 31: draw skip_from) still to snapshot
  void SnapshotTargets(CommandStream* list, const BoundTargets& targets, uint32_t draw_index);
  void Snapshot(CommandStream* list, RenderTarget* rt, const std::string& stem);
  void WriteSnapshots(uint64_t completed_fence);

  Impl(NativeRenderer& renderer, DrawRenderer::Stats& s) : r(renderer), stats(s) {}
  ~Impl() {
    if (!pso_threads.empty()) {
      {
        std::lock_guard<std::mutex> lock(pso_mutex);
        pso_stopping = true;
      }
      pso_cv.notify_all();
      pso_wait_cv.notify_all();
      for (std::thread& t : pso_threads) t.join();
      library.Save();
    }
    if (arm_thread.joinable()) {
      {
        std::lock_guard<std::mutex> lock(arm_mutex);
        arm_stopping = true;
      }
      arm_cv.notify_one();
      arm_thread.join();
    }
    if (invalidation_handle && memory)
      memory->UnregisterPhysicalMemoryInvalidationCallback(invalidation_handle);
    r.textures().SetEvictCallback(nullptr);
    if (trace.file) {
      trace.Flush();
      std::fclose(trace.file);
    }
  }

  bool Initialize();
  void Draw(const DrawState& s, const DrawPrep* prep);
  // Draw's parts. Each has one call site, in Draw.
  //
  // At the first use of a frame's command list: forgets the previous list's state.
  void SyncListFrame();
  // The translation of `shader` with `modification` (translation_memo first), null on failure.
  DxbcShader::Translation* Translated(DxbcShader& shader, uint64_t modification);
  PipelineKey BuildPipelineKey(const RegisterFile& regs, xenos::PrimitiveType prim,
                               const ShaderModifications& mods, const DxbcShader::Translation* vst,
                               const DxbcShader::Translation* pst, uint8_t strip_cut,
                               bool rasterization, bool polygonal, reg::PA_SU_SC_MODE_CNTL sc,
                               reg::RB_DEPTHCONTROL depth_control, uint32_t color_mask,
                               const BoundTargets& targets) const;
  // The draw's line in draw_log (open).
  void LogDraw(const DrawState& s, const RegisterFile& regs, uint32_t draw_index, uint32_t count,
               const DxbcShader& vs, const DxbcShader* ps, const ShaderModifications& mods,
               const PipelineKey& key, const ViewportInfo& vp, const Scissor& scissor);
  // The ready pipeline for `key` (hashed here), or null when the draw is skipped (compiling or
  // failed, counted). Drawing with the pipeline of the unspecialized shaders sets `vs` and `ps`
  // to those.
  ID3D12PipelineState* SelectPipeline(const PipelineKey& key, const DxbcShader::Translation& vst,
                                      const DxbcShader::Translation* pst, DxbcShader*& vs,
                                      DxbcShader*& ps, DxbcShader* vs_generic,
                                      DxbcShader* ps_generic, uint64_t pixel_mod,
                                      uint64_t generic_pixel_mod, const ShaderDrawRegs& sdr,
                                      xenos::PrimitiveType prim, bool must_draw);
  // Waits for one pipeline (SelectPipeline's must_draw), at most kPipelineMustWait.
  void WaitForPipeline(Pipeline* p);
  // A known GPU memory copy, done in guest memory now (EmulateGpuMemcpy); the draw is dropped.
  bool memcpy_emulation = REXCVAR_GET(rexnative_gpu_memcpy);
  // rexnative.depth_float24 (shader_translate.h ShaderDrawRegs::depth_float24).
  uint32_t depth_float24 = uint32_t(std::clamp(REXCVAR_GET(rexnative_depth_float24), 0, 2));
  uint64_t memcpy_count = 0, memcpy_bytes = 0;
  bool EmulateGpuMemcpy(const DrawState& s, const DxbcShader& vs);
  // What BindTextures reads besides the shader, and where it writes the texture signs.
  struct TextureBindContext {
    const DrawState& s;
    const RegisterFile& regs;
    CommandStream* list;
    TextureCache& texture_cache;
    uint64_t frame_fence;
    uint64_t captured;  // TextureCache::MarkCapture stamp
    uint8_t* signs;     // [32], by fetch constant: the bound textures' swizzled signs
    uint32_t lod_bias;  // SamplerKey::lod_bias of the draw's samplers
  };
  // The shader's descriptor table into `indices`; returns its entry count.
  uint32_t BindTextures(const TextureBindContext& ctx, const DxbcShader& shader, uint32_t* indices);
  void FillSystemConstants(const DrawState& s, const RegisterFile& regs, xenos::PrimitiveType prim,
                           bool polygonal, xenos::Endian index_endian, const ViewportInfo& vp,
                           uint32_t used_textures, const uint8_t* signs,
                           const BoundTargets& targets, const PipelineKey& key,
                           DxbcShaderTranslator::SystemConstants& sys);
  DxbcShader* LoadShader(ShaderMemo* table, ShaderMemo*& last, const ShaderRef& ref,
                         xenos::ShaderType type);
  DxbcShader* LoadReplayedShader(const ShaderRef& ref, xenos::ShaderType type);
  // Copies go to the end of `out`.
  bool RequestVertices(const DrawState& s, const DxbcShader& vs, std::vector<VertexCopy>& out);
  // Memexport (draws whose shaders write guest memory through the shared memory UAV).
  bool RequestMemexport(const DrawState& s, const DxbcShader& vs, const DxbcShader* ps,
                        std::vector<VertexCopy>& out);
  void MarkGpuWritten(uint32_t start, uint32_t length);
  // A memexport draw (non-indexed) whose exports overlap a vertex buffer it reads: how many
  // vertices one host draw may run before the next must see its writes, 0 for one draw.
  uint32_t MemexportChunk(const RegisterFile& regs, const DxbcShader& vs, uint32_t count) const;
  bool TexturesReadMemexport(const RegisterFile& regs, uint32_t used_textures) const;
  void SnapshotMemexport(CommandStream* list, const DrawPrep* prep);
  bool CopyMemexportIndices(CommandStream* list, uint32_t start, uint32_t bytes, bool wide,
                            D3D12_INDEX_BUFFER_VIEW* out);
  void FlushMemexport(MemexportFlush why);
  // The Swap's readback without a wait (memexport_inflight); FlushMemexport(kFlushSwap) when
  // asynchronous readback is off.
  void DeferMemexport();
  // Merges the readback in flight into guest memory: once its fence has passed, or now
  // (waiting for it) with `wait`.
  void FinishMemexportInFlight(bool wait);
  // Writes what memexport draws changed into guest memory, from their snapshots and results:
  // returns the bytes written (and adds the bytes the guest wrote meanwhile to *kept).
  uint64_t MergeMemexport(const uint8_t* before, const uint8_t* after, const uint8_t* issue,
                          const std::vector<MemexportPending>& pending, uint64_t* kept);
  void MemexportFrame(uint64_t completed_fence);
  void Prepare(const DrawState& s, uint64_t tag, DrawPrep* prep, std::vector<VertexCopy>* out,
               std::vector<AuditRange>* audit, std::vector<uint8_t>* memexport_guest);
  // A triangle fan as a host triangle list (v1, v2, v0), (v2, v3, v0)... like the plugin's
  // primitive processor; guest indices are copied raw (the VS still swaps them). The guest
  // indices are in physical memory (RequestVertices checked them); `count` >= 3. Out of line:
  // the vectorized interleaved stores are 256 bits wide, and inlined they would make Prepare
  // and Draw run VZEROUPPER before their calls (build.sh).
  [[gnu::noinline]] void WriteFanIndices(const DrawState& s, uint32_t count, bool wide,
                                         uint8_t* out) const;
  struct FanIndices {
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    uint32_t count = 0;  // host indices, 0: none (out of upload memory)
    bool wide = false;   // 32-bit
  };
  // The host indices of the triangle fan `s` (s.count >= 3) in upload memory tagged `tag`.
  FanIndices UploadFanIndices(const DrawState& s, uint64_t tag);
  // A 32-bit indexed strip with primitive reset: the host's strip cut compares all 32 bits with
  // 0xFFFFFFFF, the guest the low 24 with VGT_MULTI_PRIM_IB_RESET_INDX (the primitive
  // processor's IsResetIndexUsed). Where they would cut apart, `*out` is a copy of the indices in
  // upload memory tagged `tag`, the reset 0xFFFFFFFF and every other index its low 24 bits (in
  // guest endian: the vertex shader swaps them); 0 when the guest's own indices do. False only
  // out of upload memory.
  bool UploadReset32(const DrawState& s, uint64_t tag, D3D12_GPU_VIRTUAL_ADDRESS* out);
  void ResetListState();
  // Whether [start, start + length) lies in guest physical memory (logged once if not).
  bool InSharedMemory(uint32_t start, uint32_t length);
  bool RequestRange(uint32_t start, uint32_t length, bool watch, std::vector<VertexCopy>& out);
  // Sets (or clears) the bits of pages [first, end) in a page bitmap (valid, pending). acq_rel
  // orders what each thread wrote before it ahead of the other's reads after it: RequestRange's
  // copy_hash stores before a valid bit it clears, the watch thread's valid bits before the
  // pending bits it clears.
  static void SetPageBits(std::atomic<uint64_t>* words, uint32_t first, uint32_t end, bool set) {
    for (uint32_t q = first; q < end;) {
      const uint32_t word_end = std::min(end, (q | 63) + 1);
      const uint32_t n = word_end - q;
      const uint64_t mask = (n == 64 ? ~0ull : ((1ull << n) - 1)) << (q & 63);
      if (set)
        words[q >> 6].fetch_or(mask, std::memory_order_acq_rel);
      else
        words[q >> 6].fetch_and(~mask, std::memory_order_acq_rel);
      q = word_end;
    }
  }
  // Gives the shared buffer memory under [start, start + length) if it is reserved. Any thread;
  // the tile mappings are queued ahead of the copies the caller records afterwards.
  bool MapShared(uint32_t start, uint32_t length);
  void FlushCopies(CommandStream* list);
  void TransitionShared(CommandStream* list, D3D12_RESOURCE_STATES to);
  // Uploads cb.size bytes of cb.last unless cb.gpu is current, and binds it at `root_index`.
  bool CommitCbv(CachedCbv& cb, uint32_t root_index, CommandStream* list);
  // A motion vector draw's previous float and vertex fetch constants (b5, b6), after its own
  // are committed: the matching draw's of the previous frame (MotionHistory), or its own.
  // `fetch_constants`: its own, as uploaded; `vertex_index_offset`: its first vertex.
  void BindPreviousConstants(const DrawState& s, const DxbcShader& vs_generic, const DxbcShader* vs,
                             CommandStream* list, const uint32_t* fetch_constants,
                             uint32_t vertex_index_offset);
  bool UploadCbv(CachedCbv& cb, const void* data, uint32_t size, uint32_t root_index,
                 CommandStream* list) {
    if (cb.size != size || !Equal(cb.last, data, size)) {
      std::memcpy(cb.last, data, size);
      cb.size = size;
      cb.gpu = 0;
    }
    return CommitCbv(cb, root_index, list);
  }
  uint32_t TextureDescriptor(const TextureBinding& b, const DxbcShader::TextureBinding& tb);
  // TextureCache::EvictCallback: frees the views of evicted textures.
  void ReleaseViews(const std::vector<ID3D12Resource*>& resources);
  uint32_t SamplerDescriptor(const SamplerKey& k);
  // The pipeline for `key` (`hash`: its XXH3), added and recorded in the store if new.
  // variant (for the log): 1 the vertex, 2 the pixel shader is a bool specialization, 4 the
  // pixel shader's texture signs are specialized. `background`: a new one compiles behind the
  // pipelines draws wait for (prewarm_jobs).
  Pipeline* GetPipeline(uint64_t hash, const PipelineKey& key, const DxbcShader::Translation& vs,
                        const DxbcShader::Translation* ps, uint32_t variant,
                        bool background = false);
  // `key`'s pipeline with the depth and stencil tests off and nothing written, for the coverage
  // of a draw inside an occlusion query (occlusion.h). Compiles in the background; nullptr until
  // it is ready.
  ID3D12PipelineState* CoveragePipeline(const PipelineKey& key, const DxbcShader::Translation& vs,
                                        const DxbcShader::Translation* ps);
  // Moves a pipeline's prewarm job, if no worker has taken it yet, to the draw queue: a draw
  // waits for it now.
  void PromotePipeline(Pipeline* p);
  // At the end of a frame: waits until none of the pipelines its draws skipped is compiling,
  // within kPipelineWaitBudget.
  void WaitForPipelines();
  // Adds the pipeline under `hash` and creates it (queued on pso_threads when they run; a
  // prewarm job waits behind every draw's job).
  Pipeline* CreatePipeline(uint64_t hash, const PipelineKey& key, const DxbcShader::Translation& vs,
                           const DxbcShader::Translation* ps, bool prewarm,
                           uint32_t store_entry = PipelineStore::kNoEntry);
  // `saves`: this worker saves the library when the workers have been idle for a while.
  // `on_wait`: this worker compiles only while WaitForPipelines waits.
  void PipelineWorker(bool saves, bool on_wait);
  // Per frame: translates and queues stored pipelines from earlier runs for up to ~2 ms.
  void Prewarm();

  // A watched page may be unwatched once its valid bit is clear: the next request copies it
  // again and re-arms the watch. Unless the range must be exact, the pages around it that hold
  // no valid copy are offered for unwatching too (InvalidRunAround). Valid neighbours stay
  // watched: unwatching them too (one fault per kPluginUnwatchBlock instead of per 4 KB page)
  // tripled the bytes re-copied per frame.
  static std::pair<uint32_t, uint32_t> InvalidationThunk(void* context, uint32_t start,
                                                         uint32_t length, bool exact) {
    auto* self = static_cast<Impl*>(context);
    self->watch_faults.fetch_add(1, std::memory_order_relaxed);
    if (start >= kSharedMemorySize || !length) return {start, length};
    const uint32_t end = std::min(kSharedMemorySize, start + length);
    const uint32_t first = start >> kPageShift, last = (end - 1) >> kPageShift;
    const uint32_t frame = self->watch_frame.load(std::memory_order_relaxed);
    for (uint32_t p = first; p <= last; ++p) {
      const uint64_t bit = 1ull << (p & 63);
      self->gpu_written[p >> 6].fetch_and(~bit, std::memory_order_relaxed);
      std::atomic<uint64_t>& valid_word = self->valid[p >> 6];
      const bool was_valid = valid_word.fetch_and(~bit, std::memory_order_relaxed) & bit;
      if (self->trace.file)
        self->trace.Add(was_valid ? WatchTrace::kFaultValid : WatchTrace::kFaultOther, p, 1, 0);
      if (!was_valid) continue;
      std::atomic<uint8_t>& quick = self->quick_rewrites[p];
      uint8_t n = quick.load(std::memory_order_relaxed);
      n = frame - self->armed_frame[p].load(std::memory_order_relaxed) > kHotRewriteFrames
              ? 0
              : std::min<uint8_t>(n + 1, 2);
      quick.store(n, std::memory_order_relaxed);
      if (n == 2) self->hot[p >> 6].fetch_or(bit, std::memory_order_relaxed);
      // The page after one written since the previous frame: a buffer being filled in order.
      // Its valid pages ahead, to the end of the kPluginUnwatchBlock (the valid word), are
      // invalidated with it, so the fill faults about once per block instead of once per page. In
      // the race this cut the faults on valid pages 4x, and under 1 % of the pages invalidated
      // ahead went unwritten.
      const uint32_t previous = p ? self->write_frame[p - 1].load(std::memory_order_relaxed) : 0;
      self->write_frame[p].store(frame + 1, std::memory_order_relaxed);
      const uint32_t shift = (p & 63) + 1;
      if (!previous || frame + 1 - previous > 1 || shift == 64) continue;
      const uint32_t ahead =
          uint32_t(std::countr_one(valid_word.load(std::memory_order_relaxed) >> shift));
      if (!ahead) continue;
      valid_word.fetch_and(~(((1ull << ahead) - 1) << shift), std::memory_order_relaxed);
      // Counted as written, so a fault on the next block's first page continues the sequence.
      for (uint32_t q = p + 1; q <= p + ahead; ++q)
        self->write_frame[q].store(frame + 1, std::memory_order_relaxed);
      if (self->trace.file) self->trace.Add(WatchTrace::kAhead, p + 1, ahead, 0);
    }
    return exact ? std::pair{start, length} : self->InvalidRunAround(first, last);
  }
  // Pages [first, last] widened to the nearest valid page on each side within the
  // kUnwatchWindow block, as a byte range. Pages without a valid copy lose nothing by being
  // unwatched (the next request copies and re-arms them). The memory unwatches only the
  // intersection of every callback's range, so with exact ranges a texture or buffer being
  // filled faulted once per 4 KB page although no consumer still watched its other pages (the
  // race's write faults came in runs of about 10 adjacent pages). A page made valid meanwhile is
  // re-armed after the unwatch: both hold the global lock.
  std::pair<uint32_t, uint32_t> InvalidRunAround(uint32_t first, uint32_t last) const {
    constexpr uint32_t kWindowPages = kUnwatchWindow >> kPageShift;
    const uint32_t window_first = first & ~(kWindowPages - 1);
    const uint32_t window_last = last | (kWindowPages - 1);
    uint32_t w = first >> 6;
    uint64_t bits = valid[w].load(std::memory_order_relaxed) & ((1ull << (first & 63)) - 1);
    while (!bits && w > window_first >> 6) bits = valid[--w].load(std::memory_order_relaxed);
    const uint32_t lo = bits ? (w << 6) + 64 - uint32_t(std::countl_zero(bits)) : window_first;
    w = last >> 6;
    bits = valid[w].load(std::memory_order_relaxed) & ~((2ull << (last & 63)) - 1);
    while (!bits && w < window_last >> 6) bits = valid[++w].load(std::memory_order_relaxed);
    const uint32_t end = bits ? (w << 6) + uint32_t(std::countr_zero(bits)) : window_last + 1;
    return {lo << kPageShift, (end - lo) << kPageShift};
  }
  // Dynamic vertex data. A valid page written again within kHotRewriteFrames of being armed,
  // twice in a row (once is more often a buffer being reused), becomes hot: data the game
  // rewrites every few frames, where each write fault and re-arm (a protection change, and a
  // TLB shootdown across the process's threads: tens of µs each under Wine) costs far more than
  // hashing the page. Hot pages are not watched: each request hashes them (about 0.1 µs) and
  // copies those whose content changed since the last copy. A hot page hashed kHotMaxHashes
  // times without a change (a large buffer that many draws read whole) is watched again, which
  // then costs less. Frames are counted by watch_frame on the thread that calls RequestRange.
  static constexpr uint32_t kHotRewriteFrames = 16;
  static constexpr uint16_t kHotMaxHashes = 64;
  std::unique_ptr<std::atomic<uint64_t>[]> hot;            // one bit per page
  std::unique_ptr<std::atomic<uint32_t>[]> armed_frame;    // watch_frame of the last arm
  std::unique_ptr<std::atomic<uint8_t>[]> quick_rewrites;  // quick rewrites in a row (to 2)
  // PageHash of the page taken just before its last whole-page copy, 0: none or not copied.
  std::unique_ptr<std::atomic<uint64_t>[]> copy_hash;
  std::unique_ptr<uint16_t[]> hot_hashes;  // hashes since the content last changed
  uint64_t PageHash(uint32_t page) const {
    return XXH3_64bits(membase + (size_t(page) << kPageShift), 1u << kPageShift) | 1;
  }
  // watch_frame + 1 of the last write, 0: none.
  std::unique_ptr<std::atomic<uint32_t>[]> write_frame;
  std::atomic<uint32_t> watch_frame{0};

  // Watches are armed on a thread of their own (WatchThread): a protection change takes about
  // 20 µs under Wine (mprotect and its TLB shootdown), and geometry streamed in arms hundreds in
  // a frame (td-175: 100-420 in about 25 frames of the race, 1.6-6.5 ms of the game thread).
  // A run RequestRange copies is hashed just before the copy and stays pending until then,
  // hashed by every request like a hot page. The watch thread marks it valid, arms it, and keeps
  // each page valid that still hashes as copied: a write before the arm shows in the hash, and
  // one after it faults and clears the valid bit, which the watch thread does not set again.
  // Runs queued back to back are armed with one protection change.
  std::unique_ptr<std::atomic<uint64_t>[]> pending;  // one bit per page
  struct ArmRun {
    uint32_t first, end;  // pages
    uint32_t request;     // WatchTrace's request number
  };
  std::mutex arm_mutex;
  std::condition_variable arm_cv;
  std::vector<ArmRun> arm_queue;
  bool arm_idle = false, arm_stopping = false;
  std::thread arm_thread;
  void QueueArm(uint32_t first, uint32_t end, uint32_t request);
  void WatchThread();

  // Pages hashed (hot, pending, before a copy) and copied as they changed since EndFrame.
  std::atomic<uint64_t> hash_pages{0}, hash_copies{0};
  // Write-watch faults (InvalidationThunk calls) since the last EndFrame; any guest thread.
  std::atomic<uint64_t> watch_faults{0};
  // The watch thread's protection changes, their pages, the pages found written since their
  // copy, and its time, since EndFrame.
  std::atomic<uint64_t> watch_arms{0}, watch_arm_pages{0}, watch_arm_changed{0}, watch_arm_ns{0};

  // --rexnative_watch_trace. Record: type (2 bits) << 62 | frame (22) << 40 | page (17) << 23
  // | pages (9, saturated) << 14 | request (14): arms of one RequestRange call share the request
  // number. Faults come from any guest thread, hence the mutex.
  struct WatchTrace {
    enum Type : uint64_t { kArm, kFaultValid, kFaultOther, kAhead };
    std::mutex mutex;
    std::vector<uint64_t> records;
    std::FILE* file = nullptr;
    uint32_t frame = 0;
    std::atomic<uint32_t> request{0};
    void Add(Type type, uint32_t page, uint32_t pages, uint32_t req) {
      std::lock_guard<std::mutex> lock(mutex);
      records.push_back(uint64_t(type) << 62 | uint64_t(frame & 0x3FFFFF) << 40 |
                        uint64_t(page & 0x1FFFF) << 23 | uint64_t(std::min(pages, 511u)) << 14 |
                        (req & 0x3FFF));
    }
    void Flush() {
      std::lock_guard<std::mutex> lock(mutex);
      if (file && !records.empty()) std::fwrite(records.data(), 8, records.size(), file);
      records.clear();
    }
  } trace;

  // --rexnative_coherency_check; RequestRange's thread only.
  struct Coherency {
    // What shared memory holds once the copies recorded so far are done, in Prepare order.
    std::unique_ptr<uint8_t[]> shadow =
        std::make_unique_for_overwrite<uint8_t[]>(kSharedMemorySize);
    // watch_frame + 1 when a page last matched guest memory, per request and at the Swap.
    std::unique_ptr<uint32_t[]> checked = std::make_unique<uint32_t[]>(kPageCount);
    std::unique_ptr<uint32_t[]> swap_checked = std::make_unique<uint32_t[]>(kPageCount);
    struct Range {
      uint32_t start, length;
      uint8_t slot;
    };
    std::vector<Range> ranges;  // watched ranges read since the last Swap
    // Every byte range the current copy segment's draws read (SegmentReads is conservative).
    std::vector<std::pair<uint32_t, uint32_t>> segment_reads;
    uint8_t slot = 0xFF;           // vertex fetch constant being requested, 0xFF: indices
    uint64_t stale = 0, late = 0;  // pages, since the last Swap
    std::vector<std::pair<uint32_t, uint32_t>> frame_copies;  // (start, size) since the Swap
  };
  std::unique_ptr<Coherency> coherency;
  void CheckRequest(uint32_t start, uint32_t length);
  void CheckSegmentCopy(uint32_t from, uint32_t size);
  void CheckLateWrites();
  std::shared_ptr<CoherencyJob> MakeCoherencyJob();
  static constexpr uint32_t kRegisterBlocks[6] = {0,      0x4000, 0x4400,
                                                  0x4800, 0x4900, kGuestRegisterCount};
  static void HashRegisterBlocks(const uint32_t* regs, uint64_t out[5]) {
    for (uint32_t i = 0; i < 5; ++i)
      out[i] = XXH3_64bits(regs + kRegisterBlocks[i],
                           (kRegisterBlocks[i + 1] - kRegisterBlocks[i]) * 4) |
               1;
  }
  // The GPU half (render thread): jobs whose read back is recorded, waiting for their fence.
  static constexpr uint32_t kCoherencyReadback = 8u << 20;
  std::shared_ptr<CoherencyJob> coherency_next;
  std::deque<std::shared_ptr<CoherencyJob>> coherency_inflight;
  std::vector<ComPtr<ID3D12Resource>> coherency_readbacks;  // free, kCoherencyReadback each
  void CheckCoherencyJobs(uint64_t completed_fence);

  // --rexnative_mark_audit. Guest thread: the frames still to audit, the ranges taken this
  // frame (once each: key AuditKey), and the frame's counts.
  static constexpr uint32_t kAuditReadback = 64u << 20;  // bytes read back per audited frame
  uint32_t audit_left = 0;
  std::unordered_set<uint64_t> audit_seen;
  uint64_t audit_draws = 0, audit_ranges = 0, audit_bytes = 0, audit_over = 0, audit_shaders = 0;
  static uint64_t AuditKey(const AuditRange& a) { return XXH3_64bits(&a, sizeof(a)); }
  void AuditShader(const ShaderRef& ref, const DxbcShader* shader, const char* type);
  // Render thread: the frame's read back, recorded after each audited draw's copies, and the
  // frames waiting for their fence.
  struct AuditJob {
    struct Entry {
      AuditRange range;
      uint32_t offset;  // in the read back
      uint32_t draw;    // frame_draws when it was recorded (the draw log's index of the draw)
    };
    uint64_t frame = 0, fence = 0;
    ComPtr<ID3D12Resource> readback;
    std::vector<Entry> entries;
    uint32_t used = 0, over = 0;
  };
  std::unique_ptr<AuditJob> audit_job;
  std::deque<std::unique_ptr<AuditJob>> audit_inflight;
  std::vector<ComPtr<ID3D12Resource>> audit_readbacks;  // free, kAuditReadback each
  void AuditDraw(CommandStream* list, const DrawPrep& prep);
  void CheckAuditJobs(uint64_t completed_fence);
};

// --rexnative_coherency_check: one frame's copied shared memory ranges, the bytes they should
// hold once the frame's copies are done (the shadow's at the frame's Swap), and their read back.
struct CoherencyJob {
  uint32_t frame = 0;
  std::vector<std::pair<uint32_t, uint32_t>> runs;  // (start, size), sorted and disjoint
  std::vector<uint8_t> expected;                    // the runs' bytes back to back
  uint64_t fence = 0;
  ComPtr<ID3D12Resource> readback;
};

bool DrawRenderer::Impl::Initialize() {
  device = r.d3d12();
  memory = rexnative::host::Memory();
  if (!memory) {
    REXLOG_ERROR("ReXNative draw: no guest memory");
    return false;
  }
  membase = memory->GetPhysicalMembase();
  guest_physical = memory->GetPhysicalMembase();
  vertex_upload.SetDevice(device);
  threaded = REXCVAR_GET(rexnative_render_thread);
  // kMax_N_1 is log2(N) + 1.
  aniso_samples = std::clamp(REXCVAR_GET(rexnative_anisotropy), 1, 16);
  if (aniso_samples > 1) min_aniso = xenos::AnisoFilter(std::bit_width(uint32_t(aniso_samples)));
  if (const std::string dir = REXCVAR_GET(rexnative_capture_dir); !dir.empty())
    debug_path = (std::filesystem::path(dir) / "draw-debug.txt").string();
  constant_upload.SetDevice(device);
  // Race start keeps 3 vertex and 10 constant blocks in flight; creating one there takes up to
  // 16 ms.
  vertex_upload.Reserve(4, "vertices");
  constant_upload.Reserve(12, "constants");
  root_signature = CreateBindlessRootSignature(device, &root_signature_hash);
  if (!root_signature) return false;
  root_signature_ds = CreateBindlessRootSignature(device, nullptr, true);
  if (!root_signature_ds) return false;

  const D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC rd =
      BufferDesc(kSharedMemorySize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  // Tier 2: reads of chunks without memory return zero, as in a committed buffer never written.
  D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
  shared_tiled = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options,
                                                       sizeof(options))) &&
                 options.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2 &&
                 SUCCEEDED(device->CreateReservedResource(&rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                          IID_PPV_ARGS(&shared)));
  if (!shared_tiled) {
    if (Failed(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&shared)),
               "shared memory buffer (512 MB)"))
      return false;
    dbg::Name(shared.Get(), "guest physical memory (shared memory)");
  }
  shared_gpu = shared->GetGPUVirtualAddress();
  // Zeroed: make_unique value-initializes, and std::atomic's default constructor value-initializes
  // its value (C++20).
  valid = std::make_unique<std::atomic<uint64_t>[]>(kPageCount / 64);
  gpu_written = std::make_unique<std::atomic<uint64_t>[]>(kPageCount / 64);
  hot = std::make_unique<std::atomic<uint64_t>[]>(kPageCount / 64);
  armed_frame = std::make_unique<std::atomic<uint32_t>[]>(kPageCount);
  write_frame = std::make_unique<std::atomic<uint32_t>[]>(kPageCount);
  quick_rewrites = std::make_unique<std::atomic<uint8_t>[]>(kPageCount);
  copy_hash = std::make_unique<std::atomic<uint64_t>[]>(kPageCount);
  hot_hashes = std::make_unique<uint16_t[]>(kPageCount);
  pending = std::make_unique<std::atomic<uint64_t>[]>(kPageCount / 64);
  segment_word_epoch = std::make_unique<uint32_t[]>(kPageCount / 64);
  segment_pages = std::make_unique<uint64_t[]>(kPageCount / 64);
  if (const std::string& path = REXCVAR_GET(rexnative_watch_trace); !path.empty())
    trace.file = std::fopen(path.c_str(), "wb");
  if (REXCVAR_GET(rexnative_coherency_check)) {
    coherency = std::make_unique<Coherency>();
    REXLOG_INFO("ReXNative draw: coherency check on");
  }
  invalidation_handle = memory->RegisterPhysicalMemoryInvalidationCallback(InvalidationThunk, this);
  arm_thread = std::thread([this] { WatchThread(); });

  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewHeapSize,
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (Failed(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&view_heap)), "draw view heap"))
    return false;
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeapSize,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (Failed(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&sampler_heap)), "draw sampler heap"))
    return false;
  view_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  sampler_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  view_cpu = view_heap->GetCPUDescriptorHandleForHeapStart();
  view_gpu = view_heap->GetGPUDescriptorHandleForHeapStart();
  sampler_cpu = sampler_heap->GetCPUDescriptorHandleForHeapStart();
  sampler_gpu = sampler_heap->GetGPUDescriptorHandleForHeapStart();

  auto view_at = [&](uint32_t i) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = view_cpu;
    h.ptr += size_t(i) * view_stride;
    return h;
  };
  D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.Format = DXGI_FORMAT_R32_TYPELESS;
  sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  sd.Buffer.NumElements = kSharedMemorySize / 4;
  sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
  device->CreateShaderResourceView(shared.Get(), &sd, view_at(0));
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_R32_TYPELESS;
  ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = kSharedMemorySize / 4;
  ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
  device->CreateUnorderedAccessView(shared.Get(), nullptr, &ud, view_at(1));
  // Null textures for unbound or mismatching bindings.
  D3D12_SHADER_RESOURCE_VIEW_DESC nd = {};
  nd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  nd.Texture2DArray.MipLevels = 1;
  nd.Texture2DArray.ArraySize = 1;
  device->CreateShaderResourceView(nullptr, &nd, view_at(kViewTableStart + kNull2DArray));
  nd = {};
  nd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
  nd.Texture3D.MipLevels = 1;
  device->CreateShaderResourceView(nullptr, &nd, view_at(kViewTableStart + kNull3D));
  nd = {};
  nd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
  nd.TextureCube.MipLevels = 1;
  device->CreateShaderResourceView(nullptr, &nd, view_at(kViewTableStart + kNullCube));
  r.textures().SetEvictCallback(
      [this](const std::vector<ID3D12Resource*>& resources) { ReleaseViews(resources); });
  REXLOG_INFO(
      "ReXNative draw: up (shared memory 512 MB {}, bindless heaps {} views / {} samplers)",
      shared_tiled ? "reserved" : "committed", kViewHeapSize, kSamplerHeapSize);
  D3D12_FEATURE_DATA_D3D12_OPTIONS16 options16 = {};
  dynamic_depth_bias = REXCVAR_GET(rexnative_dynamic_depth_bias) &&
                       SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16,
                                                             &options16, sizeof(options16))) &&
                       options16.DynamicDepthBiasSupported;
  REXLOG_INFO("ReXNative draw: dynamic depth bias {}", dynamic_depth_bias ? "on" : "off");
  D3D12_FEATURE_DATA_D3D12_OPTIONS14 options14 = {};
  independent_stencil_ref = REXCVAR_GET(rexnative_independent_stencil_ref) &&
                            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14,
                                                                  &options14, sizeof(options14))) &&
                            options14.IndependentFrontAndBackStencilRefMaskSupported;
  REXLOG_INFO("ReXNative draw: a stencil reference for each face {}",
              independent_stencil_ref ? "on" : "off");
  const std::string overrides = REXCVAR_GET(rexnative_pixel_constant_override);
  for (size_t at = 0; at < overrides.size();) {
    size_t end = overrides.find(';', at);
    if (end == std::string::npos) end = overrides.size();
    const std::string item = overrides.substr(at, end - at);
    at = end + 1;
    if (item.find_first_not_of(" 	") == std::string::npos) continue;
    unsigned long long hash = 0;
    unsigned reg = 0;
    char comp = 0;
    float value = 0;
    if (std::sscanf(item.c_str(), " %llx:c%u.%c=%f", &hash, &reg, &comp, &value) != 4 ||
        reg > 255 || !std::strchr("xyzw", comp) || !comp) {
      REXLOG_WARN("ReXNative draw: pixel constant override '{}' not understood", item);
      continue;
    }
    pixel_overrides.push_back(
        {uint64_t(hash), reg * 4 + uint32_t(std::strchr("xyzw", comp) - "xyzw"),
         std::bit_cast<uint32_t>(value)});
    REXLOG_INFO("ReXNative draw: pixel shader {:016X} c{}.{} = {}", hash, reg, comp, value);
  }
  if (REXCVAR_GET(rexnative_pipeline_cache)) {
    // The app's cache root (app.cache_root): co_run keeps it.
    std::filesystem::path dir = rexnative::settings::Path("app.cache_root");
    // ReXGlue v0.11 has no cache root unless one is set: the player's data folder then.
    if (dir.empty()) {
      const std::filesystem::path user = rexnative::settings::Path("app.user_root");
      if (!user.empty()) dir = user / "cache";
    }
    if (dir.empty()) {
      REXLOG_WARN("ReXNative pipelines: no cache root, no pipeline cache");
    } else {
      dir /= "rexnative";
      store.Open(dir, sizeof(PipelineKey), kPipelineKeyVersion,
                 uint32_t(std::max(0, REXCVAR_GET(rexnative_pipeline_keep_sessions))),
                 uint32_t(std::max(0, REXCVAR_GET(rexnative_pipeline_prewarm_sessions))));
      library_path = dir / "pipelines.d3d12lib";
    }
  }
  if (REXCVAR_GET(rexnative_async_pipelines)) {
    pipeline_wait = REXCVAR_GET(rexnative_pipeline_wait);
    hold_min = uint32_t(std::max(1, REXCVAR_GET(rexnative_pipeline_hold_min)));
    generic_pipelines = REXCVAR_GET(rexnative_generic_pipelines);
    int threads = REXCVAR_GET(rexnative_pipeline_threads);
    if (threads <= 0) threads = int(std::thread::hardware_concurrency() / 4);
    threads = std::clamp(threads, 1, 4);
    // While a frame waits for its pipelines, the game threads wait as well.
    const int total = std::max(threads, std::min(int(std::thread::hardware_concurrency()) - 2, 8));
    for (int i = 0; i < total; ++i) {
      pso_threads.emplace_back([this, i, threads] {
        // Each thread names itself: Wine gives the Linux thread a name only once that thread has
        // started (set_native_thread_name), so a name its creator sets at once can be lost.
        wchar_t name[32];
        std::swprintf(name, 32, L"ReXNative pipelines %d", i);
        SetThreadDescription(GetCurrentThread(), name);
        PipelineWorker(i == 0, i >= threads);
      });
    }
  }
  Prewarm();  // the first slice before the first frame, which needs some of them
  return true;
}

void DrawRenderer::Impl::PipelineWorker(bool saves, bool on_wait) {
  std::call_once(library_open, [this] { library.Open(device, library_path, root_signature_hash); });
  std::unique_lock<std::mutex> lock(pso_mutex);
  auto has_work = [this] { return pso_stopping || !pso_jobs.empty() || !prewarm_jobs.empty(); };
  // A prewarm job (a pipeline of earlier runs, compiled ahead) runs below normal priority, so the
  // game's threads keep the CPU while it plays (4 cores on the Steam Deck); a job a draw is
  // waiting for runs at normal priority.
  int priority = THREAD_PRIORITY_NORMAL;
  for (;;) {
    if (on_wait) {
      pso_wait_cv.wait(lock, [this] { return pso_stopping || (pso_waiting && !pso_jobs.empty()); });
    } else if (saves && library.dirty()) {
      // Save once no new pipeline came for 3 s (the burst is over).
      if (!pso_cv.wait_for(lock, std::chrono::seconds(3), has_work)) {
        lock.unlock();
        library.Save();
        lock.lock();
        continue;
      }
    } else {
      pso_cv.wait(lock, has_work);
    }
    if (pso_stopping) return;  // pending pipelines never get used
    const bool ahead = pso_jobs.empty();
    std::deque<PipelineJob>& queue = ahead ? prewarm_jobs : pso_jobs;
    const PipelineJob job = queue.front();
    queue.pop_front();
    lock.unlock();
    const int want = ahead ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL;
    if (want != priority && SetThreadPriority(GetCurrentThread(), want)) priority = want;
    ComPtr<ID3D12PipelineState> pso;
    bool loaded;
    const auto t0 = std::chrono::steady_clock::now();
    const HRESULT hr = library.Create(job.desc, &pso, &loaded);
    if (job.logged)
      REXNATIVE_LOG_FIRST(
          kNewPipelineLog, INFO, "ReXNative pipelines: compiled in {:.1f} ms{}",
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
          loaded ? " (from the library)" : "");
    if (SUCCEEDED(hr)) {
      job.target->pso = std::move(pso);
      job.target->state.store(kReady, std::memory_order_release);
    } else {
      LogRefusedPipeline(job.desc, hr);
      job.target->state.store(kFailed, std::memory_order_release);
    }
    lock.lock();
    pso_ready_cv.notify_all();
  }
}

void DrawRenderer::Impl::ResetListState() {
  list_dirty = true;
  bound_root_signature = nullptr;
  bound_pso = nullptr;
  bound_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
  bound_viewport = {};
  bound_scissor = {};
  std::memset(bound_blend, 0xFF, sizeof(bound_blend));  // NaN: never equal
  bound_stencil_ref = bound_stencil_ref_back = UINT32_MAX;
  bound_depth_bias = bound_slope_bias = NAN;
  for (auto& h : bound_rtv) h.ptr = 0;
  bound_dsv.ptr = 0;
  bound_rt_count = UINT32_MAX;
  bound_ibv = {};
  for (CachedCbv* cb : Cbvs()) cb->bound = 0;
  bound_previous_float = bound_previous_fetch = 0;
}

void DrawRenderer::Impl::TransitionShared(CommandStream* list, D3D12_RESOURCE_STATES to) {
  if (shared_state == to) return;
  const D3D12_RESOURCE_BARRIER b = TransitionBarrier(shared.Get(), shared_state, to);
  list->ResourceBarrier(1, &b);
  shared_state = to;
}

bool DrawRenderer::Impl::InSharedMemory(uint32_t start, uint32_t length) {
  if (start < kSharedMemorySize && kSharedMemorySize - start >= length) return true;
  REXNATIVE_WARN_ONCE("ReXNative draw: range {:08X}+{:X} outside physical memory", start, length);
  return false;
}

bool DrawRenderer::Impl::RequestRange(uint32_t start, uint32_t length, bool watch,
                                      std::vector<VertexCopy>& out) {
  if (!length) return true;
  if (!InSharedMemory(start, length)) return false;
  const bool exact = !watch || upload_every_draw.load(std::memory_order_relaxed);
  if (preparing) draw_reads.emplace_back(start, start + length, exact);
  if (preparing && trace::Recording()) [[unlikely]]
    trace::Mem(start, length);
  const uint64_t fence = upload_fence;
  PrepareDiag& pd = PrepDiag();
  auto copy = [&](uint32_t from, uint32_t size) {
    if (preparing && !segment_conflict) segment_conflict = SegmentReads(from, from + size);
    if (coherency && preparing) CheckSegmentCopy(from, size);
    if (!MapShared(from, size)) return false;
    UploadPool::Alloc a;
    if (!vertex_upload.Allocate(size, 16, fence, &a)) return false;
    if (coherency) {
      // The upload is made from the shadow, so the two hold the same bytes.
      std::memcpy(coherency->shadow.get() + from, membase + from, size);
      std::memcpy(a.cpu, coherency->shadow.get() + from, size);
      coherency->frame_copies.emplace_back(from, size);
    } else {
      std::memcpy(a.cpu, membase + from, size);
    }
    out.emplace_back(a.resource, a.offset, from, size);
    if (threaded) {
      prep_upload_bytes += size;
      ++prep_uploads;
    } else {
      stats.upload_bytes += size;
      ++stats.uploads;
    }
    return true;
  };
  if (exact) {
    ++pd.unwatched;
    if (!gpu_written_any.load(std::memory_order_relaxed)) return copy(start, length);
    // Around the pages a memexport draw wrote.
    const uint32_t end = start + length;
    uint32_t from = start;
    for (uint32_t p = start >> kPageShift; p <= (end - 1) >> kPageShift; ++p) {
      if (!(gpu_written[p >> 6].load(std::memory_order_relaxed) & (1ull << (p & 63)))) continue;
      const uint32_t lo = std::max(start, p << kPageShift);
      if (lo > from && !copy(from, lo - from)) return false;
      from = std::min(end, (p + 1) << kPageShift);
    }
    return from >= end || copy(from, end - from);
  }
  ++pd.ranges;
  const uint32_t first = start >> kPageShift, last = (start + length - 1) >> kPageShift;
  pd.range_pages += last - first + 1;
  const uint32_t trace_request =
      trace.file ? trace.request.fetch_add(1, std::memory_order_relaxed) : 0;
  const uint32_t frame = watch_frame.load(std::memory_order_relaxed);
  // Hashed pages whose content changed, copied in runs of adjacent pages.
  uint32_t changed_first = 0, changed_end = 0;
  auto copy_changed = [&] {
    if (changed_first == changed_end ||
        copy(changed_first << kPageShift, (changed_end - changed_first) << kPageShift))
      return true;
    // Hashed as changed but not copied: the next request copies them. The watch thread may
    // have found a pending one unchanged meanwhile, hence the valid bits.
    for (uint32_t q = changed_first; q < changed_end; ++q)
      copy_hash[q].store(0, std::memory_order_relaxed);
    SetPageBits(valid.get(), changed_first, changed_end, false);
    return false;
  };
  uint64_t hashed = 0, changed = 0;
  uint32_t p = first;
  while (p <= last) {
    // Skip valid pages that are neither hot nor pending a 64-page word at a time (whole vertex
    // buffers are requested per draw).
    const uint32_t w = p >> 6;
    // Pending before valid: a pending bit seen clear makes the valid bit the watch thread left
    // visible.
    const uint64_t pending_bits = pending[w].load(std::memory_order_acquire);
    const uint64_t hot_bits = hot[w].load(std::memory_order_relaxed);
    // Pages a memexport draw wrote are never copied (gpu_written).
    uint64_t work = (~valid[w].load(std::memory_order_relaxed) | hot_bits | pending_bits) &
                    ~gpu_written[w].load(std::memory_order_relaxed) & (~0ull << (p & 63));
    if (w == last >> 6) work &= ~0ull >> (63 - (last & 63));
    if (!work) {
      p = (w + 1) << 6;
      continue;
    }
    p = (w << 6) + uint32_t(std::countr_zero(work));
    const uint64_t bit = 1ull << (p & 63);
    if ((hot_bits | pending_bits) & bit) {
      ++hashed;
      const uint64_t hash = PageHash(p);
      if (hash != copy_hash[p].load(std::memory_order_relaxed)) {
        copy_hash[p].store(hash, std::memory_order_relaxed);
        hot_hashes[p] = 0;
        ++changed;
        if (changed_end != p) {
          if (!copy_changed()) return false;
          changed_first = p;
        }
        changed_end = p + 1;
        ++p;
        continue;
      }
      if ((pending_bits & bit) || ++hot_hashes[p] < kHotMaxHashes) {
        ++p;
        continue;
      }
      // Hot, but read far more often than written: watched again. Its copy is current.
      hot[w].fetch_and(~bit, std::memory_order_relaxed);
      quick_rewrites[p].store(0, std::memory_order_relaxed);
      armed_frame[p].store(frame, std::memory_order_relaxed);
      pending[w].fetch_or(bit, std::memory_order_relaxed);
      QueueArm(p, p + 1, trace_request);
      ++p;
      continue;
    }
    uint32_t run_end = p + 1;
    while (run_end <= last) {
      const uint32_t rw = run_end >> 6;
      if ((valid[rw].load(std::memory_order_relaxed) | hot[rw].load(std::memory_order_relaxed) |
           pending[rw].load(std::memory_order_relaxed) |
           gpu_written[rw].load(std::memory_order_relaxed)) &
          (1ull << (run_end & 63)))
        break;
      ++run_end;
    }
    // Hashed before the copy, so a write between the two shows as a change.
    for (uint32_t q = p; q < run_end; ++q)
      copy_hash[q].store(PageHash(q), std::memory_order_relaxed);
    hashed += run_end - p;
    ++pd.range_runs;
    // Not copied: neither valid nor pending, so the next request copies them.
    if (!copy(p << kPageShift, (run_end - p) << kPageShift)) return false;
    for (uint32_t q = p; q < run_end; ++q) armed_frame[q].store(frame, std::memory_order_relaxed);
    SetPageBits(pending.get(), p, run_end, true);
    QueueArm(p, run_end, trace_request);
    p = run_end;
  }
  if (hashed) {
    hash_pages.fetch_add(hashed, std::memory_order_relaxed);
    hash_copies.fetch_add(changed, std::memory_order_relaxed);
  }
  if (!copy_changed()) return false;
  if (coherency) CheckRequest(start, length);
  return true;
}

void DrawRenderer::Impl::QueueArm(uint32_t first, uint32_t end, uint32_t request) {
  bool wake;
  {
    std::lock_guard<std::mutex> lock(arm_mutex);
    arm_queue.push_back({first, end, request});
    wake = std::exchange(arm_idle, false);
  }
  if (wake) arm_cv.notify_one();
}

void DrawRenderer::Impl::WatchThread() {
  SetThreadDescription(GetCurrentThread(), L"ReXNative watches");
  std::vector<ArmRun> runs;
  for (;;) {
    {
      std::unique_lock<std::mutex> lock(arm_mutex);
      while (arm_queue.empty() && !arm_stopping) {
        arm_idle = true;
        arm_cv.wait(lock);
      }
      if (arm_queue.empty()) return;
      runs.swap(arm_queue);
    }
    const uint64_t t0 = NowNs();
    std::sort(runs.begin(), runs.end(),
              [](const ArmRun& a, const ArmRun& b) { return a.first < b.first; });
    uint64_t arms = 0, pages = 0, changed = 0;
    for (size_t i = 0; i < runs.size();) {
      const uint32_t first = runs[i].first;
      uint32_t end = runs[i].end;
      size_t j = i + 1;
      while (j < runs.size() && runs[j].first == end) end = runs[j++].end;
      // Valid before the arm: a write after it faults and clears the bit, which stays clear.
      SetPageBits(valid.get(), first, end, true);
      memory->EnablePhysicalMemoryAccessCallbacks(first << kPageShift, (end - first) << kPageShift,
                                                  true, false);
      for (uint32_t q = first; q < end; ++q) {
        if (PageHash(q) == copy_hash[q].load(std::memory_order_relaxed)) continue;
        // Written between its copy and the arm: the next request copies it again. A page a
        // memexport draw claimed (gpu_written) is the guest's again, as a fault would have made
        // it: that write never faults, and requests skip the GPU's pages, so the GPU would keep
        // the bytes from before it for good (Iron Brigade fills memory its level loading's
        // memexport draws wrote with vertex buffers; their meshes came out as huge triangles).
        SetPageBits(valid.get(), q, q + 1, false);
        const uint64_t bit = 1ull << (q & 63);
        if (gpu_written[q >> 6].fetch_and(~bit, std::memory_order_relaxed) & bit) {
          REXNATIVE_LOG_FIRST(8, INFO,
                              "ReXNative memexport: page {:05X} written by the guest before its "
                              "watch was armed: the guest's again",
                              q);
        }
        ++changed;
      }
      SetPageBits(pending.get(), first, end, false);
      if (trace.file) trace.Add(WatchTrace::kArm, first, end - first, runs[i].request);
      ++arms;
      pages += end - first;
      i = j;
    }
    runs.clear();
    watch_arms.fetch_add(arms, std::memory_order_relaxed);
    watch_arm_pages.fetch_add(pages, std::memory_order_relaxed);
    watch_arm_changed.fetch_add(changed, std::memory_order_relaxed);
    watch_arm_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
  }
}

void DrawRenderer::Impl::CheckRequest(uint32_t start, uint32_t length) {
  Coherency& c = *coherency;
  const uint32_t stamp = watch_frame.load(std::memory_order_relaxed) + 1;
  if (c.ranges.empty() || c.ranges.back().start != start || c.ranges.back().length != length)
    c.ranges.push_back({start, length, c.slot});
  const uint32_t end = start + length;
  for (uint32_t p = start >> kPageShift; p <= (end - 1) >> kPageShift; ++p) {
    if (c.checked[p] == stamp) continue;
    const uint32_t lo = std::max(start, p << kPageShift), hi = std::min(end, (p + 1) << kPageShift);
    if (!std::memcmp(membase + lo, c.shadow.get() + lo, hi - lo)) {
      if (hi - lo == 1u << kPageShift) c.checked[p] = stamp;
      continue;
    }
    const uint64_t bit = 1ull << (p & 63);
    const bool is_valid = valid[p >> 6].load(std::memory_order_relaxed) & bit;
    const bool hashed = (hot[p >> 6].load(std::memory_order_relaxed) |
                         pending[p >> 6].load(std::memory_order_relaxed)) &
                        bit;
    // A write after this request copied or trusted the page: it faulted (valid cleared) or, on a
    // hot or pending page, changed the hash since. Either way the next request copies it.
    const bool written_since =
        hashed ? PageHash(p) != copy_hash[p].load(std::memory_order_relaxed) : !is_valid;
    if (written_since) continue;
    ++c.stale;
    uint32_t differ = 0, first = UINT32_MAX;
    for (uint32_t i = lo; i < hi; ++i)
      if (membase[i] != c.shadow[i]) {
        ++differ;
        first = std::min(first, i);
      }
    REXNATIVE_LOG_FIRST(200, WARN,
                   "ReXNative coherency: frame {} stale page {:05X} (request {:08X}+{:X}, slot "
                   "{}): {} of {} bytes differ from {:08X}, {} armed at frame {}, last write fault "
                   "frame {}",
                   stamp - 1, p, start, length, c.slot, differ, hi - lo, first,
                   hashed ? "hashed" : "valid", armed_frame[p].load(std::memory_order_relaxed),
                   int64_t(write_frame[p].load(std::memory_order_relaxed)) - 1);
  }
}

void DrawRenderer::Impl::CheckSegmentCopy(uint32_t from, uint32_t size) {
  Coherency& c = *coherency;
  const uint32_t end = from + size;
  for (const auto& [b, e] : c.segment_reads) {
    if (!(b < end && from < e)) continue;
    if (segment_conflict) return;
    REXNATIVE_LOG_FIRST(
        200, WARN,
        "ReXNative coherency: frame {} copy {:08X}+{:X} overwrites {:08X}-{:08X}, read "
        "earlier in its copy segment, without a new segment",
        watch_frame.load(std::memory_order_relaxed), from, size, b, e);
    return;
  }
}

std::shared_ptr<CoherencyJob> DrawRenderer::Impl::MakeCoherencyJob() {
  Coherency& c = *coherency;
  if (c.frame_copies.empty()) return nullptr;
  auto job = std::make_shared<CoherencyJob>();
  job->frame = watch_frame.load(std::memory_order_relaxed);
  std::sort(c.frame_copies.begin(), c.frame_copies.end());
  uint32_t total = 0;
  for (const auto& [start, size] : c.frame_copies) {
    uint32_t end = start + size;
    if (!job->runs.empty()) {
      auto& last = job->runs.back();
      const uint32_t last_end = last.first + last.second;
      if (start <= last_end) {
        if (end > last_end) {
          const uint32_t grow = std::min(end - last_end, kCoherencyReadback - total);
          last.second += grow;
          total += grow;
        }
        continue;
      }
    }
    if (total >= kCoherencyReadback) break;
    const uint32_t take = std::min(size, kCoherencyReadback - total);
    job->runs.push_back({start, take});
    total += take;
  }
  c.frame_copies.clear();
  job->expected.resize(total);
  uint8_t* out = job->expected.data();
  for (const auto& [start, size] : job->runs) {
    std::memcpy(out, c.shadow.get() + start, size);
    out += size;
  }
  return job;
}

void DrawRenderer::Impl::CheckCoherencyJobs(uint64_t completed_fence) {
  while (!coherency_inflight.empty() && coherency_inflight.front()->fence <= completed_fence) {
    std::shared_ptr<CoherencyJob> job = std::move(coherency_inflight.front());
    coherency_inflight.pop_front();
    void* data = nullptr;
    const D3D12_RANGE range = {0, job->expected.size()};
    if (SUCCEEDED(job->readback->Map(0, &range, &data))) {
      const uint8_t* got = static_cast<const uint8_t*>(data);
      const uint8_t* want = job->expected.data();
      for (const auto& [start, size] : job->runs) {
        for (uint32_t off = 0; off < size;) {
          const uint32_t addr = start + off;
          const uint32_t n =
              std::min(size - off, ((addr >> kPageShift) + 1) * (1u << kPageShift) - addr);
          if (std::memcmp(got + off, want + off, n)) {
            ++stats.gpu_mismatch_pages;
            uint32_t differ = 0, first = UINT32_MAX;
            for (uint32_t i = 0; i < n; ++i)
              if (got[off + i] != want[off + i]) {
                ++differ;
                first = std::min(first, addr + i);
              }
            REXNATIVE_LOG_FIRST(200, WARN,
                           "ReXNative coherency: frame {} shared memory page {:05X} (copied run "
                           "{:08X}+{:X}) differs from its copies after the frame: {} of {} bytes "
                           "from {:08X}",
                           job->frame, addr >> kPageShift, start, size, differ, n, first);
          }
          off += n;
        }
        got += size;
        want += size;
      }
      const D3D12_RANGE none = {0, 0};
      job->readback->Unmap(0, &none);
    }
    coherency_readbacks.push_back(std::move(job->readback));
  }
}

void DrawRenderer::Impl::AuditShader(const ShaderRef& ref, const DxbcShader* shader,
                                     const char* type) {
  if (!shader) return;
  const uint32_t* ucode =
      ref.immediate ? ref.immediate : reinterpret_cast<const uint32_t*>(membase + ref.ucode);
  const uint64_t hash = XXH3_64bits(ucode, size_t(ref.dwords) * sizeof(uint32_t));
  if (hash == shader->GetUcodeDataHash()) return;
  ++audit_shaders;
  REXNATIVE_LOG_FIRST(100, WARN,
                 "ReXNative audit: frame {} {} shader {:08X} ({} dwords{}) hashes {:016X} in "
                 "guest memory, the shader memo gave {:016X}",
                 watch_frame.load(std::memory_order_relaxed), type, ref.ucode, ref.dwords,
                 ref.immediate ? ", immediate" : "", hash, shader->GetUcodeDataHash());
}

void DrawRenderer::Impl::AuditDraw(CommandStream* list, const DrawPrep& prep) {
  if (!audit_job) {
    audit_job = std::make_unique<AuditJob>();
    audit_job->frame = r.frame_index();
    if (!audit_readbacks.empty()) {
      audit_job->readback = std::move(audit_readbacks.back());
      audit_readbacks.pop_back();
    } else {
      CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, kAuditReadback, D3D12_RESOURCE_STATE_COPY_DEST,
                   "audit readback", &audit_job->readback);
    }
  }
  AuditJob& job = *audit_job;
  if (!job.readback) return;
  TransitionShared(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (uint32_t i = 0; i < prep.audit_count; ++i) {
    const AuditRange& a = prep.audit[i];
    if (job.used + a.size > kAuditReadback) {
      ++job.over;
      continue;
    }
    list->CopyBufferRegion(job.readback.Get(), job.used, shared.Get(), a.start, a.size);
    job.entries.push_back({a, job.used, frame_draws});
    job.used += a.size;
  }
}

void DrawRenderer::Impl::CheckAuditJobs(uint64_t completed_fence) {
  while (!audit_inflight.empty() && audit_inflight.front()->fence <= completed_fence) {
    std::unique_ptr<AuditJob> job = std::move(audit_inflight.front());
    audit_inflight.pop_front();
    void* data = nullptr;
    const D3D12_RANGE range = {0, job->used};
    if (!job->readback || FAILED(job->readback->Map(0, &range, &data))) {
      REXLOG_WARN("ReXNative audit: frame {}: no read back", job->frame);
      continue;
    }
    const uint8_t* got = static_cast<const uint8_t*>(data);
    uint64_t differ = 0, newer = 0;
    for (const AuditJob::Entry& e : job->entries) {
      const uint8_t* bytes = got + e.offset;
      if (XXH3_64bits(bytes, e.range.size) == e.range.hash) continue;
      ++differ;
      // Shared memory may hold what the game wrote after the draw was queued (a copy recorded
      // too early) or something older (a write the page watch or the hashes missed).
      const bool now = !std::memcmp(bytes, membase + e.range.start, e.range.size);
      newer += now;
      uint32_t pages = 0, first = UINT32_MAX;
      for (uint32_t off = 0; off < e.range.size;) {
        const uint32_t addr = e.range.start + off;
        const uint32_t n =
            std::min(e.range.size - off, (((addr >> kPageShift) + 1) << kPageShift) - addr);
        if (std::memcmp(bytes + off, membase + addr, n)) {
          ++pages;
          first = std::min(first, addr >> kPageShift);
        }
        off += n;
      }
      const uint32_t p = first == UINT32_MAX ? e.range.start >> kPageShift : first;
      const uint64_t bit = 1ull << (p & 63);
      REXNATIVE_LOG_FIRST(
          200, WARN,
          "ReXNative audit: frame {} draw {}: shared memory {:08X}+{:X} differs from guest "
          "memory when the draw was queued; {}: {} pages differ from it, first {:05X} (valid {}, "
          "hot {}, pending {}, armed at frame {}, written at frame {})",
          job->frame, e.draw, e.range.start, e.range.size,
          now ? "it holds guest memory as it is now" : "and from guest memory now", pages, p,
          (valid[p >> 6].load(std::memory_order_relaxed) & bit) != 0,
          (hot[p >> 6].load(std::memory_order_relaxed) & bit) != 0,
          (pending[p >> 6].load(std::memory_order_relaxed) & bit) != 0,
          armed_frame[p].load(std::memory_order_relaxed),
          int64_t(write_frame[p].load(std::memory_order_relaxed)) - 1);
    }
    const D3D12_RANGE none = {0, 0};
    job->readback->Unmap(0, &none);
    REXLOG_INFO(
        "ReXNative audit: frame {}: {} ranges ({:.1f} MB) read back{}, {} differ from guest "
        "memory when their draw was queued ({} hold it as it is now)",
        job->frame, job->entries.size(), double(job->used) / (1 << 20),
        job->over ? std::format(", {} not (read back full)", job->over) : std::string(), differ,
        newer);
    audit_readbacks.push_back(std::move(job->readback));
  }
}

void DrawRenderer::Impl::CheckLateWrites() {
  Coherency& c = *coherency;
  const uint32_t stamp = watch_frame.load(std::memory_order_relaxed) + 1;
  uint64_t late = 0, stale = 0;
  uint32_t late_ranges = 0, slot_pages[256] = {};
  const Coherency::Range* first_late = nullptr;
  for (const Coherency::Range& r : c.ranges) {
    const uint32_t end = r.start + r.length;
    bool any = false;
    for (uint32_t p = r.start >> kPageShift; p <= (end - 1) >> kPageShift; ++p) {
      if (c.swap_checked[p] == stamp) continue;
      c.swap_checked[p] = stamp;
      const uint32_t lo = std::max(r.start, p << kPageShift);
      const uint32_t hi = std::min(end, (p + 1) << kPageShift);
      if (!std::memcmp(membase + lo, c.shadow.get() + lo, hi - lo)) continue;
      const uint64_t bit = 1ull << (p & 63);
      if ((valid[p >> 6].load(std::memory_order_relaxed) & bit) &&
          !((hot[p >> 6].load(std::memory_order_relaxed) |
             pending[p >> 6].load(std::memory_order_relaxed)) &
            bit)) {
        // Valid and watched, yet guest memory differs: a write the watch missed.
        ++stale;
        REXNATIVE_LOG_FIRST(200, WARN,
                       "ReXNative coherency: frame {} stale page {:05X} at the Swap (range "
                       "{:08X}+{:X}, slot {}), armed at frame {}",
                       stamp - 1, p, r.start, r.length, r.slot,
                       armed_frame[p].load(std::memory_order_relaxed));
        continue;
      }
      ++late;
      ++slot_pages[r.slot];
      any = true;
    }
    if (any) {
      ++late_ranges;
      if (!first_late) first_late = &r;
    }
  }
  c.late += late;
  c.stale += stale;
  if (late) {
    auto slots = [&] {
      std::string list;
      for (uint32_t s = 0; s < 256; ++s)
        if (slot_pages[s]) list += std::format(" {}:{}", s == 0xFF ? -1 : int(s), slot_pages[s]);
      return list;
    };
    REXNATIVE_LOG_FIRST(400, INFO,
                   "ReXNative coherency: frame {} {} pages of {} ranges rewritten after a draw "
                   "read them (first {:08X}+{:X}); pages per slot{}",
                   stamp - 1, late, late_ranges, first_late->start, first_late->length, slots());
  }
  c.ranges.clear();
}

bool DrawRenderer::Impl::MapShared(uint32_t start, uint32_t length) {
  if (!shared_tiled) return true;
  const uint32_t first = start >> kSharedChunkShift;
  const uint32_t last = (start + length - 1) >> kSharedChunkShift;
  auto mapped = [&](uint32_t c) {
    return (shared_mapped[c >> 6].load(std::memory_order_acquire) >> (c & 63)) & 1;
  };
  bool all = true;
  for (uint32_t c = first; c <= last && all; ++c) all = mapped(c);
  if (all) return true;

  std::lock_guard<std::mutex> lock(shared_map_mutex);
  for (uint32_t c = first; c <= last; ++c) {
    if (mapped(c)) continue;
    uint32_t end = c + 1;
    while (end <= last && !mapped(end)) ++end;
    const uint32_t chunks = end - c;
    D3D12_HEAP_DESC hd = {};
    hd.SizeInBytes = uint64_t(chunks) << kSharedChunkShift;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ComPtr<ID3D12Heap> heap;
    if (Failed(device->CreateHeap(&hd, IID_PPV_ARGS(&heap)), "shared memory tile heap"))
      return false;
    D3D12_TILED_RESOURCE_COORDINATE coord = {};
    coord.X = UINT(uint64_t(c) << kSharedChunkShift) / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    D3D12_TILE_REGION_SIZE size = {};
    size.NumTiles = UINT(hd.SizeInBytes / D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES);
    const D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
    const UINT heap_offset = 0;
    r.command_queue()->UpdateTileMappings(shared.Get(), 1, &coord, &size, heap.Get(), 1, &flags,
                                          &heap_offset, &size.NumTiles,
                                          D3D12_TILE_MAPPING_FLAG_NONE);
    shared_heaps.push_back(std::move(heap));
    for (uint32_t m = c; m < end; ++m)
      shared_mapped[m >> 6].fetch_or(1ull << (m & 63), std::memory_order_release);
    shared_mapped_chunks += chunks;
    // At most 128 lines (4 MB chunks of 512 MB); the frame places a mapping next to a glitch.
    REXLOG_INFO("ReXNative draw: shared memory {:08X}+{} MB mapped at frame {}, {} MB in all",
                c << kSharedChunkShift, chunks << (kSharedChunkShift - 20),
                watch_frame.load(std::memory_order_relaxed),
                shared_mapped_chunks << (kSharedChunkShift - 20));
    c = end - 1;
  }
  return true;
}

void DrawRenderer::Impl::FlushCopies(CommandStream* list) {
  if (copies.empty()) {
    TransitionShared(list, kSharedReadState);
    return;
  }
  ++diag.flushes;
  ++stats.copy_batches;
  TransitionShared(list, D3D12_RESOURCE_STATE_COPY_DEST);
  for (const VertexCopy& c : copies)
    list->CopyBufferRegion(shared.Get(), c.dst, c.src, c.src_offset, c.size);
  copies.clear();
  TransitionShared(list, kSharedReadState);
}

bool DrawRenderer::Impl::CommitCbv(CachedCbv& cb, uint32_t root_index, CommandStream* list) {
  if (!cb.gpu) {
    // Whole float4s (a CBV is read in them; `last` has room). Streaming stores: each upload
    // takes fresh lines that only the GPU reads, so they bypass the caches instead of being
    // read from memory for ownership and then pushing the game's code and data out.
    // D3D12Device::CloseAndExecute fences them before the GPU can read them.
    const uint32_t vectors = std::max<uint32_t>((cb.size + 15) / 16, 1);
    UploadPool::Alloc a;
    if (!constant_upload.Allocate(vectors * 16, 256, r.frame_fence(), &a)) return false;
    auto* dst = reinterpret_cast<simde__m128i*>(a.cpu);
    const auto* src = reinterpret_cast<const simde__m128i*>(cb.last);
    for (uint32_t i = 0; i < vectors; ++i)
      simde_mm_stream_si128(dst + i, simde_mm_load_si128(src + i));
    cb.gpu = a.gpu;
    ++diag.cbv_uploads[root_index & 15];
    diag.cbv_bytes[root_index & 15] += cb.size;
  }
  if (cb.bound != cb.gpu) {
    list->SetGraphicsRootConstantBufferView(root_index, cb.gpu);
    cb.bound = cb.gpu;
  }
  return true;
}

// The vertex bindings (fetch constant, stride) the translator found in a shader, which the
// SDK's Shader keeps protected: read through a member pointer taken in a derived class.
struct ShaderVertexBindings : rex::gpu::Shader {
  static const std::vector<VertexBinding>& Of(const rex::gpu::Shader& shader) {
    return shader.*(&ShaderVertexBindings::vertex_bindings_);
  }
};

void DrawRenderer::Impl::BindPreviousConstants(const DrawState& s, const DxbcShader& vs_generic,
                                               const DxbcShader* vs, CommandStream* list,
                                               const uint32_t* fetch_constants,
                                               uint32_t vertex_index_offset) {
  const uint64_t loose = vs_generic.GetUcodeDataHash() ^ uint64_t(s.count) ^
                         (uint64_t(s.primitive) << 58);
  const uint64_t identity = loose ^ (uint64_t(s.index_address) << 32);
  MotionHistory::Constants now = {vs, cb_float_vs.gpu, cb_fetch.gpu};
  // Where its vertices are: a vertex fetch constant's dword 0 is its base address and type
  // (vertex fetch k is 2 dwords at 2k: three of them a 6-dword fetch constant).
  const std::vector<rex::gpu::Shader::VertexBinding>& bindings =
      ShaderVertexBindings::Of(vs_generic);
  const uint32_t bases =
      std::min<uint32_t>(uint32_t(bindings.size()), MotionHistory::Constants::kVertexBases);
  auto fetch_dword0 = [](uint32_t fetch_constant) { return 2 * fetch_constant; };
  now.vertex_index_offset = vertex_index_offset;
  for (uint32_t i = 0; i < bases; ++i)
    now.vertex_base[i] = fetch_constants[fetch_dword0(bindings[i].fetch_constant)];
  // A/B in one run (kDebugAlternateMotion): the motion bits apply in even frames only.
  const uint32_t motion_off =
      (debug_mask & kDebugAlternateMotion) && (list_frame & 1) ? 0 : debug_mask;
  // Its first vertex (MotionHistory::Constants::anchor): in the first binding, the first
  // attribute of 3 or 4 floats (x, y, z) and the first of 2, at the draw's first vertex,
  // swapped as the fetch constant says. A position of 4 half floats, or of 4 16-bit integers
  // taken as they are (Sega Rally Revo's ground tiles; their scale is the shader's, alike for
  // the draws compared), counts as one of floats: x and y in the first dword's low and high
  // halves, z in the second's low half, as the vertex fetch reads them.
  if (bases && membase && !(debug_mask & kDebugNoAnchor)) {
    const rex::gpu::Shader::VertexBinding& b = bindings[0];
    const uint32_t endian = fetch_constants[fetch_dword0(b.fetch_constant) + 1] & 3;
    bool have_position = false, have_pair = false, finite = true;
    for (const rex::gpu::Shader::VertexBinding::Attribute& a : b.attributes) {
      const auto& fa = a.fetch_instr.attributes;
      const bool pair = fa.data_format == xenos::VertexFormat::k_32_32_FLOAT;
      const bool sixteen = !(motion_off & kDebugNoAnchor16);
      const bool half4 = sixteen && fa.data_format == xenos::VertexFormat::k_16_16_16_16_FLOAT;
      const bool short4 = sixteen && fa.data_format == xenos::VertexFormat::k_16_16_16_16;
      const bool position = fa.data_format == xenos::VertexFormat::k_32_32_32_FLOAT ||
                            fa.data_format == xenos::VertexFormat::k_32_32_32_32_FLOAT ||
                            half4 || short4;
      if ((!pair || have_pair) && (!position || have_position)) continue;
      const uint32_t n = half4 || short4 ? 2 : position ? 3 : 2, into = position ? 0 : 3;
      const uint64_t at = uint64_t(now.vertex_base[0] & 0x1FFFFFFCu) +
                          4 * (uint64_t(vertex_index_offset) * b.stride_words + uint32_t(fa.offset));
      if (fa.offset < 0 || at + 4 * n > (uint64_t(512) << 20)) continue;
      uint32_t dwords[3];
      for (uint32_t k = 0; k < n; ++k) {
        uint32_t v;
        std::memcpy(&v, membase + at + 4 * k, 4);
        if (endian == 1) v = ((v & 0xFF00FF00u) >> 8) | ((v & 0x00FF00FFu) << 8);  // 8in16
        if (endian == 2) v = __builtin_bswap32(v);                                   // 8in32
        if (endian == 3) v = (v >> 16) | (v << 16);                                  // 16in32
        dwords[k] = v;
      }
      if (half4 || short4) {
        const uint16_t c[3] = {uint16_t(dwords[0]), uint16_t(dwords[0] >> 16),
                               uint16_t(dwords[1])};
        for (uint32_t k = 0; k < 3; ++k)
          now.anchor[k] = half4             ? rex::xenos::HalfToFloat(c[k])
                          : fa.is_signed    ? float(int16_t(c[k]))
                                            : float(c[k]);
      } else {
        for (uint32_t k = 0; k < n; ++k) std::memcpy(&now.anchor[into + k], &dwords[k], 4);
      }
      for (uint32_t k = 0; k < (position ? 3u : 2u); ++k)
        finite = finite && std::isfinite(now.anchor[into + k]);
      (position ? have_position : have_pair) = true;
      if (have_position && have_pair) break;
    }
    now.anchor_valid = finite && (have_position || have_pair);
  }
  motion_history.set_buffers(!(motion_off & kDebugNoBufferMatch));
  const MotionHistory::Constants* previous =
      motion_history.Match(identity, loose, now, cb_float_vs.last, cb_float_vs.size);
  const MotionHistory::Found found = motion_history.found();
  MotionHistory::Constants camera;
  if (found == MotionHistory::Found::kCamera) {
    const std::vector<uint8_t>& floats = motion_history.camera_floats();
    UploadPool::Alloc a;
    if (constant_upload.Allocate(uint32_t(floats.size()), 256, r.frame_fence(), &a)) {
      std::memcpy(a.cpu, floats.data(), floats.size());
      camera = {vs, a.gpu, cb_fetch.gpu};
      previous = &camera;
    }
  }
  // No draw of its shader matched yet this frame (MotionHistory::pendable): its own constants
  // in memory of their own, which take the camera's registers from a later draw of its shader.
  MotionHistory::Constants late;
  if (found == MotionHistory::Found::kNone && motion_history.pendable() &&
      !(motion_off & kDebugNoLateCamera)) {
    UploadPool::Alloc a;
    if (constant_upload.Allocate(cb_float_vs.size, 256, r.frame_fence(), &a)) {
      std::memcpy(a.cpu, cb_float_vs.last, cb_float_vs.size);
      late = now;
      late.float_constants = a.gpu;
      previous = &late;
      motion_history.AddPending(static_cast<uint8_t*>(a.cpu));
    }
  }
  diag.motion_late += motion_history.TakeLate();
  diag.motion_unresolved += motion_history.TakeDropped();
  ++diag.motion_draws;
  ++motion_ordinal;
  diag.motion_copies += found == MotionHistory::Found::kCopy;
  diag.motion_nearest += found == MotionHistory::Found::kNearest;
  diag.motion_far += motion_history.refused();
  diag.motion_other_buffers += motion_history.TakeOtherBuffers();
  if (Upscaler* u = r.upscaler())
    u->NoteMotionMatch(motion_history.compared(), motion_history.refused());
  diag.motion_camera += previous == &camera;
  if (previous == &late) {
  } else if (previous && previous->vs == vs) {
    ++diag.motion_matched;
  } else {
    previous = &now;
  }
  // The previous pass computes the vertex index with this draw's first vertex (the system
  // constants are this draw's). A game that writes each frame's vertices into another buffer
  // and draws them from offsets into it (Jet Set Radio: two 4 MB buffers in turn, every draw
  // at its own first vertex) had the previous frame's draw read at this frame's offset: another
  // mesh's vertices, motion vectors a quarter of the screen long on a still scene, which FSR
  // followed and lost the characters' outlines and heads with. Its previous vertex fetch
  // constants are moved by the difference of the two first vertices, for each binding whose
  // buffer changed (the one it kept was written over this frame: its vertices stay, no motion).
  if (debug_mask & kDebugLogMotion) [[unlikely]] {
    // One line a motion draw: the k-th is the k-th draw writing the motion target in a capture
    // of that frame. found: 0 none, 1 order, 2 copy, 3 nearest, 4 camera; prev: its index in
    // the previous frame's motion draws.
    const MotionHistory::Constants* p =
        previous != &now && previous != &camera && previous != &late ? previous : nullptr;
    REXLOG_INFO(
        "ReXNative motion: f{} #{} d{} n={} prim={} found={}{}{}{} limit {:.0f} prev={}/{} off {} base {:08X} | "
        "buffers {} refusal {}{} formats {} | "
        "prev off {} base {:08X} | anchor {} ({:.4g} {:.4g} {:.4g} {:.4g} {:.4g}) prev {} "
        "({:.4g} {:.4g} {:.4g} {:.4g} {:.4g})",
        list_frame, motion_ordinal, frame_draws, s.count, uint32_t(s.primitive),
        uint32_t(found), motion_history.global() ? " global" : "", motion_history.refused() ? " far" : "",
        previous == &late ? " late" : "",
        double(motion_history.anchor_limit()),
        p ? int64_t(motion_history.last_index()) : -1, motion_history.previous_count(),
        vertex_index_offset, now.vertex_base[0], motion_history.stable() ? "kept" : "-",
        motion_history.last_refusal(), [&] {
          std::string f;
          if (motion_history.last_refusal() == 3 || motion_history.last_refusal() == 5) {
            for (int k = 0; k < 3; ++k)
              f += std::format(" c{}.{}:{:.4g}/{:.4g}", motion_history.apart()[k].offset / 16,
                               "xyzw"[(motion_history.apart()[k].offset / 4) & 3],
                               motion_history.apart()[k].now, motion_history.apart()[k].then);
            f += std::format(" turn {:.3g} @c{} ({:.4g} of {:.4g})", motion_history.turn(),
                             motion_history.turn_block().offset / 16,
                             motion_history.turn_block().now, motion_history.turn_block().then);
          }
          return f;
        }(), [&] {
          std::string f;
          if (bases)
            for (const auto& a : bindings[0].attributes)
              f += std::to_string(uint32_t(a.fetch_instr.attributes.data_format)) + "@" +
                   std::to_string(a.fetch_instr.attributes.offset) + ",";
          return f;
        }(), p ? p->vertex_index_offset : 0u,
        p ? p->vertex_base[0] : 0u, now.anchor_valid ? 1 : 0, now.anchor[0], now.anchor[1],
        now.anchor[2], now.anchor[3], now.anchor[4], p && p->anchor_valid ? 1 : 0,
        p ? p->anchor[0] : 0.f, p ? p->anchor[1] : 0.f, p ? p->anchor[2] : 0.f,
        p ? p->anchor[3] : 0.f, p ? p->anchor[4] : 0.f);
  }
  D3D12_GPU_VIRTUAL_ADDRESS previous_fetch = previous->fetch_constants;
  if (previous != &now && previous != &camera &&
      previous->vertex_index_offset != vertex_index_offset) {
    uint32_t moved[32 * 6];
    bool any = false;
    for (uint32_t i = 0; i < bases; ++i) {
      const uint32_t was = previous->vertex_base[i];
      if (was == now.vertex_base[i]) continue;
      if (!any) std::memcpy(moved, fetch_constants, sizeof(moved));
      any = true;
      const uint32_t shift = (previous->vertex_index_offset - vertex_index_offset) *
                             bindings[i].stride_words * 4;
      moved[fetch_dword0(bindings[i].fetch_constant)] = ((was & ~3u) + shift) | (was & 3u);
    }
    UploadPool::Alloc a;
    if (any && constant_upload.Allocate(uint32_t(sizeof(moved)), 256, r.frame_fence(), &a)) {
      std::memcpy(a.cpu, moved, sizeof(moved));
      previous_fetch = a.gpu;
      ++diag.motion_moved;
    }
  }
  if (bound_previous_float != previous->float_constants) {
    list->SetGraphicsRootConstantBufferView(kBindlessRoot_PreviousFloatConstantsVertex,
                                            previous->float_constants);
    bound_previous_float = previous->float_constants;
  }
  if (bound_previous_fetch != previous_fetch) {
    list->SetGraphicsRootConstantBufferView(kBindlessRoot_PreviousFetchConstantsVertex,
                                            previous_fetch);
    bound_previous_fetch = previous_fetch;
  }
}

uint32_t DrawRenderer::Impl::TextureDescriptor(const TextureBinding& b,
                                               const DxbcShader::TextureBinding& tb) {
  ++stats.srv_lookups;
  D3D12_SHADER_RESOURCE_VIEW_DESC desc = b.srv;
  // The translator's space for the binding: 2D array (1D/2D), cube, or 3D-or-stacked (either).
  const D3D12_SRV_DIMENSION dim = desc.ViewDimension;
  bool fits;
  switch (tb.dimension) {
    case xenos::FetchOpDimension::kCube:
      fits = dim == D3D12_SRV_DIMENSION_TEXTURECUBE;
      break;
    case xenos::FetchOpDimension::k3DOrStacked:
      fits = dim == D3D12_SRV_DIMENSION_TEXTURE3D || dim == D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      break;
    default:
      fits = dim == D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
      break;
  }
  if (!fits) return NullView(tb.dimension);
  if (tb.is_signed) {
    if (b.srv_signed_format == DXGI_FORMAT_UNKNOWN) return NullView(dim);
    desc.Format = b.srv_signed_format;
  }
  const uint64_t key = XXH3_64bits(&desc, sizeof(desc));
  auto views = srv_views.find(b.resource);
  if (views != srv_views.end())
    for (const auto& [view_key, index] : views->second)
      if (view_key == key) return index;
  uint32_t heap_index;
  if (!free_views.empty()) {
    heap_index = free_views.back();
    free_views.pop_back();
  } else if (views_allocated < kViewHeapSize) {
    heap_index = views_allocated++;
  } else {
    REXNATIVE_WARN_ONCE("ReXNative draw: view heap full ({} descriptors)", kViewHeapSize);
    return NullView(dim);
  }
  D3D12_CPU_DESCRIPTOR_HANDLE h = view_cpu;
  h.ptr += size_t(heap_index) * view_stride;
  device->CreateShaderResourceView(b.resource, &desc, h);
  const uint32_t index = heap_index - kViewTableStart;
  if (views == srv_views.end()) views = srv_views.try_emplace(b.resource).first;
  views->second.emplace_back(key, index);
  ++stats.srv_created;
  return index;
}

void DrawRenderer::Impl::ReleaseViews(const std::vector<ID3D12Resource*>& resources) {
  for (ID3D12Resource* resource : resources) {
    auto it = srv_views.find(resource);
    if (it == srv_views.end()) continue;
    for (const auto& view : it->second) free_views.push_back(view.second + kViewTableStart);
    srv_views.erase(it);
  }
  std::vector<ID3D12Resource*> sorted(resources);
  std::sort(sorted.begin(), sorted.end());
  for (size_t i = 0; i < (size_t(1) << kSrvMemoBits); ++i) {
    SrvMemo& m = srv_memo[i];
    if (m.resource && std::binary_search(sorted.begin(), sorted.end(), m.resource)) m = SrvMemo{};
  }
}

uint32_t DrawRenderer::Impl::SamplerDescriptor(const SamplerKey& k) {
  const uint32_t key = k.value();
  auto it = sampler_indices.find(key);
  if (it != sampler_indices.end()) return it->second;
  if (samplers_allocated >= kSamplerHeapSize) {
    REXNATIVE_WARN_ONCE("ReXNative draw: sampler heap full");
    return 0;
  }
  const uint32_t index = samplers_allocated++;
  D3D12_CPU_DESCRIPTOR_HANDLE h = sampler_cpu;
  h.ptr += size_t(index) * sampler_stride;
  D3D12_SAMPLER_DESC d = SamplerDesc(k);
  device->CreateSampler(&d, h);
  sampler_indices.emplace(key, index);
  ++stats.samplers_created;
  return index;
}

DrawRenderer::Impl::Pipeline* DrawRenderer::Impl::GetPipeline(uint64_t hash, const PipelineKey& key,
                                                              const DxbcShader::Translation& vs,
                                                              const DxbcShader::Translation* ps,
                                                              uint32_t variant, bool background) {
  auto it = pipelines.find(hash);
  Pipeline* p;
  if (it != pipelines.end()) {
    p = it->second.get();
    if (p->store_entry != PipelineStore::kNoEntry) {
      store.TouchEntry(p->store_entry);
      p->store_entry = PipelineStore::kNoEntry;
    }
  } else {
    if (new_pipelines_logged < kNewPipelineLog) {
      ++new_pipelines_logged;
      const auto st = pipeline_states.find(StateDigest(key));
      const auto pr = pipeline_pairs.find(PairDigest(key));
      REXLOG_INFO(
          "ReXNative pipelines: new at frame {}: vs {:016X}{} ps {:016X}{}{}, state {} "
          "({} pipelines), shader pair {} ({} pipelines)",
          r.frame_index(), vs.GetShader().GetUcodeDataHash(), variant & 1 ? " (bools)" : "",
          ps ? ps->GetShader().GetUcodeDataHash() : 0, variant & 2 ? " (bools)" : "",
          variant & 4 ? " (signs)" : "", st == pipeline_states.end() ? "new" : "known",
          st == pipeline_states.end() ? 0 : st->second,
          pr == pipeline_pairs.end() ? "new" : "known",
          pr == pipeline_pairs.end() ? 0 : pr->second);
    }
    p = CreatePipeline(hash, key, vs, ps, background);
    ++stats.pso_created;
    if (store.is_open()) {
      PipelineKey stored = key;
      stored.vs = stored.ps = nullptr;
      const Shader& vss = vs.GetShader();
      store.RecordShader(uint32_t(vss.GetType()), vss.GetUcodeDataHash(), vss.GetUcodeDwords(),
                         vss.GetUcodeDwordCount());
      if (ps) {
        const Shader& pss = ps->GetShader();
        store.RecordShader(uint32_t(pss.GetType()), pss.GetUcodeDataHash(), pss.GetUcodeDwords(),
                           pss.GetUcodeDwordCount());
      }
      store.RecordPipeline(vss.GetUcodeDataHash(), vs.GetModification(),
                           ps ? ps->GetShader().GetUcodeDataHash() : 0, ps ? ps->GetModification() : 0,
                           &stored);
      // One of the store's older records: mark it used so it stays (fresh records carry this
      // session already).
      store.TouchRecord(vss.GetUcodeDataHash(), vs.GetModification(),
                        ps ? ps->GetShader().GetUcodeDataHash() : 0, ps ? ps->GetModification() : 0,
                        &stored);
    }
  }
  return p;
}

void DrawRenderer::Impl::PromotePipeline(Pipeline* p) {
  p->prewarm = false;
  std::lock_guard<std::mutex> lock(pso_mutex);
  auto it = std::find_if(prewarm_jobs.begin(), prewarm_jobs.end(),
                         [p](const PipelineJob& j) { return j.target == p; });
  if (it == prewarm_jobs.end()) return;  // being compiled
  pso_jobs.push_back(*it);
  prewarm_jobs.erase(it);
}

void DrawRenderer::Impl::WaitForPipelines() {
  if (!frame_pending.empty() && !Holds()) {
    // Shown without the draws of the pipelines still compiling (fewer than hold_min): no wait;
    // the workers go on, and those draws come back as their pipelines are ready.
    ++stats.frames_partial;
    REXNATIVE_LOG_FIRST(8, INFO,
                        "ReXNative pipelines: frame {} shown without the draws of {} pipeline(s) "
                        "still compiling (a frame is held from {})",
                        r.frame_index(), frame_pending.size(), hold_min);
  }
  if (Holds()) {
    const auto t0 = std::chrono::steady_clock::now();
    {
      std::unique_lock<std::mutex> lock(pso_mutex);
      pso_waiting = true;
      pso_wait_cv.notify_all();
      pso_ready_cv.wait_for(lock, kPipelineWaitBudget, [this] {
        return std::none_of(frame_pending.begin(), frame_pending.end(), [](const Pipeline* p) {
          return p->state.load(std::memory_order_acquire) == kCompiling;
        });
      });
      pso_waiting = false;
    }
    stats.pso_wait_us += uint64_t(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
  }
  frame_pending.clear();
}

void DrawRenderer::Impl::WaitForPipeline(Pipeline* p) {
  const auto t0 = std::chrono::steady_clock::now();
  {
    std::unique_lock<std::mutex> lock(pso_mutex);
    pso_waiting = true;
    pso_wait_cv.notify_all();
    pso_ready_cv.wait_for(lock, kPipelineMustWait, [p] {
      return p->state.load(std::memory_order_acquire) != kCompiling;
    });
    pso_waiting = false;
  }
  const uint64_t us = uint64_t(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count());
  stats.pso_wait_us += us;
  REXNATIVE_LOG_FIRST(4, INFO,
                      "ReXNative pipelines: a memexport draw waited {} us for its pipeline "
                      "instead of being skipped",
                      us);
}

DrawRenderer::Impl::Pipeline* DrawRenderer::Impl::CreatePipeline(
    uint64_t hash, const PipelineKey& key, const DxbcShader::Translation& vs,
    const DxbcShader::Translation* ps, bool prewarm, uint32_t store_entry) {
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
  std::memset(&d, 0, sizeof(d));  // padding too: PipelineLibrary hashes the bytes
  d.pRootSignature = key.tessellation ? root_signature_ds.Get() : root_signature.Get();
  if (dynamic_depth_bias) d.Flags = D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS;
  d.IBStripCutValue = key.strip_cut == 1   ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF
                      : key.strip_cut == 2 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF
                                           : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
  if (key.tessellation) {
    // PipelineCache::CreateD3D12Pipeline: a vertex shader passing the index (or the adaptive
    // edge factors) on, the hull shader of the mode and patch, the guest shader as the domain one.
    const auto mode = xenos::TessellationMode(key.tessellation - 1);
    const auto type =
        DxbcShaderTranslator::Modification(vs.GetModification()).vertex.host_vertex_shader_type;
    using T = rex::gpu::Shader::HostVertexShaderType;
    const bool adaptive = mode == xenos::TessellationMode::kAdaptive;
    d.VS.pShaderBytecode = adaptive ? kTessellationAdaptiveVS : kTessellationIndexedVS;
    d.VS.BytecodeLength = adaptive ? sizeof(kTessellationAdaptiveVS) : sizeof(kTessellationIndexedVS);
    const BYTE* hs = nullptr;
    size_t hs_size = 0;
    const auto pick = [&](const BYTE* b, size_t n) { hs = b, hs_size = n; };
    switch (mode) {
      case xenos::TessellationMode::kDiscrete:
        if (type == T::kTriangleDomainCPIndexed) pick(kDiscreteTriangle3CPHS, sizeof(kDiscreteTriangle3CPHS));
        if (type == T::kTriangleDomainPatchIndexed) pick(kDiscreteTriangle1CPHS, sizeof(kDiscreteTriangle1CPHS));
        if (type == T::kQuadDomainCPIndexed) pick(kDiscreteQuad4CPHS, sizeof(kDiscreteQuad4CPHS));
        if (type == T::kQuadDomainPatchIndexed) pick(kDiscreteQuad1CPHS, sizeof(kDiscreteQuad1CPHS));
        break;
      case xenos::TessellationMode::kContinuous:
        if (type == T::kTriangleDomainCPIndexed) pick(kContinuousTriangle3CPHS, sizeof(kContinuousTriangle3CPHS));
        if (type == T::kTriangleDomainPatchIndexed) pick(kContinuousTriangle1CPHS, sizeof(kContinuousTriangle1CPHS));
        if (type == T::kQuadDomainCPIndexed) pick(kContinuousQuad4CPHS, sizeof(kContinuousQuad4CPHS));
        if (type == T::kQuadDomainPatchIndexed) pick(kContinuousQuad1CPHS, sizeof(kContinuousQuad1CPHS));
        break;
      case xenos::TessellationMode::kAdaptive:
        if (type == T::kTriangleDomainPatchIndexed) pick(kAdaptiveTriangleHS, sizeof(kAdaptiveTriangleHS));
        if (type == T::kQuadDomainPatchIndexed) pick(kAdaptiveQuadHS, sizeof(kAdaptiveQuadHS));
        break;
      default:
        break;
    }
    d.HS.pShaderBytecode = hs;
    d.HS.BytecodeLength = hs_size;
    d.DS.pShaderBytecode = vs.GetTranslatedBinary().data();
    d.DS.BytecodeLength = vs.GetTranslatedBinary().size();
  } else {
    d.VS.pShaderBytecode = vs.GetTranslatedBinary().data();
    d.VS.BytecodeLength = vs.GetTranslatedBinary().size();
  }
  if (ps && !key.disable_raster) {
    d.PS.pShaderBytecode = ps->GetTranslatedBinary().data();
    d.PS.BytecodeLength = ps->GetTranslatedBinary().size();
  } else if (!key.disable_raster && depth_float24 &&
             key.dsv == DXGI_FORMAT_D32_FLOAT_S8X24_UINT && key.depth_enable &&
             (key.depth_write ||
              D3D12_COMPARISON_FUNC(key.depth_func) != D3D12_COMPARISON_FUNC_ALWAYS)) {
    // A depth-only draw on a float24 target: the plugin's depth conversion pixel shader, so its
    // depth is in the same precision as the converted draws' (PipelineCache::CreateD3D12Pipeline).
    d.PS.pShaderBytecode = depth_float24 == 2 ? kFloat24RoundPS : kFloat24TruncatePS;
    d.PS.BytecodeLength =
        depth_float24 == 2 ? sizeof(kFloat24RoundPS) : sizeof(kFloat24TruncatePS);
  }
  if (key.gs_key) {
    auto g = geometry_shaders.find(key.gs_key);
    if (g == geometry_shaders.end()) {
      GeometryShaderKey gk;
      gk.key = key.gs_key;
      g = geometry_shaders.emplace(key.gs_key, CreateGeometryShader(gk)).first;
    }
    d.GS.pShaderBytecode = g->second.data();
    d.GS.BytecodeLength = g->second.size() * sizeof(uint32_t);
  }
  d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE(key.topology_type);
  d.RasterizerState.FillMode = key.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
  d.RasterizerState.CullMode = D3D12_CULL_MODE(key.cull);
  d.RasterizerState.FrontCounterClockwise = key.front_ccw;
  d.RasterizerState.DepthBias = key.depth_bias;
  d.RasterizerState.SlopeScaledDepthBias = key.slope_scaled_depth_bias;
  d.RasterizerState.DepthClipEnable = key.depth_clip;
  d.SampleMask = UINT_MAX;
  d.SampleDesc.Count = key.samples;
  if (!key.disable_raster) {
    d.DepthStencilState.DepthEnable = key.depth_enable;
    d.DepthStencilState.DepthWriteMask =
        key.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC(key.depth_func);
    if (!key.depth_enable) d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.DepthStencilState.StencilEnable = key.stencil_enable;
    d.DepthStencilState.StencilReadMask = key.stencil_read_mask;
    d.DepthStencilState.StencilWriteMask = key.stencil_write_mask;
    auto face = [](const uint8_t f[4]) {
      D3D12_DEPTH_STENCILOP_DESC o;
      o.StencilFailOp = f[0] ? D3D12_STENCIL_OP(f[0]) : D3D12_STENCIL_OP_KEEP;
      o.StencilDepthFailOp = f[1] ? D3D12_STENCIL_OP(f[1]) : D3D12_STENCIL_OP_KEEP;
      o.StencilPassOp = f[2] ? D3D12_STENCIL_OP(f[2]) : D3D12_STENCIL_OP_KEEP;
      o.StencilFunc = f[3] ? D3D12_COMPARISON_FUNC(f[3]) : D3D12_COMPARISON_FUNC_ALWAYS;
      return o;
    };
    d.DepthStencilState.FrontFace = face(key.front);
    d.DepthStencilState.BackFace = face(key.back);
    d.DSVFormat = key.dsv;
  }
  d.BlendState.IndependentBlendEnable = TRUE;
  d.NumRenderTargets = key.num_rts;
  for (uint32_t i = 0; i < 4; ++i) {
    d.RTVFormats[i] = key.rtv[i];
    const PipelineKey::Rt& rt = key.rt[i];
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[i];
    b.BlendEnable = rt.blend;
    b.SrcBlend = kD3DBlend[rt.src];
    b.DestBlend = kD3DBlend[rt.dst];
    b.BlendOp = kD3DBlendOp[rt.op & 7];
    b.SrcBlendAlpha = kD3DBlend[rt.src_a];
    b.DestBlendAlpha = kD3DBlend[rt.dst_a];
    b.BlendOpAlpha = kD3DBlendOp[rt.op_a & 7];
    b.LogicOp = D3D12_LOGIC_OP_NOOP;
    b.RenderTargetWriteMask = rt.mask;
  }
  if (ps && DxbcShaderTranslator::Modification(ps->GetModification()).pixel.motion_vectors) {
    constexpr uint32_t kMotion = DxbcShaderTranslator::kMotionVectorRenderTarget;
    d.NumRenderTargets = kMotion + 1;
    d.RTVFormats[kMotion] = Upscaler::kMotionFormat;
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[kMotion];
    b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
    b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
    b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.LogicOp = D3D12_LOGIC_OP_NOOP;
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN;
  }
  // A slot without a format (the game's unbound targets, and those between them and the motion
  // vectors') neither blends nor writes: D3D12 refuses the pipeline otherwise (E_INVALIDARG).
  // Halo: Combat Evolved Anniversary leaves blending on for its unused MRT slots, so with the
  // motion vectors' slot 4 every one of those pipelines failed and its draws were never drawn.
  for (uint32_t i = 0; i < d.NumRenderTargets; ++i) {
    if (d.RTVFormats[i] != DXGI_FORMAT_UNKNOWN) continue;
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[i];
    b.BlendEnable = FALSE;
    b.LogicOpEnable = FALSE;
    b.RenderTargetWriteMask = 0;
  }
  Pipeline* p = pipelines.emplace(hash, std::make_unique<Pipeline>()).first->second.get();
  p->store_entry = store_entry;
  if (new_pipelines_logged < kNewPipelineLog) {
    ++pipeline_states[StateDigest(key)];
    ++pipeline_pairs[PairDigest(key)];
  }
  if (!pso_threads.empty()) {
    p->prewarm = prewarm;
    {
      std::lock_guard<std::mutex> lock(pso_mutex);
      (prewarm ? prewarm_jobs : pso_jobs).push_back({p, d, !prewarm});
    }
    pso_cv.notify_one();
    return p;
  }
  HRESULT hr = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p->pso));
  if (FAILED(hr)) {
    LogRefusedPipeline(d, hr);
    p->state.store(kFailed, std::memory_order_relaxed);
    return p;
  }
  p->state.store(kReady, std::memory_order_relaxed);
  return p;
}

void DrawRenderer::Impl::Prewarm() {
  const std::vector<PipelineStore::Pipeline>& list = store.loaded_pipelines();
  // The store is ordered most recently used first; its hot prefix is prewarmed (every record
  // by default, --rexnative_pipeline_prewarm_sessions; the rest compiles on demand if it comes
  // up).
  const size_t hot = std::min(store.hot_count(), list.size());
  if (prewarm_next >= hot) return;
  const auto t0 = std::chrono::steady_clock::now();
  auto load = [&](uint64_t hash, xenos::ShaderType type) -> DxbcShader* {
    const PipelineStore::Shader* s = store.loaded_shader(hash);
    if (!s || s->type != uint32_t(type) || s->ucode.empty()) return nullptr;
    return shaders.Load(type, s->ucode.data(), uint32_t(s->ucode.size()));
  };
  do {
    const size_t index = prewarm_next++;
    const PipelineStore::Pipeline& sp = list[index];
    // An upscaler session's motion vector pipelines: unused without the upscaler. A record
    // whose vertex and pixel shaders disagree on them cannot link (an older renderer's: D3D12
    // refused each one, "TEXCOORD n ... not provided by the output stage").
    const bool vs_motion = DxbcShaderTranslator::Modification(sp.vs_mod).vertex.motion_vectors;
    const bool ps_motion =
        sp.ps_hash && DxbcShaderTranslator::Modification(sp.ps_mod).pixel.motion_vectors;
    if (sp.ps_hash && vs_motion != ps_motion) {
      ++prewarm_failed;
      continue;
    }
    if (!r.upscaler() && (vs_motion || ps_motion)) continue;
    DxbcShader* vs = load(sp.vs_hash, xenos::ShaderType::kVertex);
    DxbcShader* ps = sp.ps_hash ? load(sp.ps_hash, xenos::ShaderType::kPixel) : nullptr;
    DxbcShader::Translation* vst = vs ? shaders.Translate(*vs, sp.vs_mod) : nullptr;
    DxbcShader::Translation* pst = ps ? shaders.Translate(*ps, sp.ps_mod) : nullptr;
    if (!vst || (sp.ps_hash && !pst) || sp.key.size() != sizeof(PipelineKey)) {
      ++prewarm_failed;
      continue;
    }
    PipelineKey key;
    std::memcpy(&key, sp.key.data(), sizeof(key));
    key.vs = vst;
    key.ps = pst;
    const uint64_t hash = XXH3_64bits(&key, sizeof(key));
    if (!pipelines.count(hash)) CreatePipeline(hash, key, *vst, pst, true, uint32_t(index));
  } while (prewarm_next < hot &&
           std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2));
  prewarm_ms +=
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  ++prewarm_frames;
  if (prewarm_next == hot)
    REXLOG_INFO(
        "ReXNative pipelines: prewarm queued {} of {} recorded pipelines ({} failed) in "
        "{:.1f} ms over {} frames",
        hot - prewarm_failed, list.size(), prewarm_failed, prewarm_ms, prewarm_frames);
}

namespace {

// Whether the host would cut 32-bit guest indices `guest` (raw, guest endian) elsewhere than the
// guest: the guest where the low 24 bits are the reset index (`reset_ge` under `mask_ge`, both in
// guest endian), the host where all 32 are 0xFFFFFFFF.
bool ResetCutsApart(const uint32_t* guest, uint32_t count, uint32_t reset_ge, uint32_t mask_ge) {
  uint32_t apart = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t v = guest[i];
    apart |= uint32_t((v & mask_ge) == reset_ge) ^ uint32_t(v == 0xFFFFFFFFu);
  }
  return apart != 0;
}

// Fan vertex i is guest index i of `guest`, or i itself without one. With `is_reset` (primitive
// reset on), an index it matches ends the fan and the next index starts a new one, as Xenos and
// the SDK's primitive processor do; the triangles a reset takes away stay as degenerate ones
// (the list keeps its (count - 2) * 3 indices).
template <typename T, typename IsReset>
void FanAsList(const uint8_t* guest, uint32_t count, T* out, IsReset is_reset) {
  auto at = [guest](uint32_t i) {
    if (!guest) return T(i);
    T v;
    std::memcpy(&v, guest + size_t(i) * sizeof(T), sizeof(T));
    return v;
  };
  if (count < 3) return;
  T* const end = out + size_t(count - 2) * 3;
  uint32_t start = 0;
  T first = at(0);
  if (guest && is_reset(first)) start = 1;
  for (uint32_t p = 1; p < count; ++p) {
    const T v = at(p);
    if (guest && is_reset(v)) {
      start = p + 1;
      continue;
    }
    if (p == start) first = v;
    if (p < start + 2) continue;
    out[0] = at(p - 1);
    out[1] = v;
    out[2] = first;
    out += 3;
  }
  // Degenerate triangles where resets took some away.
  const T pad = first;
  for (; out < end; out += 3) out[0] = out[1] = out[2] = pad;
}

}  // namespace

void DrawRenderer::Impl::WriteFanIndices(const DrawState& s, uint32_t count, bool wide,
                                         uint8_t* out) const {
  const uint8_t* guest = s.indexed ? membase + s.index_address : nullptr;
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(s.regs);
  const bool reset = guest && regs.Get<reg::PA_SU_SC_MODE_CNTL>().multi_prim_ib_ena;
  const uint32_t reset_index = regs.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx;
  const auto endian = xenos::Endian(s.index_endian);
  if (wide) {
    // 32-bit indices: Xenos compares their low 24 bits (UploadReset32).
    const uint32_t reset_ge = xenos::GPUSwap(reset_index & xenos::kVertexIndexMask, endian);
    const uint32_t mask_ge = xenos::GPUSwap(xenos::kVertexIndexMask, endian);
    FanAsList(guest, count, reinterpret_cast<uint32_t*>(out),
              [=](uint32_t v) { return reset && (v & mask_ge) == reset_ge; });
  } else {
    const uint16_t reset_ge = xenos::GPUSwap(uint16_t(reset_index), endian);
    FanAsList(guest, count, reinterpret_cast<uint16_t*>(out),
              [=](uint16_t v) { return reset && v == reset_ge; });
  }
}

bool DrawRenderer::Impl::UploadReset32(const DrawState& s, uint64_t tag,
                                       D3D12_GPU_VIRTUAL_ADDRESS* out) {
  *out = 0;
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(s.regs);
  const auto prim = xenos::PrimitiveType(s.primitive);
  if (!s.indexed || !s.index_32bit || !s.index_address || s.count == 0 ||
      !regs.Get<reg::PA_SU_SC_MODE_CNTL>().multi_prim_ib_ena ||
      (prim != xenos::PrimitiveType::kLineStrip && prim != xenos::PrimitiveType::kTriangleStrip))
    return true;
  const auto endian = xenos::Endian(s.index_endian);
  const uint32_t reset_ge =
      xenos::GPUSwap(regs.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx, endian);
  const uint32_t mask_ge = xenos::GPUSwap(xenos::kVertexIndexMask, endian);
  if (!InSharedMemory(s.index_address, s.count * 4)) return true;
  const uint32_t* guest = reinterpret_cast<const uint32_t*>(membase + s.index_address);
  if (!ResetCutsApart(guest, s.count, reset_ge, mask_ge)) return true;
  UploadPool::Alloc a;
  if (!vertex_upload.Allocate(uint64_t(s.count) * 4, 16, tag, &a)) return false;
  uint32_t* host = reinterpret_cast<uint32_t*>(a.cpu);
  for (uint32_t i = 0; i < s.count; ++i) {
    const uint32_t v = guest[i] & mask_ge;
    host[i] = v == reset_ge ? 0xFFFFFFFFu : v;
  }
  REXNATIVE_LOG_FIRST(4, INFO,
                      "ReXNative draw: 32-bit indices at {:08X} ({}) copied with their reset "
                      "index {:08X} as the host's strip cut",
                      s.index_address, s.count, reset_ge);
  *out = a.gpu;
  return true;
}

DrawRenderer::Impl::FanIndices DrawRenderer::Impl::UploadFanIndices(const DrawState& s,
                                                                    uint64_t tag) {
  const uint32_t host_count = (s.count - 2) * 3;
  const bool wide = s.indexed ? s.index_32bit : s.count > 0xFFFF;
  UploadPool::Alloc a;
  if (!vertex_upload.Allocate(uint64_t(host_count) * (wide ? 4 : 2), 16, tag, &a)) return {};
  WriteFanIndices(s, s.count, wide, a.cpu);
  return {a.gpu, host_count, wide};
}

DxbcShader* DrawRenderer::Impl::LoadShader(ShaderMemo* table, ShaderMemo*& last,
                                           const ShaderRef& ref, xenos::ShaderType type) {
  if (!ref.ucode || !ref.dwords) return nullptr;
  if (ref.immediate_seq == kReplayedShaderSeq) [[unlikely]]
    return LoadReplayedShader(ref, type);
  // The previous draw's shader again (most draws): no guest memory read, as before the table.
  if (last && last->shader && last->ucode == ref.ucode && last->dwords == ref.dwords &&
      last->immediate_seq == ref.immediate_seq && last->binding == ref.binding)
    return last->shader;
  // Declaration-patched vertex shaders (IM_LOAD_IMMEDIATE) come from the tracker's copy.
  const uint32_t* ucode =
      ref.immediate ? ref.immediate : reinterpret_cast<const uint32_t*>(membase + ref.ucode);
  uint32_t sample[ShaderMemo::kSample];
  for (uint32_t i = 0; i < ShaderMemo::kSample / 2; ++i) {
    sample[i] = ucode[std::min(i, ref.dwords - 1)];
    sample[ShaderMemo::kSample / 2 + i] = ucode[ref.dwords - 1 - std::min(i, ref.dwords - 1)];
  }
  ShaderMemo& memo = table[ShaderMemo::Slot(ref)];
  last = &memo;
  if (memo.shader && memo.ucode == ref.ucode && memo.dwords == ref.dwords &&
      memo.immediate_seq == ref.immediate_seq &&
      std::memcmp(memo.sample, sample, sizeof(sample)) == 0) {
    if (memo.binding == ref.binding) return memo.shader;
    REXNATIVE_LOG_FIRST(
        8, INFO, "ReXNative draw: vertex shader {:08X} ({} dwords) rebound in place at frame {}",
        ref.ucode, ref.dwords, r.frame_index());
  }
  memo.ucode = ref.ucode;
  memo.dwords = ref.dwords;
  memo.immediate_seq = ref.immediate_seq;
  memo.binding = ref.binding;
  std::memcpy(memo.sample, sample, sizeof(sample));
  PrepareDiag& pd = PrepDiag();
  ++pd.shader_loads;
  if (ref.immediate) ++pd.shader_loads_immediate;
  memo.shader = shaders.Load(type, ucode, ref.dwords);
  return memo.shader;
}

// A shader a replayed command buffer loaded: its `binding` is the XXH3 of its whole ucode
// (cmd_replay.cpp), which decides alone, with the address and size, whether an entry holds it.
DxbcShader* DrawRenderer::Impl::LoadReplayedShader(const ShaderRef& ref, xenos::ShaderType type) {
  const bool pixel = type == xenos::ShaderType::kPixel;
  ShaderMemo* const table = pixel ? replay_ps_memo : replay_vs_memo;
  ShaderMemo*& last = pixel ? replay_ps_last : replay_vs_last;
  const auto holds = [&ref](const ShaderMemo& m) {
    return m.shader && m.ucode == ref.ucode && m.dwords == ref.dwords && m.binding == ref.binding;
  };
  if (last && holds(*last)) return last->shader;
  const uint32_t key = ref.ucode ^ (ref.dwords << 16) ^ uint32_t(ref.binding ^ (ref.binding >> 32));
  ShaderMemo& memo = table[(key * 0x9E3779B1u) >> (32 - ShaderMemo::kBits)];
  last = &memo;
  if (holds(memo)) return memo.shader;
  memo.ucode = ref.ucode;
  memo.dwords = ref.dwords;
  memo.immediate_seq = ref.immediate_seq;
  memo.binding = ref.binding;
  ++PrepDiag().shader_loads;
  const uint32_t* ucode =
      ref.immediate ? ref.immediate : reinterpret_cast<const uint32_t*>(membase + ref.ucode);
  memo.shader = shaders.Load(type, ucode, ref.dwords);
  return memo.shader;
}

// Vertex ranges the VS fetches and the index range into `out`. Fan indices are only checked:
// WriteFanIndices reads them from guest memory.
bool DrawRenderer::Impl::RequestVertices(const DrawState& s, const DxbcShader& vs,
                                         std::vector<VertexCopy>& out) {
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(s.regs);
  const Shader::ConstantRegisterMap& vmap = vs.GetConstantRegisterMap();
  // A replayed draw's data from a recorded Begin call: the recording's own memory, rewritten
  // each time the game records again; watching it would fault on every recording.
  const bool replayed = s.fn == HookFn::kRunCommandBuffer;
  for (uint32_t w = 0; w < 3; ++w) {
    uint32_t bits = vmap.vertex_fetch_bitmap[w];
    while (bits) {
      uint32_t b = uint32_t(std::countr_zero(bits));
      bits &= bits - 1;
      const uint32_t index = w * 32 + b;
      xenos::VertexFetch f = regs.GetVertexFetch(index);
      // A vertex fetch constant of another type is still read as one (Xenia Canary b083312,
      // gpu_allow_invalid_fetch_constants: missing characters in 5454086C and 425607FE).
      if (f.type != xenos::FetchConstantType::kVertex) {
        REXNATIVE_WARN_ONCE("ReXNative draw: vertex fetch {} has type {} ({:08X} {:08X})", index,
                       uint32_t(f.type), f.dword_0, f.dword_1);
      }
      const uint32_t start = f.address << 2, size = f.size << 2;
      const bool inline_data = (s.inline_vertices && start == s.inline_vertices) ||
                               (replayed && cmdbuf::InlineData(start, size));
      if (coherency) coherency->slot = uint8_t(index);
      if (!RequestRange(start, size, !inline_data, out)) return false;
    }
  }
  if (coherency) coherency->slot = 0xFF;
  if (!s.indexed) return true;
  const uint32_t index_bytes = s.count * (s.index_32bit ? 4u : 2u);
  if (xenos::PrimitiveType(s.primitive) == xenos::PrimitiveType::kTriangleFan)
    return InSharedMemory(s.index_address, index_bytes);
  // Inline indices (BeginIndexedVertices) are in the push buffer like inline vertices: copied
  // for every draw rather than watched.
  const bool inline_indices =
      s.inline_indices || (replayed && cmdbuf::InlineData(s.index_address, index_bytes));
  return RequestRange(s.index_address, index_bytes, !inline_indices, out);
}

// A memexport draw's destination ranges into `out` like its vertex ranges (what the shaders do
// not write keeps the guest's bytes), then marked as the GPU's (gpu_written).
bool DrawRenderer::Impl::RequestMemexport(const DrawState& s, const DxbcShader& vs,
                                          const DxbcShader* ps, std::vector<VertexCopy>& out) {
  if (!memexport_on) return true;
  const bool vertex = vs.GetMemExportEMWritten() != 0;
  const bool pixel = ps && ps->GetMemExportEMWritten() != 0;
  if (!vertex && !pixel) return true;
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(s.regs);
  auto& ranges = prep_memexport_ranges;
  ranges.clear();
  if (vertex) AppendMemExportRanges(regs, vs, ranges);
  if (pixel) AppendMemExportRanges(regs, *ps, ranges);
  for (const auto& range : ranges) {
    const uint32_t start = range.base_address_dwords << 2, size = range.size_bytes;
    if (!size) continue;
    // RequestRange gives memory only to the pages it copies; the shaders may write any of them.
    if (!InSharedMemory(start, size) || !MapShared(start, size) ||
        !RequestRange(start, size, true, out))
      return false;
    MarkGpuWritten(start, size);
    if (preparing && prep_memexport_guest)
      prep_memexport_guest->insert(prep_memexport_guest->end(), guest_physical + start,
                                   guest_physical + start + size);
  }
  if (preparing) segment_after_memexport = true;
  return true;
}

// A memexport shader that moves memory in place, as Halo: Anniversary's texture pool moves do
// (64 bytes a vertex, written 8 KB below or above where they are read, until EmulateGpuMemcpy
// knew that shader): the Xenos runs vertices in order, so a vertex reads what the earlier ones
// wrote and the original bytes the later ones will write. A PC GPU runs them in any order:
// colored noise on the textures, different each run. In chunks of at most (distance / bytes a
// vertex) vertices, in order, with a UAV barrier between them, no vertex reads what another of
// its chunk writes, so every read sees what it did on the console, in either direction. Strides are taken from the
// vertex bindings and from the export range over the vertex count (a larger estimate only makes
// the chunks smaller).
uint32_t DrawRenderer::Impl::MemexportChunk(const RegisterFile& regs, const DxbcShader& vs,
                                            uint32_t count) const {
  constexpr uint64_t kMaxChunks = 8192;
  if (count < 2) return 0;
  const std::vector<Shader::VertexBinding>& bindings = ShaderVertexBindings::Of(vs);
  uint64_t chunk = UINT64_MAX;
  for (const auto& range : draw_memexport_ranges) {
    const uint64_t d0 = uint64_t(range.base_address_dwords) << 2, d1 = d0 + range.size_bytes;
    if (d0 == d1) continue;
    const uint64_t d_step = (uint64_t(range.size_bytes) + count - 1) / count;
    for (const Shader::VertexBinding& b : bindings) {
      const xenos::VertexFetch f = regs.GetVertexFetch(b.fetch_constant);
      if (f.type != xenos::FetchConstantType::kVertex) continue;
      const uint64_t s0 = uint64_t(f.address) << 2, s1 = s0 + (uint64_t(f.size) << 2);
      // Apart, or each vertex rewriting its own bytes: one draw.
      if (s1 <= d0 || d1 <= s0 || s0 == d0) continue;
      const uint64_t step = std::max<uint64_t>({uint64_t(b.stride_words) * 4, d_step, 1});
      chunk = std::min(chunk, (d0 < s0 ? s0 - d0 : d0 - s0) / step);
    }
  }
  if (chunk >= count) return 0;
  if (!chunk || (count + chunk - 1) / chunk > kMaxChunks) {
    REXNATIVE_LOG_FIRST(4, INFO,
                        "ReXNative memexport: a draw of {} vertices exports over its own vertex "
                        "buffer too closely to split ({} vertices a chunk): one draw",
                        count, chunk);
    return 0;
  }
  REXNATIVE_LOG_FIRST(4, INFO,
                      "ReXNative memexport: a draw of {} vertices exports over its own vertex "
                      "buffer: {} host draws of {} vertices",
                      count, (count + chunk - 1) / chunk, chunk);
  return uint32_t(chunk);
}

void DrawRenderer::Impl::MarkGpuWritten(uint32_t start, uint32_t length) {
  const uint32_t first = start >> kPageShift, last = (start + length - 1) >> kPageShift;
  SetPageBits(gpu_written.get(), first, last + 1, true);
  gpu_written_any.store(true, std::memory_order_relaxed);
  // A hot page is hashed by each request instead of watched: it is watched again, so that a guest
  // write to it still ends the GPU's ownership.
  const uint32_t frame = watch_frame.load(std::memory_order_relaxed);
  for (uint32_t w = first >> 6; w <= last >> 6; ++w) {
    uint64_t bits = hot[w].load(std::memory_order_relaxed) & PageMask(w, first, last);
    if (!bits) continue;
    hot[w].fetch_and(~bits, std::memory_order_relaxed);
    pending[w].fetch_or(bits, std::memory_order_relaxed);
    while (bits) {
      const uint32_t p = (w << 6) + uint32_t(std::countr_zero(bits));
      bits &= bits - 1;
      quick_rewrites[p].store(0, std::memory_order_relaxed);
      armed_frame[p].store(frame, std::memory_order_relaxed);
      QueueArm(p, p + 1, 0);
    }
  }
}

// Whether a texture the draw fetches lies over a range of the pending memexport readback (the
// texture cache loads textures from guest memory).
bool DrawRenderer::Impl::TexturesReadMemexport(const RegisterFile& regs,
                                               uint32_t used_textures) const {
  while (used_textures) {
    const uint32_t i = uint32_t(std::countr_zero(used_textures));
    used_textures &= used_textures - 1;
    TextureKey key;
    if (!TextureKeyFromFetch(&regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + i * 6], &key)) continue;
    uint32_t base_bytes, mips_bytes;
    GetGuestExtents(key, &base_bytes, &mips_bytes);
    const uint32_t base = key.base_page << 12, mips = key.mip_page << 12;
    auto overlaps = [&](const std::vector<MemexportPending>& list) {
      for (const MemexportPending& p : list) {
        const uint32_t end = p.start + p.size;
        if ((base_bytes && base < end && p.start < base + base_bytes) ||
            (mips_bytes && mips < end && p.start < mips + mips_bytes))
          return true;
      }
      return false;
    };
    if (overlaps(memexport_pending) ||
        (memexport_inflight.active && overlaps(memexport_inflight.pending)))
      return true;
  }
  return false;
}

// Readback: the bytes of the draw's ranges (draw_memexport_ranges) before the batch's first
// export to each, which FlushMemexport compares with.
void DrawRenderer::Impl::SnapshotMemexport(CommandStream* list, const DrawPrep* prep) {
  auto covered = [&](uint32_t start, uint32_t size) {
    for (const MemexportPending& p : memexport_pending)
      if (p.start <= start && start + size <= p.start + p.size) return true;
    return false;
  };
  uint64_t need = 0;
  for (const auto& range : draw_memexport_ranges)
    if (!covered(range.base_address_dwords << 2, range.size_bytes)) need += range.size_bytes;
  if (!need) return;
  if (memexport_used + need > memexport_capacity) {
    FlushMemexport(kFlushFull);  // the GPU is done with the buffers after it
    if (need > memexport_capacity) {
      memexport_before.Reset();
      memexport_after.Reset();
      memexport_capacity = 0;
      const uint64_t size = std::max<uint64_t>(16u << 20, std::bit_ceil(need));
      if (size > kSharedMemorySize ||
          !CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST,
                        "memexport snapshot", &memexport_before) ||
          !CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST,
                        "memexport readback", &memexport_after)) {
        REXLOG_WARN("ReXNative memexport: no readback buffers for {} bytes; readback off", need);
        memexport_before.Reset();
        memexport_after.Reset();
        memexport_readback = false;
        return;
      }
      memexport_capacity = uint32_t(size);
    }
  }
  // Prepare's copies of the ranges, in the same order (none for a draw without Prepare).
  uint64_t guest_size = 0;
  for (const auto& range : draw_memexport_ranges) guest_size += range.size_bytes;
  const uint8_t* guest = prep && guest_size && prep->memexport_guest_size == guest_size
                             ? prep->memexport_guest
                             : nullptr;
  TransitionShared(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
  uint32_t guest_offset = 0;
  for (const auto& range : draw_memexport_ranges) {
    const uint32_t start = range.base_address_dwords << 2, size = range.size_bytes;
    const uint32_t at = guest_offset;
    guest_offset += size;
    if (!size || covered(start, size)) continue;
    list->CopyBufferRegion(memexport_before.Get(), memexport_used, shared.Get(), start, size);
    memexport_pending.push_back({start, size, memexport_used, guest != nullptr});
    if (guest) {
      memexport_issue.resize(memexport_used + size);
      std::memcpy(memexport_issue.data() + memexport_used, guest + at, size);
    }
    memexport_used += size;
  }
}

bool DrawRenderer::Impl::CopyMemexportIndices(CommandStream* list, uint32_t start, uint32_t bytes,
                                              bool wide, D3D12_INDEX_BUFFER_VIEW* out) {
  if (!InSharedMemory(start, bytes)) return false;
  if (bytes > memexport_indices_size) {
    // The frame's earlier draws may still read the old one.
    if (memexport_indices)
      memexport_retired.emplace_back(r.frame_fence(), std::move(memexport_indices));
    memexport_indices_size = 0;
    const uint32_t size = std::max(64u << 10, std::bit_ceil(bytes));
    if (!CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, size, D3D12_RESOURCE_STATE_COMMON,
                      "memexport indices", &memexport_indices))
      return false;
    memexport_indices_size = size;
    memexport_indices_state = D3D12_RESOURCE_STATE_COMMON;
  }
  TransitionShared(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_RESOURCE_BARRIER b;
  if (memexport_indices_state != D3D12_RESOURCE_STATE_COPY_DEST) {
    b = TransitionBarrier(memexport_indices.Get(), memexport_indices_state,
                          D3D12_RESOURCE_STATE_COPY_DEST);
    list->ResourceBarrier(1, &b);
  }
  list->CopyBufferRegion(memexport_indices.Get(), 0, shared.Get(), start, bytes);
  b = TransitionBarrier(memexport_indices.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_INDEX_BUFFER);
  list->ResourceBarrier(1, &b);
  memexport_indices_state = D3D12_RESOURCE_STATE_INDEX_BUFFER;
  out->BufferLocation = memexport_indices->GetGPUVirtualAddress();
  out->SizeInBytes = bytes;
  out->Format = wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
  return true;
}

// The readback of the batch: the ranges after its draws into memexport_after, the frame so far
// submitted and waited for (NativeRenderer::SubmitAndWait), and the bytes that differ from the
// snapshot written into guest memory. Textures over them load again at their next use.
uint64_t DrawRenderer::Impl::MergeMemexport(const uint8_t* before, const uint8_t* after,
                                            const uint8_t* issue,
                                            const std::vector<MemexportPending>& pending,
                                            uint64_t* kept_out) {
  // A byte the guest wrote after the draw is newer than the GPU's write, which on the console
  // landed when the draw ran: it stays. Iron Brigade's level loading frees memory its memexport
  // draws wrote and loads meshes into it before the next Swap; copied back over them, a house's
  // vertex buffer became the old texture blocks (green shards). Such a byte differs from both
  // the snapshot (shared memory before the draw) and guest memory when the game issued the draw
  // (`issue`). Differing from the snapshot alone is no proof: shared memory may not have had
  // the guest's last bytes yet (pages the GPU owns are copied again only once a guest write
  // faults on them, which a write before the page's watch was armed does not), and Halo:
  // Anniversary's textures, which a memexport shader writes, then kept the bytes it wrote them
  // from (colored noise).
  uint64_t changed = 0, kept = 0;
  auto merge = [&](const uint8_t* b, const uint8_t* a, const uint8_t* i, uint8_t* g,
                   uint32_t j) {
    if (g[j] != b[j] && (!i || g[j] != i[j])) {
      ++kept;
      return;
    }
    g[j] = a[j];
    ++changed;
  };
  for (const MemexportPending& p : pending) {
    // Per byte (exports of 8 and 16 bit formats), 8 bytes at a time where nothing changed.
    const uint8_t* b = before + p.offset;
    const uint8_t* a = after + p.offset;
    const uint8_t* is = p.issued && issue ? issue + p.offset : nullptr;
    uint8_t* g = guest_physical + p.start;
    uint32_t lo = p.size, hi = 0, i = 0;
    for (; i + 8 <= p.size; i += 8) {
      uint64_t x, y;
      std::memcpy(&x, b + i, 8);
      std::memcpy(&y, a + i, 8);
      if (x == y) continue;
      for (uint32_t j = i; j < i + 8; ++j)
        if (a[j] != b[j]) merge(b, a, is, g, j);
      lo = std::min(lo, i);
      hi = i + 8;
    }
    for (; i < p.size; ++i)
      if (a[i] != b[i]) {
        merge(b, a, is, g, i);
        lo = std::min(lo, i);
        hi = i + 1;
      }
    if (lo < hi) r.textures().InvalidateWritten(p.start + lo, hi - lo);
  }
  if (kept) {
    mx.kept += kept;
    REXNATIVE_LOG_FIRST(4, INFO,
                        "ReXNative memexport: {} bytes the guest wrote after a memexport draw "
                        "kept (the draw's results not copied over them)",
                        kept);
  }
  mx.changed += changed;
  *kept_out = kept;
  return changed;
}

void DrawRenderer::Impl::DeferMemexport() {
  if (memexport_pending.empty()) return;
  // Only ranges the game's memexport draws have kept writing over the last frames go
  // asynchronously: the CPU may read what a new one produced as soon as the next frame (Iron
  // Brigade's level loading decompresses textures on the GPU into scratch memory and copies them
  // on with the CPU: a frame late, they came out as colored blocks).
  const uint64_t frame = r.frame_index();
  bool steady = memexport_async;
  for (const MemexportPending& p : memexport_pending) {
    bool seen = false;
    for (const MemexportRecent& m : memexport_recent)
      if (m.start == p.start && m.size == p.size && frame - m.frame <= kMemexportSteadyFrames &&
          m.frame != frame) {
        seen = true;
        break;
      }
    steady &= seen;
  }
  for (const MemexportPending& p : memexport_pending) {
    auto it = std::find_if(memexport_recent.begin(), memexport_recent.end(),
                           [&](const MemexportRecent& m) {
                             return m.start == p.start && m.size == p.size;
                           });
    if (it != memexport_recent.end()) {
      it->frame = frame;
    } else {
      memexport_recent.push_back({p.start, p.size, frame});
    }
  }
  std::erase_if(memexport_recent, [&](const MemexportRecent& m) {
    return frame - m.frame > kMemexportSteadyFrames;
  });
  if (!steady) {
    FlushMemexport(kFlushSwap);
    return;
  }
  // The previous frame's: its fence has normally passed by now.
  FinishMemexportInFlight(true);
  CommandStream* list = r.command_list();
  // The Swap's BeginFrame may have opened a new list: shared memory's state is then the common
  // one, not what this module last set (a barrier from the wrong state copied half-written data,
  // texture blocks of colored dots).
  SyncListFrame();
  TransitionShared(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
  uint64_t bytes = 0;
  for (const MemexportPending& p : memexport_pending) {
    list->CopyBufferRegion(memexport_after.Get(), p.offset, shared.Get(), p.start, p.size);
    bytes += p.size;
  }
  MemexportInFlight& f = memexport_inflight;
  f.active = true;
  f.fence = r.frame_fence();
  f.pending.swap(memexport_pending);
  f.issue.swap(memexport_issue);
  f.used = memexport_used;
  f.capacity = memexport_capacity;
  f.before = std::move(memexport_before);
  f.after = std::move(memexport_after);
  memexport_pending.clear();
  memexport_issue.clear();
  memexport_used = 0;
  // The next frame's snapshots go into the other pair (none yet: SnapshotMemexport makes one).
  memexport_before = std::move(memexport_spare_before);
  memexport_after = std::move(memexport_spare_after);
  memexport_capacity = memexport_spare_capacity;
  memexport_spare_capacity = 0;
  if (!memexport_flush_logged) {
    memexport_flush_logged = true;
    REXLOG_INFO("ReXNative memexport: first readback (at the Swap, asynchronous): {} ranges, {} "
                "bytes copied back once the GPU has finished the frame",
                f.pending.size(), bytes);
  }
  ++mx.flushes;
  ++mx.flush_by[kFlushSwap];
  mx.bytes += bytes;
}

void DrawRenderer::Impl::FinishMemexportInFlight(bool wait) {
  MemexportInFlight& f = memexport_inflight;
  if (!f.active) return;
  D3D12Device& d = r.device();
  if (d.completed_fence() < f.fence) {
    if (!wait) return;
    const uint64_t t0 = NowNs();
    d.WaitFence(f.fence);
    const uint64_t ns = NowNs() - t0;
    mx.wait_ns += ns;
    mx.wait_max_ns = std::max(mx.wait_max_ns, ns);
    ++mx.async_waits;
  }
  uint8_t *before = nullptr, *after = nullptr;
  const D3D12_RANGE read = {0, f.used};
  uint64_t kept = 0;
  if (SUCCEEDED(f.before->Map(0, &read, reinterpret_cast<void**>(&before))) &&
      SUCCEEDED(f.after->Map(0, &read, reinterpret_cast<void**>(&after)))) {
    MergeMemexport(before, after, f.issue.data(), f.pending, &kept);
  } else {
    REXNATIVE_WARN_ONCE("ReXNative memexport: mapping the readback buffers failed");
  }
  const D3D12_RANGE none = {0, 0};
  if (before) f.before->Unmap(0, &none);
  if (after) f.after->Unmap(0, &none);
  // Its buffers are the spare pair again (the larger pair when both exist).
  if (f.capacity >= memexport_spare_capacity) {
    memexport_spare_before = std::move(f.before);
    memexport_spare_after = std::move(f.after);
    memexport_spare_capacity = f.capacity;
  }
  f = MemexportInFlight{};
}

void DrawRenderer::Impl::FlushMemexport(MemexportFlush why) {
  if (memexport_pending.empty()) return;
  // The older results first: the merge compares with what guest memory held before them.
  FinishMemexportInFlight(true);
  CommandStream* list = r.command_list();
  SyncListFrame();
  TransitionShared(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
  uint64_t bytes = 0;
  for (const MemexportPending& p : memexport_pending) {
    list->CopyBufferRegion(memexport_after.Get(), p.offset, shared.Get(), p.start, p.size);
    bytes += p.size;
  }
  uint64_t wait_ns = 0;
  const bool submitted = r.SubmitAndWait(&wait_ns);
  uint64_t changed = 0, kept = 0;
  uint8_t *before = nullptr, *after = nullptr;
  const D3D12_RANGE read = {0, memexport_used};
  if (submitted &&
      SUCCEEDED(memexport_before->Map(0, &read, reinterpret_cast<void**>(&before))) &&
      SUCCEEDED(memexport_after->Map(0, &read, reinterpret_cast<void**>(&after)))) {
    changed = MergeMemexport(before, after, memexport_issue.data(), memexport_pending, &kept);
  } else if (submitted) {
    REXNATIVE_WARN_ONCE("ReXNative memexport: mapping the readback buffers failed");
  }
  const D3D12_RANGE none = {0, 0};
  if (before) memexport_before->Unmap(0, &none);
  if (after) memexport_after->Unmap(0, &none);
  static constexpr const char* kWhy[kFlushReasons] = {"a texture read", "buffers full", "Swap"};
  if (submitted && !memexport_flush_logged) {
    memexport_flush_logged = true;
    REXLOG_INFO("ReXNative memexport: first readback (at {}): {} ranges, {} bytes copied back, {} "
                "bytes changed, {} us waiting for the GPU",
                kWhy[why], memexport_pending.size(), bytes, changed, wait_ns / 1000);
  }
  ++mx.flushes;
  ++mx.flush_by[why];
  mx.bytes += bytes;
  mx.wait_ns += wait_ns;
  mx.wait_max_ns = std::max(mx.wait_max_ns, wait_ns);
  memexport_pending.clear();
  memexport_issue.clear();
  memexport_used = 0;
}

// Once per frame (DrawRenderer::EndFrame): index buffers retired by growth, and every 150 frames
// with memexport draws a summary.
void DrawRenderer::Impl::MemexportFrame(uint64_t completed_fence) {
  while (!memexport_retired.empty() && memexport_retired.front().first <= completed_fence)
    memexport_retired.erase(memexport_retired.begin());
  FinishMemexportInFlight(false);  // the asynchronous readback, once the GPU is done with it
  if (++mx.frames < 150) return;
  if (mx.draws) {
    REXLOG_INFO("ReXNative memexport: {} frames: {} draws, {} readbacks ({} before a texture "
                "read, {} buffers full, {} at the Swap), {:.2f} MB copied back, {:.1f} KB "
                "changed, {:.1f} KB kept (the guest wrote them after the draw), waits {:.0f} us "
                "on average, {:.0f} us at most ({} asynchronous readbacks waited)",
                mx.frames, mx.draws, mx.flushes, mx.flush_by[kFlushTextures],
                mx.flush_by[kFlushFull], mx.flush_by[kFlushSwap], double(mx.bytes) / (1 << 20),
                double(mx.changed) / 1024, double(mx.kept) / 1024,
                mx.flushes ? double(mx.wait_ns) / 1000.0 / double(mx.flushes) : 0.0,
                double(mx.wait_max_ns) / 1000.0, mx.async_waits);
  }
  mx = {};
}

// The GPU memory copy Iron Brigade's engine issues about 140 times a frame to move resources
// (level loading and streaming): a point list whose vertex shader fetches 64 bytes a vertex (8 x
// k_16_16_16_16 integer at a stride of 16 dwords) and exports them unchanged to a memexport stream
// of k_16_16_16_16 elements at element 8 * (index - c9.x) (c255 = 0, 1, 4, 8: the second group of
// 4 at + 4). On the GPU its results reach guest memory only through a readback that waits for
// the GPU (7 to 17 ms a frame on the Steam Deck), and the CPU uses them right after (the copies
// of meshes the GPU then drew from stale memory: huge stretched triangles, green shards). Here
// the bytes are moved in guest memory when the game issues the copy, as the console's shared
// memory would hold them once the GPU ran it, and the draw is dropped: the destination's pages
// are the guest's, uploaded again when a draw reads them. Anything that does not match the copy
// exactly goes to the GPU as before.
//
// Halo: Combat Evolved Anniversary's engine moves its streamed textures with the same copy
// (another register for the first element, c1): it compacts its texture pool, thousands of
// moves while a level loads, many overlapping (a block moved 8 KB down). On the GPU they raced
// (see MemexportChunk) and reached guest memory only through readbacks: textures of colored
// noise or zeros. Done in guest memory, in the order the game issues them, they are what the
// console's in-order GPU leaves (memmove: a block moved down copies forward).
//
// Asura's Wrath (Unreal Engine 3) moves its texture pool with it too (c7), 260 draws in a
// second while a menu or an episode loads, some overlapping their own source by less than a
// vertex's chunk ("too closely to split", so they raced on the GPU) and every Swap after them
// waited for the readback (9 ms on the PC). The Steam Deck's episode menu, whose text and
// pictures are textures moved this way as it opens, showed wrong text.
struct GpuMemcpyShader {
  uint64_t ucode_hash;
  uint32_t first_element_constant;  // c<n>.x: the vertex index of element 0
};
constexpr GpuMemcpyShader kGpuMemcpyShaders[] = {
    {0x71B69663FD98B9E5ull, 9},  // Iron Brigade
    {0x9E10D1C39A24E18Bull, 1},  // Halo: Combat Evolved Anniversary
    {0x896985CCFAF3C47Aull, 7},  // Asura's Wrath
};

bool DrawRenderer::Impl::EmulateGpuMemcpy(const DrawState& s, const DxbcShader& vs) {
  const uint64_t hash = vs.GetUcodeDataHash();
  const GpuMemcpyShader* known = nullptr;
  for (const GpuMemcpyShader& k : kGpuMemcpyShaders)
    if (k.ucode_hash == hash) known = &k;
  if (!known) return false;
  if (s.indexed || xenos::PrimitiveType(s.primitive) != xenos::PrimitiveType::kPointList ||
      !s.count)
    return false;
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(s.regs);
  auto vc = [&](uint32_t c, uint32_t k) {
    return regs.Get<float>(XE_GPU_REG_SHADER_CONSTANT_000_X + c * 4 + k);
  };
  if (vc(255, 0) != 0.0f || vc(255, 1) != 1.0f || vc(255, 2) != 4.0f || vc(255, 3) != 8.0f)
    return false;
  // The one vertex fetch.
  const Shader::ConstantRegisterMap& vmap = vs.GetConstantRegisterMap();
  int slot = -1;
  for (uint32_t w = 0; w < 3; ++w)
    for (uint32_t bits = vmap.vertex_fetch_bitmap[w]; bits; bits &= bits - 1) {
      if (slot >= 0) return false;
      slot = int(w * 32 + uint32_t(std::countr_zero(bits)));
    }
  if (slot < 0) return false;
  const xenos::VertexFetch f = regs.GetVertexFetch(uint32_t(slot));
  if (f.type != xenos::FetchConstantType::kVertex) return false;
  // The one export stream.
  const auto& streams = vs.GetMemExportStreamConstants();
  if (streams.size() != 1) return false;
  const xenos::MemExportStream st =
      regs.GetMemExportStream(regs.Get<reg::SQ_VS_CONST>().base + *streams.begin());
  if (st.const_0x1 != 0x1 || st.const_0x4b0 != 0x4B0 || st.const_0x96 != 0x96 ||
      rex::graphics::FormatInfo::Get(xenos::TextureFormat(st.format))->bits_per_pixel != 64)
    return false;
  const uint32_t first = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  const double element = double(first) - double(vc(known->first_element_constant, 0));
  if (element < 0.0 || element != std::floor(element)) return false;
  const uint64_t src_base = uint64_t(f.address) << 2, src_size = uint64_t(f.size) << 2;
  const uint64_t dst_base = uint64_t(st.base_address) << 2;
  const uint64_t dst_size = uint64_t(st.index_count) * 8;
  const uint64_t src_off = uint64_t(first) * 64, dst_off = uint64_t(element) * 64;
  uint64_t bytes = uint64_t(s.count) * 64;
  bytes = std::min(bytes, src_size > src_off ? src_size - src_off : 0);
  bytes = std::min(bytes, dst_size > dst_off ? dst_size - dst_off : 0);
  if (!bytes) return true;  // nothing the GPU would write either
  const uint64_t src = src_base + src_off, dst = dst_base + dst_off;
  if (src + bytes > kSharedMemorySize || dst + bytes > kSharedMemorySize) return false;
  // Through guest memory: a watched destination page faults as any guest write does, which
  // gives it back to the guest (the texture cache's watches too).
  std::memmove(guest_physical + dst, guest_physical + src, size_t(bytes));
  // And without a watch: the next request copies the pages again.
  const uint32_t p0 = uint32_t(dst >> kPageShift), p1 = uint32_t((dst + bytes - 1) >> kPageShift);
  SetPageBits(valid.get(), p0, p1 + 1, false);
  SetPageBits(gpu_written.get(), p0, p1 + 1, false);
  ++memcpy_count;
  memcpy_bytes += bytes;
  REXNATIVE_LOG_FIRST(4, INFO,
                      "ReXNative memexport: GPU memory copy of {} bytes {:08X} -> {:08X} done in "
                      "guest memory",
                      bytes, uint32_t(src), uint32_t(dst));
  return true;
}

void DrawRenderer::Impl::Prepare(const DrawState& s, uint64_t tag, DrawPrep* prep,
                                 std::vector<VertexCopy>* out, std::vector<AuditRange>* audit,
                                 std::vector<uint8_t>* memexport_guest) {
  prep->captured = r.textures().MarkCapture();
  if (!s.vs.ucode || !s.vs.dwords) return;
  if (trace::Recording()) [[unlikely]] {
    // What the player's draw reads besides the vertex ranges: the shaders' ucode (an immediate
    // one is in the draw's record) and a triangle fan's guest indices.
    if (!s.vs.immediate) trace::Mem(s.vs.ucode, s.vs.dwords * 4);
    if (s.ps.ucode && !s.ps.immediate) trace::Mem(s.ps.ucode, s.ps.dwords * 4);
    if (s.indexed && s.index_address)
      trace::Mem(s.index_address, s.count * (s.index_32bit ? 4 : 2));
  }
  prep->vs = LoadShader(vs_memo, vs_last, s.vs, xenos::ShaderType::kVertex);
  prep->ps = LoadShader(ps_memo, ps_last, s.ps, xenos::ShaderType::kPixel);
  profile::Mark(profile::kCapShaders);
  if (audit_left) {
    ++audit_draws;
    AuditShader(s.vs, prep->vs, "vertex");
    AuditShader(s.ps, prep->ps, "pixel");
  }
  if (!prep->vs) return;
  if (memcpy_emulation && EmulateGpuMemcpy(s, *prep->vs)) {
    prep->emulated = true;
    return;
  }
  if (coherency || audit_left) HashRegisterBlocks(s.regs, prep->regs_hash);
  upload_fence = tag;
  const bool indexed_ok = !s.indexed || s.index_address;
  // Straight into the batch: copies made before a failed range still go out (their pages
  // are marked valid already).
  // After a memexport draw this draw's copies are not recorded ahead of it (copy segments).
  const bool after_memexport = std::exchange(segment_after_memexport, false);
  preparing = true;
  segment_conflict = false;
  draw_reads.clear();
  prep_memexport_guest = memexport_readback ? memexport_guest : nullptr;
  prep->upload_ok = indexed_ok && RequestVertices(s, *prep->vs, *out) &&
                    RequestMemexport(s, *prep->vs, prep->ps, *out);
  prep_memexport_guest = nullptr;
  preparing = false;
  if (segment_conflict || after_memexport || segment_exact.size() >= kSegmentExactLimit) {
    NewSegment();
    prep->copy_segment = true;
  }
  for (const Read& read : draw_reads) SegmentAdd(read);
  if (audit_left) {
    for (const Read& read : draw_reads) {
      const AuditRange a = {read.begin, read.end - read.begin,
                            XXH3_64bits(membase + read.begin, read.end - read.begin)};
      if (!audit_seen.insert(AuditKey(a)).second) continue;
      if (audit_bytes + a.size > kAuditReadback) {
        ++audit_over;
        continue;
      }
      audit->push_back(a);
      ++audit_ranges;
      audit_bytes += a.size;
    }
  }
  if (coherency)
    for (const Read& read : draw_reads) coherency->segment_reads.push_back({read.begin, read.end});
  // Triangle fans: host indices from the guest's now (Draw reads them from here).
  if (prep->upload_ok && xenos::PrimitiveType(s.primitive) == xenos::PrimitiveType::kTriangleFan &&
      s.count >= 3) {
    const FanIndices fan = UploadFanIndices(s, tag);
    prep->fan_indices = fan.gpu;
    prep->fan_count = fan.count;
    prep->fan_wide = fan.wide;
  }
  // 32-bit strips with a reset the host would miss: from the guest's indices now, as fans.
  if (prep->upload_ok)
    prep->reset_checked = UploadReset32(s, tag, &prep->reset_indices);
  profile::Mark(profile::kCapVertices);
}

void DrawRenderer::Impl::ShaderSlots::Assign(const DxbcShader& s) {
  // The translator numbers bindless descriptors from 1 (it counts the new binding before
  // assigning its index), so the table needs max index + 1 entries, not texture + sampler
  // count: the last binding (often a fetch's signed SRV) was left out of the upload.
  uint32_t entries = 1;
  mask = 0;
  for (const auto& tb : s.GetTextureBindingsAfterTranslation()) {
    entries = std::max(entries, tb.bindless_descriptor_index + 1);
    mask |= 1u << (tb.fetch_constant & 31);
  }
  for (const auto& sb : s.GetSamplerBindingsAfterTranslation()) {
    entries = std::max(entries, sb.bindless_descriptor_index + 1);
    mask |= 1u << (sb.fetch_constant & 31);
  }
  shader = &s;
  count = uint32_t(std::popcount(mask));
  n = std::min(entries, 64u);
  last = nullptr;
}

void DrawRenderer::Impl::SyncListFrame() {
  if (list_frame == r.frame_index()) return;
  // A new frame's list: nothing is bound, and shared memory decayed to the common state when the
  // previous frame's lists completed. Every CBV is uploaded again: the upload memory holding older
  // frames' constants may have been recycled.
  list_frame = r.frame_index();
  ResetListState();
  shared_state = D3D12_RESOURCE_STATE_COMMON;
  memexport_indices_state = D3D12_RESOURCE_STATE_COMMON;
  for (CachedCbv* cb : Cbvs()) cb->Reset();
  // The motion vector pass reads the previous frame's constants where that frame uploaded them.
  constant_upload.set_keep_previous_frame(r.upscaler() != nullptr);
  motion_history.BeginFrame(list_frame);
  motion_ordinal = 0;
}

DxbcShader::Translation* DrawRenderer::Impl::Translated(DxbcShader& shader, uint64_t modification) {
  TranslationMemo& m = translation_memo[(reinterpret_cast<uintptr_t>(&shader) >> 6) & 255];
  if (m.shader == &shader && m.modification == modification) {
    ++diag.translation_hits;
    return m.translation;
  }
  DxbcShader::Translation* t = shaders.Translate(shader, modification);
  if (t) m = {&shader, modification, t};
  return t;
}

// GetCurrentStateDescription, host render targets.
PipelineKey DrawRenderer::Impl::BuildPipelineKey(
    const RegisterFile& regs, xenos::PrimitiveType prim, const ShaderModifications& mods,
    const DxbcShader::Translation* vst, const DxbcShader::Translation* pst, uint8_t strip_cut,
    bool rasterization, bool polygonal, reg::PA_SU_SC_MODE_CNTL sc,
    reg::RB_DEPTHCONTROL depth_control, uint32_t color_mask, const BoundTargets& targets) const {
  PipelineKey key;
  std::memset(&key, 0, sizeof(key));
  key.vs = vst;
  key.ps = pst;
  key.gs_key = GeometryShaderKeyFor(prim, mods.vertex, pst ? mods.pixel : 0);
  key.topology_type = uint8_t(TopologyTypeForPrimitive(prim));
  if (rex::gpu::Shader::IsHostVertexShaderTypeDomain(
          DxbcShaderTranslator::Modification(mods.vertex).vertex.host_vertex_shader_type)) {
    // Patches through the hull and domain shaders, no geometry shader.
    key.gs_key = 0;
    key.topology_type = uint8_t(D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH);
    key.tessellation = uint8_t(1 + uint32_t(regs.Get<reg::VGT_HOS_CNTL>().tess_mode));
  }
  key.strip_cut = strip_cut;
  key.samples = 1;
  if (!rasterization) {
    key.disable_raster = 1;
    key.cull = uint8_t(D3D12_CULL_MODE_NONE);
    key.depth_clip = 1;
  } else {
    bool cull_front = false, cull_back = false;
    key.cull = uint8_t(D3D12_CULL_MODE_NONE);
    if (polygonal) {
      key.front_ccw = sc.face == 0;
      cull_front = sc.cull_front != 0;
      cull_back = sc.cull_back != 0;
      if (cull_front)
        key.cull = uint8_t(D3D12_CULL_MODE_FRONT);
      else if (cull_back)
        key.cull = uint8_t(D3D12_CULL_MODE_BACK);
      if (!cull_front && sc.polymode_front_ptype != xenos::PolygonType::kTriangles)
        key.wireframe = 1;
      if (!cull_back && sc.polymode_back_ptype != xenos::PolygonType::kTriangles) key.wireframe = 1;
      if (sc.poly_mode != xenos::PolygonModeEnable::kDualMode) key.wireframe = 0;
    }
    float poly_offset, poly_offset_scale;
    GetPreferredFacePolygonOffset(regs, polygonal, poly_offset_scale, poly_offset);
    key.depth_bias = rex::gpu::draw_state::GetD3D10IntegerPolygonOffset(
        regs.Get<reg::RB_DEPTH_INFO>().depth_format, poly_offset);
    // The slope is per host pixel: scaled like Canary's for its draw resolution scale, by the
    // larger factor (more bias rather than Z fighting).
    key.slope_scaled_depth_bias = poly_offset_scale * xenos::kPolygonOffsetScaleSubpixelUnit *
                                  std::max(targets.scale.factor(0), targets.scale.factor(1));
    // Rectangle lists are not clipped at the Z planes: their depth is clamped (Xenia Edge
    // 62a3fc71, the lighting setup draws of 494707EE and 41560881).
    key.depth_clip = !regs.Get<reg::PA_CL_CLIP_CNTL>().clip_disable &&
                     prim != xenos::PrimitiveType::kRectangleList;
    if (targets.depth) {
      uint8_t func = uint8_t(xenos::CompareFunction::kAlways);
      if (depth_control.z_enable) {
        func = uint8_t(depth_control.zfunc);
        key.depth_write = depth_control.z_write_enable;
      }
      key.depth_func = uint8_t(D3D12_COMPARISON_FUNC_NEVER + func);
      key.depth_enable = func != uint8_t(xenos::CompareFunction::kAlways) || key.depth_write;
      if (depth_control.stencil_enable) {
        key.stencil_enable = 1;
        const bool bf = polygonal && depth_control.backface_enable;
        auto ref = regs.Get<reg::RB_STENCILREFMASK>(
            bf && cull_front ? XE_GPU_REG_RB_STENCILREFMASK_BF : XE_GPU_REG_RB_STENCILREFMASK);
        key.stencil_read_mask = uint8_t(ref.stencilmask);
        key.stencil_write_mask = uint8_t(ref.stencilwritemask);
        key.front[0] = uint8_t(D3D12_STENCIL_OP_KEEP + uint32_t(depth_control.stencilfail));
        key.front[1] = uint8_t(D3D12_STENCIL_OP_KEEP + uint32_t(depth_control.stencilzfail));
        key.front[2] = uint8_t(D3D12_STENCIL_OP_KEEP + uint32_t(depth_control.stencilzpass));
        key.front[3] = uint8_t(D3D12_COMPARISON_FUNC_NEVER + uint32_t(depth_control.stencilfunc));
        if (bf) {
          key.back[0] = uint8_t(D3D12_STENCIL_OP_KEEP + uint32_t(depth_control.stencilfail_bf));
          key.back[1] = uint8_t(D3D12_STENCIL_OP_KEEP + uint32_t(depth_control.stencilzfail_bf));
          key.back[2] = uint8_t(D3D12_STENCIL_OP_KEEP + uint32_t(depth_control.stencilzpass_bf));
          key.back[3] =
              uint8_t(D3D12_COMPARISON_FUNC_NEVER + uint32_t(depth_control.stencilfunc_bf));
        } else {
          std::memcpy(key.back, key.front, 4);
        }
      }
      if (key.depth_enable || key.stencil_enable) key.dsv = targets.depth->view_format;
    }
    for (uint32_t i = 0; i < 4; ++i) {
      if (!targets.color[i]) continue;
      key.num_rts = uint8_t(i + 1);
      key.rtv[i] = targets.color[i]->view_format;
      PipelineKey::Rt& rt = key.rt[i];
      rt.mask = uint8_t((color_mask >> (i * 4)) & 0xF);
      if (const RtBlend b = rt.mask ? GetRtBlend(regs, i) : RtBlend{}; b.Blends()) {
        rt.blend = 1;
        rt.src = uint8_t(b.src);
        rt.dst = uint8_t(b.dst);
        rt.op = uint8_t(b.op);
        rt.src_a = uint8_t(b.src_a);
        rt.dst_a = uint8_t(b.dst_a);
        rt.op_a = uint8_t(b.op_a);
      } else {
        rt.src = uint8_t(BlendFactor::kOne);
        rt.src_a = uint8_t(BlendFactor::kOne);
      }
    }
    if (key.num_rts || key.dsv != DXGI_FORMAT_UNKNOWN) key.samples = uint8_t(targets.samples);
  }
  if (debug_mask & kDebugNoDepth) {
    key.depth_enable = key.depth_write = key.stencil_enable = 0;
    key.dsv = DXGI_FORMAT_UNKNOWN;
    if (!key.num_rts) key.samples = 1;
  }
  if (debug_mask & kDebugNoStencil) key.stencil_enable = 0;
  if ((debug_mask & kDebugDepthAlways) && key.depth_enable)
    key.depth_func = uint8_t(D3D12_COMPARISON_FUNC_ALWAYS);
  if ((debug_mask & kDebugReadDepthAlways) && key.depth_enable && !key.depth_write)
    key.depth_func = uint8_t(D3D12_COMPARISON_FUNC_ALWAYS);
  if ((debug_mask & (kDebugNoStencil | kDebugDepthAlways)) && !key.depth_enable &&
      !key.stencil_enable) {
    key.dsv = DXGI_FORMAT_UNKNOWN;
    if (!key.num_rts) key.samples = 1;
  }
  if (debug_mask & kDebugNoCull) key.cull = uint8_t(D3D12_CULL_MODE_NONE);
  if (debug_mask & kDebugNoBlend)
    for (auto& rt : key.rt) rt.blend = 0;
  if (debug_mask & kDebugNoDepthBias) {
    key.depth_bias = 0;
    key.slope_scaled_depth_bias = 0;
  }
  // Blending into a gamma target: the console's render backend converts the destination from
  // its PWL gamma to linear, blends there and converts back. Through the target's sRGB view the
  // host does the same with the sRGB curve (close to the PWL one); blended in gamma space
  // instead, additive light and particles came out far too bright (Iron Brigade's purple glows
  // and fire haze, as with the Xenos plugin's RTV path; its ROV path blends in linear).
  if (REXCVAR_GET(rexnative_gamma_targets))
    for (uint32_t i = 0; i < key.num_rts; ++i)
      if (key.rt[i].blend && targets.color[i] && targets.color[i]->srgb_view.ptr &&
          regs.Get<reg::RB_COLOR_INFO>(kColorInfoRegs[i]).color_format ==
              xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA)
        key.rtv[i] = kGammaBlendFormat;
  return key;
}

void DrawRenderer::Impl::LogDraw(const DrawState& s, const RegisterFile& regs, uint32_t draw_index,
                                 uint32_t count, const DxbcShader& vs, const DxbcShader* ps,
                                 const ShaderModifications& mods, const PipelineKey& key,
                                 const ViewportInfo& vp, const Scissor& scissor) {
  std::fprintf(
      draw_log,
      "%u fn=%08X prim=%u n=%u idx=%u vs=%016llX:%llX ps=%016llX:%llX rt=%u:%d,%d dsv=%d "
      "z=%u/%u/%u st=%u cull=%u blend=%u:%u/%u/%u,%u/%u/%u mask=%X bc=%08X cc=%08X "
      "f=%.2f,%.2f,%.2f,%.2f samples=%u vp=%u,%u,%u,%u z=%.3f-%.3f sc=%u,%u,%u,%u "
      "tex=%zu ci=%08X si=%08X di=%08X su=%08X dc=%08X sr=%08X sb=%08X hz=%08X vz=%X "
      "po=%g/%g,%g/%g bias=%d/%g\n",
      draw_index, uint32_t(s.fn), s.primitive, count, uint32_t(s.indexed),
      (unsigned long long)vs.GetUcodeDataHash(), (unsigned long long)mods.vertex,
      ps ? (unsigned long long)ps->GetUcodeDataHash() : 0ull, (unsigned long long)mods.pixel,
      key.num_rts, int(key.rtv[0]), int(key.rtv[1]), int(key.dsv), key.depth_enable,
      key.depth_write, key.depth_func, key.stencil_enable, key.cull, key.rt[0].blend, key.rt[0].src,
      key.rt[0].dst, key.rt[0].op, key.rt[0].src_a, key.rt[0].dst_a, key.rt[0].op_a, key.rt[0].mask,
      regs[XE_GPU_REG_RB_BLENDCONTROL0], regs[XE_GPU_REG_RB_COLORCONTROL],
      regs.Get<float>(XE_GPU_REG_RB_BLEND_RED), regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN),
      regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE), regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA),
      key.samples, vp.xy_offset[0], vp.xy_offset[1], vp.xy_extent[0], vp.xy_extent[1], vp.z_min,
      vp.z_max, scissor.offset[0], scissor.offset[1], scissor.extent[0], scissor.extent[1],
      ps ? ps->GetTextureBindingsAfterTranslation().size() : size_t(0),
      regs[XE_GPU_REG_RB_COLOR_INFO], regs[XE_GPU_REG_RB_SURFACE_INFO],
      regs[XE_GPU_REG_RB_DEPTH_INFO], regs[XE_GPU_REG_PA_SU_SC_MODE_CNTL],
      regs[XE_GPU_REG_RB_DEPTHCONTROL], regs[XE_GPU_REG_RB_STENCILREFMASK],
      regs[XE_GPU_REG_RB_STENCILREFMASK_BF], regs[XE_GPU_REG_RB_HIZCONTROL],
      regs.Get<reg::PA_SC_VIZ_QUERY>().value,
      regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE),
      regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET),
      regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_SCALE),
      regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET), key.depth_bias,
      key.slope_scaled_depth_bias);
  // Where the draw's data comes from and the float constants each shader reads (hashed, then
  // in full).
  std::fprintf(draw_log, "  ia=%08X", s.indexed ? s.index_address : 0u);
  // A small draw's indices in full, as guest memory holds them (a box, a decal volume).
  if (membase && s.indexed && count && count <= 64) {
    const uint8_t* p = membase + s.index_address;
    const uint32_t bytes = s.index_32bit ? 4 : 2;
    std::fputs(" [", draw_log);
    for (uint32_t i = 0; i < count; ++i, p += bytes)
      std::fprintf(draw_log, i ? " %X" : "%X",
                   bytes == 4 ? uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | p[2] << 8 | p[3]
                              : uint32_t(p[0]) << 8 | p[1]);
    std::fputc(']', draw_log);
  }
  const Shader::ConstantRegisterMap& vmap = vs.GetConstantRegisterMap();
  for (uint32_t w = 0; w < 3; ++w)
    for (uint32_t bits = vmap.vertex_fetch_bitmap[w]; bits; bits &= bits - 1) {
      const uint32_t index = w * 32 + uint32_t(std::countr_zero(bits));
      const xenos::VertexFetch vf = regs.GetVertexFetch(index);
      std::fprintf(draw_log, " vf%u=%08X+%X", index, vf.address << 2, vf.size << 2);
      // Small buffers (a UI quad, a rectangle) in full, as guest memory holds them (big-endian
      // dwords, before the fetch's endian swap).
      if (membase && vf.size && vf.size <= (count <= 64 ? 64u : 16u)) {
        const uint8_t* p = membase + (vf.address << 2);
        std::fputs(" [", draw_log);
        for (uint32_t i = 0; i < vf.size; ++i, p += 4)
          std::fprintf(draw_log, i ? " %02X%02X%02X%02X" : "%02X%02X%02X%02X", p[0], p[1], p[2],
                       p[3]);
        std::fputc(']', draw_log);
      }
    }
  auto float_hash = [&](const Shader* shader, uint32_t base) {
    uint64_t h = 0;
    if (!shader) return h;
    const Shader::ConstantRegisterMap& map = shader->GetConstantRegisterMap();
    for (uint32_t w = 0; w < 4; ++w)
      for (uint64_t bits = map.float_bitmap[w]; bits; bits &= bits - 1)
        h = XXH3_64bits_withSeed(&regs[base + (w * 64 + uint32_t(std::countr_zero(bits))) * 4], 16,
                                 h);
    return h;
  };
  std::fprintf(draw_log, " cvs=%016llX cps=%016llX\n",
               (unsigned long long)float_hash(&vs, XE_GPU_REG_SHADER_CONSTANT_000_X),
               (unsigned long long)float_hash(ps, XE_GPU_REG_SHADER_CONSTANT_256_X));
  auto log_floats = [&](const char* name, const Shader& shader, uint32_t base) {
    std::fprintf(draw_log, "  %s", name);
    const Shader::ConstantRegisterMap& map = shader.GetConstantRegisterMap();
    for (uint32_t w = 0; w < 4; ++w)
      for (uint64_t bits = map.float_bitmap[w]; bits; bits &= bits - 1) {
        const uint32_t c = w * 64 + uint32_t(std::countr_zero(bits));
        const uint32_t r = base + c * 4;
        std::fprintf(draw_log, " %u=%g,%g,%g,%g", c, regs.Get<float>(r), regs.Get<float>(r + 1),
                     regs.Get<float>(r + 2), regs.Get<float>(r + 3));
      }
    std::fputc('\n', draw_log);
  };
  log_floats("vc", vs, XE_GPU_REG_SHADER_CONSTANT_000_X);
  if (ps) log_floats("pc", *ps, XE_GPU_REG_SHADER_CONSTANT_256_X);
}

ID3D12PipelineState* DrawRenderer::Impl::CoveragePipeline(const PipelineKey& key,
                                                          const DxbcShader::Translation& vs,
                                                          const DxbcShader::Translation* ps) {
  PipelineKey c = key;
  c.depth_enable = 1;
  c.depth_write = 0;
  c.depth_func = D3D12_COMPARISON_FUNC_ALWAYS;
  c.stencil_enable = 0;
  c.stencil_read_mask = c.stencil_write_mask = 0;
  std::memset(c.front, 0, sizeof(c.front));
  std::memset(c.back, 0, sizeof(c.back));
  for (PipelineKey::Rt& rt : c.rt) rt = PipelineKey::Rt{};
  const uint64_t hash = XXH3_64bits(&c, sizeof(c));
  Pipeline* const p = GetPipeline(hash, c, vs, ps, 0, /*background=*/true);
  return p->state.load(std::memory_order_acquire) == kReady ? p->pso.Get() : nullptr;
}

ID3D12PipelineState* DrawRenderer::Impl::SelectPipeline(
    const PipelineKey& key, const DxbcShader::Translation& vst, const DxbcShader::Translation* pst,
    DxbcShader*& vs, DxbcShader*& ps, DxbcShader* vs_generic, DxbcShader* ps_generic,
    uint64_t pixel_mod, uint64_t generic_pixel_mod, const ShaderDrawRegs& sdr,
    xenos::PrimitiveType prim, bool must_draw) {
  const uint64_t key_hash = XXH3_64bits(&key, sizeof(key));
  PsoMemo& pso_slot = pso_memo[key_hash & 1023];
  if (pso_slot.pso && pso_slot.hash == key_hash) {
    ++diag.pso_hits;
    return pso_slot.pso;
  }
  const uint32_t variant = (vs != vs_generic ? 1u : 0u) | (ps && ps != ps_generic ? 2u : 0u) |
                           (pst && pixel_mod != generic_pixel_mod ? 4u : 0u);
  const auto found = pipelines.find(key_hash);
  Pipeline* p = found != pipelines.end() ? found->second.get() : nullptr;
  // A new specialization (bool constants, texture signs) of shaders and state whose
  // unspecialized pipeline is ready compiles in the background while its draws use that
  // pipeline: the same image for a little more GPU time. A race keeps bringing new
  // combinations of known shaders for minutes, and each would otherwise hold a frame for its
  // compile. The first draw of the shaders and state waits for its specialization, which has
  // less code and compiles faster, and queues the unspecialized pipeline behind it.
  Pipeline* use = nullptr;
  DxbcShader* generic_ps = nullptr;
  if (variant && generic_pipelines &&
      (!p || (p->behind_generic && p->state.load(std::memory_order_acquire) == kCompiling))) {
    ShaderModifications gm =
        SelectModifications(shaders.translator(), *vs_generic, ps_generic, sdr);
    if (DxbcShaderTranslator::Modification(pixel_mod).pixel.motion_vectors && gm.pixel_shader_used)
      gm = WithMotionVectors(gm);
    DxbcShader* gps = gm.pixel_shader_used ? ps_generic : nullptr;
    // The draw's setup so far read the specialized pixel shader's depth output.
    if (gm.draw && !gps == !ps && (!gps || gps->IsDepthWritten() == ps->IsDepthWritten())) {
      DxbcShader::Translation* gvst = Translated(*vs_generic, gm.vertex);
      DxbcShader::Translation* gpst = gps ? Translated(*gps, gm.pixel) : nullptr;
      if (gvst && (!gps || gpst)) {
        PipelineKey gkey = key;
        gkey.vs = gvst;
        gkey.ps = gpst;
        gkey.gs_key = GeometryShaderKeyFor(prim, gm.vertex, gpst ? gm.pixel : 0);
        const uint64_t ghash = XXH3_64bits(&gkey, sizeof(gkey));
        const auto gf = pipelines.find(ghash);
        if (gf == pipelines.end()) {
          GetPipeline(ghash, gkey, *gvst, gpst, 0, /*background=*/true);
        } else if (gf->second->state.load(std::memory_order_acquire) == kReady) {
          use = gf->second.get();
          generic_ps = gps;
          if (!p) {
            p = GetPipeline(key_hash, key, vst, pst, variant, /*background=*/true);
            p->behind_generic = true;
          }
        }
      }
    }
  }
  // The key's own pipeline, made here at its first draw, is `p` too: otherwise the draw counted as
  // one on the generic pipeline below and bound the generic shaders, a null pixel shader (no
  // pixel constants, textures or descriptor indices) for a pipeline that runs the real one. A draw
  // that must not be skipped (memexport, an occlusion query, a narrow surface) drew with the
  // previous draw's constants: Forza Motorsport 4's 32x512 environment strips loop until a
  // counter stepped by a constant reaches another, and the GPU hung (a first run, no cache).
  if (!use) {
    if (!p) p = GetPipeline(key_hash, key, vst, pst, variant);
    use = p;
  }
  // The store's record of a prewarmed pipeline ages with its first use (the pso memo above and
  // the pipelines map's hits reach no GetPipeline), so it stays while the player plays it.
  if (use->store_entry != PipelineStore::kNoEntry) {
    store.TouchEntry(use->store_entry);
    use->store_entry = PipelineStore::kNoEntry;
  }
  uint8_t state = use->state.load(std::memory_order_acquire);
  if (state == kCompiling && must_draw) {
    // A draw that writes guest memory (memexport) is not skipped: what it writes would be
    // missing for good, not for a frame. Iron Brigade's level loading generates vertex and
    // texture data with such draws; skipped while their pipelines compiled (a first run, a
    // slower Steam Deck), meshes were left as zeros (huge stretched triangles).
    if (use->prewarm) PromotePipeline(use);
    WaitForPipeline(use);
    state = use->state.load(std::memory_order_acquire);
  }
  if (state == kCompiling) {
    if (use->prewarm) PromotePipeline(use);
    if (use->pending_frame != r.frame_index()) {
      use->pending_frame = r.frame_index();
      frame_pending.push_back(use);
    }
  }
  if (state != kReady) {
    if (state == kCompiling) {
      ++stats.pso_pending;
    } else {
      ++stats.failed;
    }
    return nullptr;
  }
  ID3D12PipelineState* const pso = use->pso.Get();
  if (use == p) {
    pso_slot = {key_hash, pso};
  } else {
    // Bindings and constants follow the shaders the pipeline was built from.
    vs = vs_generic;
    ps = generic_ps;
    ++stats.pso_generic;
  }
  return pso;
}

uint32_t DrawRenderer::Impl::BindTextures(const TextureBindContext& ctx, const DxbcShader& shader,
                                          uint32_t* indices) {
  const DrawState& s = ctx.s;
  const RegisterFile& regs = ctx.regs;
  TextureCache& texture_cache = ctx.texture_cache;
  const uint64_t frame_fence = ctx.frame_fence;
  uint8_t* const signs = ctx.signs;
  const auto& tex = shader.GetTextureBindingsAfterTranslation();
  const auto& smp = shader.GetSamplerBindingsAfterTranslation();
  ShaderSlots& ss = shader_slots[(reinterpret_cast<uintptr_t>(&shader) >> 6) & 511];
  if (ss.shader != &shader) ss.Assign(shader);
  const uint32_t n = ss.n;
  // The memo entry for (shader, the fetch constants it reads); null if not memoizable.
  BindMemo* bm = nullptr;
  const uint64_t epoch = texture_cache.change_epoch();
  // While the draw log records, every binding goes through Get so each one is logged.
  if (!draw_log && ss.count <= BindMemo::kMaxSlots && tex.size() <= BindMemo::kMaxBound) {
    auto same_fetch = [&](const BindMemo& e) {
      if (e.shader != &shader || e.lod_bias != ctx.lod_bias) return false;
      const uint32_t* stored = e.data;
      for (uint32_t m = ss.mask; m; m &= m - 1, stored += 6)
        if (std::memcmp(stored, s.fetch(uint32_t(std::countr_zero(m))), 24) != 0) return false;
      return true;
    };
    profile::Counter miss_kind = profile::kBindMissEmpty;
    bool found = false;
    if (ss.last && same_fetch(*ss.last)) {
      bm = ss.last;
      found = true;
      profile::Count(profile::kBindMru);
    } else {
      uint64_t h =
          (uint64_t(reinterpret_cast<uintptr_t>(&shader)) ^ ctx.lod_bias) * 0x9E3779B97F4A7C15ull;
      for (uint32_t m = ss.mask; m; m &= m - 1) {
        const uint32_t* f = s.fetch(uint32_t(std::countr_zero(m)));
        uint64_t a, b, c;
        std::memcpy(&a, f, 8);
        std::memcpy(&b, f + 2, 8);
        std::memcpy(&c, f + 4, 8);
        h = (h ^ a ^ std::rotl(b, 21) ^ std::rotl(c, 42)) * 0x9E3779B97F4A7C15ull;
      }
      BindMemo* set = &bind_memo[size_t(h >> (64 - kBindMemoSetBits)) << 1];
      for (uint32_t way = 0; way < 2 && !found; ++way) {
        if (same_fetch(set[way])) {
          bm = &set[way];
          found = true;
        } else if (set[way].shader == &shader) {
          miss_kind = profile::kBindMissFetch;
        }
      }
      // Not found: fill the least recently used way.
      if (!found) bm = set[0].used <= set[1].used ? &set[0] : &set[1];
      bm->used = ++bind_clock;
      ss.last = bm;
    }
    if (found) {
      bool same = true;
      if (bm->epoch != epoch) {
        for (uint32_t i = 0; i < bm->bound && same; ++i)
          same = texture_cache.Unchanged(bm->entry[i]);
        if (same) bm->epoch = epoch;
      }
      if (same) {
        if (bm->touched != frame_fence) {
          for (uint32_t i = 0; i < bm->bound; ++i) texture_cache.Touch(bm->entry[i], frame_fence);
          bm->touched = frame_fence;
        }
        const uint32_t* stored = bm->data + ss.count * 6;
        std::memcpy(indices, stored, n * sizeof(uint32_t));
        stored += n;
        for (uint32_t i = 0; i < bm->bound; ++i) signs[stored[i] & 0xFF] = uint8_t(stored[i] >> 8);
        stats.textures += bm->textures;
        ++stats.bind_memo_hits;
        profile::Count(profile::kBindHit);
        return n;
      }
      miss_kind = profile::kBindMissTexture;
    }
    profile::Count(miss_kind);
  }
  profile::Scope miss_scope(profile::kTexMiss);
  ++stats.bind_memo_misses;
  std::fill(indices, indices + n, 0u);
  uint32_t bound = 0, textures = 0, missing = 0, stale = 0;
  for (const auto& tb : tex) {
    ++textures;
    TextureBinding b;
    uint32_t index;
    const uint32_t* fetch = s.fetch(tb.fetch_constant);
    bool got;
    {
      profile::Scope get_scope(profile::kTexGet);
      got = texture_cache.Get(fetch, ctx.list, frame_fence, &b, ctx.captured) && b.resource;
    }
    if (draw_log)
      std::fprintf(draw_log,
                   "  tf%u %08X fmt=%u %ux%ux%u dim=%u tiled=%u mips=%u%s%s "
                   "fetch=%08X %08X %08X %08X %08X %08X\n",
                   tb.fetch_constant, b.key.base_page << 12, uint32_t(b.key.format), b.key.width,
                   b.key.height, b.key.depth_or_array_size, uint32_t(b.key.dimension),
                   uint32_t(b.key.tiled), b.key.mip_levels(), got ? "" : " missing",
                   got && b.aliased ? " alias" : "", fetch[0], fetch[1], fetch[2], fetch[3],
                   fetch[4], fetch[5]);
    if (got) {
      profile::Scope srv_scope(profile::kTexSrv);
      stale += b.stale;
      const uint32_t mapping = b.srv.Shader4ComponentMapping;
      const uint64_t sh =
          (uint64_t(reinterpret_cast<uintptr_t>(b.resource)) ^ (uint64_t(mapping) << 32) ^
           (uint64_t(tb.is_signed) << 3) ^ (uint64_t(tb.dimension) << 4)) *
          0x9E3779B97F4A7C15ull;
      SrvMemo& m = srv_memo[sh >> (64 - kSrvMemoBits)];
      if (m.resource == b.resource && m.mapping == mapping &&
          m.is_signed == uint8_t(tb.is_signed) && m.dimension == uint8_t(tb.dimension)) {
        index = m.index;
        profile::Count(profile::kSrvMemoHit);
      } else {
        index = TextureDescriptor(b, tb);
        m.resource = b.resource;
        m.mapping = mapping;
        m.is_signed = uint8_t(tb.is_signed);
        m.dimension = uint8_t(tb.dimension);
        m.index = index;
      }
      signs[tb.fetch_constant] = b.swizzled_signs;
      if (bm) {
        bm->entry[bound] = b.entry;
        bm->data[ss.count * 6 + n + bound] =
            uint32_t(uint8_t(tb.fetch_constant)) | uint32_t(b.swizzled_signs) << 8;
      }
      ++bound;
    } else {
      ++missing;
      index = NullView(tb.dimension);
    }
    if (tb.bindless_descriptor_index < 64) indices[tb.bindless_descriptor_index] = index;
  }
  for (const auto& sb : smp) {
    const uint32_t* fetch = s.fetch(sb.fetch_constant);
    const uint8_t filters[4] = {uint8_t(sb.mag_filter), uint8_t(sb.min_filter),
                                uint8_t(sb.mip_filter), uint8_t(sb.aniso_filter)};
    uint32_t sh = 0;
    for (int i = 0; i < 6; ++i) sh = (sh ^ fetch[i]) * 0x9E3779B1u;
    uint32_t fw;
    std::memcpy(&fw, filters, 4);
    sh = (sh ^ fw) * 0x9E3779B1u;
    sh = (sh ^ ctx.lod_bias) * 0x9E3779B1u;
    SamplerMemo& m = sampler_memo[sh >> (32 - kSamplerMemoBits)];
    uint32_t index;
    if (std::memcmp(m.filters, filters, 4) == 0 && m.lod_bias == ctx.lod_bias &&
        std::memcmp(m.fetch, fetch, sizeof(m.fetch)) == 0) {
      index = m.index;
    } else {
      index = SamplerDescriptor(GetSamplerKey(regs, sb, min_aniso, ctx.lod_bias));
      std::memcpy(m.filters, filters, 4);
      std::memcpy(m.fetch, fetch, sizeof(m.fetch));
      m.lod_bias = ctx.lod_bias;
      m.index = index;
    }
    if (sb.bindless_descriptor_index < 64) indices[sb.bindless_descriptor_index] = index;
  }
  stats.textures += textures;
  stats.textures_missing += missing;
  stats.textures_stale += stale;
  if (bm && !missing && !stale) {
    bm->shader = &shader;
    bm->lod_bias = ctx.lod_bias;
    bm->epoch = epoch;
    bm->touched = frame_fence;  // Get marked them
    uint32_t* stored = bm->data;
    for (uint32_t m = ss.mask; m; m &= m - 1, stored += 6)
      std::memcpy(stored, s.fetch(uint32_t(std::countr_zero(m))), 24);
    std::memcpy(stored, indices, n * sizeof(uint32_t));
    bm->bound = bound;
    bm->textures = textures;
  } else {
    if (bm) bm->shader = nullptr;
    profile::Count(profile::kBindNoMemo);
  }
  return n;
}

// UpdateSystemConstantValues, host render targets, no ROV.
namespace {

// The range of a color render target format, {low color, low alpha, high color, high alpha}, that
// the translator clamps the color to before blending (patches/0053) as the EDRAM does, from
// Xenia's RenderTargetCache::GetPSIColorFormatInfo. NaN bounds leave the color as it is. A 7e3
// target holds up to 31.875, and its R16G16B16A16_FLOAT host target more.
std::array<float, 4> ColorClamp(xenos::ColorRenderTargetFormat format) {
  using F = xenos::ColorRenderTargetFormat;
  switch (format) {
    case F::k_8_8_8_8:
    case F::k_8_8_8_8_GAMMA:
    case F::k_2_10_10_10:
    case F::k_2_10_10_10_AS_10_10_10_10:
      return {0.0f, 0.0f, 1.0f, 1.0f};
    case F::k_2_10_10_10_FLOAT:
    case F::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      return {0.0f, 0.0f, 31.875f, 1.0f};
    case F::k_16_16:
    case F::k_16_16_16_16:
      return {-32.0f, -32.0f, 32.0f, 32.0f};
    case F::k_16_16_FLOAT:
    case F::k_16_16_16_16_FLOAT:
      return {-65504.0f, -65504.0f, 65504.0f, 65504.0f};
    default:
      return {NAN, NAN, NAN, NAN};
  }
}

}  // namespace

// With --rexnative_upscaler_redraws: a draw into the scene's surface after its upscaled resolve
// (Upscaler::EnterPostScene) that tests the scene's depth without writing it, a redraw of the
// scene's geometry. Asura's Wrath lights its characters in such layers, additive, testing
// "greater or equal"; its hair is alpha-killed. Drawn without the scene's jitter and at other
// mips, the layers' strands missed the pixels whose depth the scene's strands left, failed
// there, and the hair kept unlit dots that moved with the jitter (shimmering).
static const Upscaler* PostSceneRedraw(const Upscaler* up, uint32_t rb_surface_info,
                                       bool z_enable, bool z_write) {
  return up && REXCVAR_GET(rexnative_upscaler_redraws) && up->upscaled_this_frame() &&
                 up->post_scene() && Upscaler::IsScene(rb_surface_info) && z_enable && !z_write
             ? up
             : nullptr;
}

void DrawRenderer::Impl::FillSystemConstants(const DrawState& s, const RegisterFile& regs,
                                             xenos::PrimitiveType prim, bool polygonal,
                                             xenos::Endian index_endian, const ViewportInfo& vp,
                                             uint32_t used_textures, const uint8_t* signs,
                                             const BoundTargets& targets, const PipelineKey& key,
                                             DxbcShaderTranslator::SystemConstants& sys) {
  std::memset(&sys, 0, sizeof(sys));
  auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
  auto clip = regs.Get<reg::PA_CL_CLIP_CNTL>();
  auto colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  auto surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  uint32_t flags = 0;
  if (vte.vtx_xy_fmt) flags |= DxbcShaderTranslator::kSysFlagXYDividedByW;
  if (vte.vtx_z_fmt) flags |= DxbcShaderTranslator::kSysFlagZDividedByW;
  if (vte.vtx_w0_fmt) flags |= DxbcShaderTranslator::kSysFlagWNotReciprocal;
  if (polygonal) flags |= DxbcShaderTranslator::kSysFlagPrimitivePolygonal;
  if (rex::gpu::draw_state::IsPrimitiveLine(false, prim))
    flags |= DxbcShaderTranslator::kSysFlagPrimitiveLine;
  // No kSysFlagDepthFloat24: without float24 conversion in the shader, its only effect is to
  // scale oDepth into the plugin's host 0...0.5 float24 range, while viewports, clears and
  // resolves here keep D24FS8 in 0...1 (HostViewportInfo). Setting it halves the depth that
  // depth-restoring passes write.
  const xenos::CompareFunction alpha_func =
      colorcontrol.alpha_test_enable && !(debug_mask & kDebugNoAlphaTest)
          ? colorcontrol.alpha_func
          : xenos::CompareFunction::kAlways;
  flags |= uint32_t(alpha_func) << DxbcShaderTranslator::kSysFlagAlphaPassIfLessShift;
  // Gamma render targets are R8G8B8A8 here (render_targets.cpp). Without blending the pixel
  // shader converts its color to the guest's PWL gamma before the write, the bytes the EDRAM
  // would hold (Iron Brigade's Scaleform draws its intro video into one: without this, half as
  // bright as on the console). A draw that blends goes through the target's sRGB view instead
  // (BuildPipelineKey, kGammaBlendFormat), so the blender works in linear color. Its color is
  // then the PWL value decoded with the sRGB curve (SDK patch 0043, kGammaSrgbViewFlag), and
  // the view's encode stores the PWL value itself: linear color written as it is came out as the
  // sRGB curve's value, which near black is about three times the PWL one (Iron Brigade's title
  // screen had grey blacks next to the Xenos plugin's). Without the patch: linear color.
  if (REXCVAR_GET(rexnative_gamma_targets))
    for (uint32_t i = 0; i < 4; ++i)
      if (targets.color[i] &&
          regs.Get<reg::RB_COLOR_INFO>(kColorInfoRegs[i]).color_format ==
              xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
        if (key.rtv[i] != kGammaBlendFormat)
          flags |= DxbcShaderTranslator::kSysFlagConvertColor0ToGamma << i;
        else if (kGammaSrgbViewFlag && REXCVAR_GET(rexnative_gamma_blend_pwl))
          flags |= (DxbcShaderTranslator::kSysFlagConvertColor0ToGamma | kGammaSrgbViewFlag) << i;
      }
  sys.flags = flags;
  sys.tessellation_factor_range_min = regs.Get<float>(XE_GPU_REG_VGT_HOS_MIN_TESS_LEVEL) + 1.0f;
  sys.tessellation_factor_range_max = regs.Get<float>(XE_GPU_REG_VGT_HOS_MAX_TESS_LEVEL) + 1.0f;
  sys.vertex_index_endian = index_endian;
  sys.vertex_index_offset = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  sys.vertex_index_min = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;
  sys.vertex_index_max = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;
  if (!clip.clip_disable) {
    float* ucp = sys.user_clip_planes[0];
    uint32_t remaining = clip.ucp_ena;
    while (remaining) {
      uint32_t i = uint32_t(std::countr_zero(remaining));
      remaining &= remaining - 1;
      std::memcpy(ucp, &regs[XE_GPU_REG_PA_CL_UCP_0_X + i * 4], 4 * sizeof(float));
      ucp += 4;
    }
  }
  for (uint32_t i = 0; i < 3; ++i) {
    sys.ndc_scale[i] = vp.ndc_scale[i];
    sys.ndc_offset[i] = vp.ndc_offset[i];
  }
  // The upscaler's scene, not the rear-view mirror in a corner of its surface.
  const Upscaler* const scene_upscaler =
      r.upscaler() && !r.upscaler()->post_scene() && Upscaler::IsScene(surface_info.value) &&
              Upscaler::IsSceneWidth(int32_t(vp.xy_offset[0]),
                                     int32_t(vp.xy_offset[0] + vp.xy_extent[0]))
          ? r.upscaler()
          : nullptr;
  // The upscaler's jitter in render pixels, a translation in host clip space as FSR's docs
  // apply it to the projection (NDC y up, pixels down).
  if (scene_upscaler && !(debug_mask & kDebugNoJitter)) {
    const float w = float(std::max(vp.xy_extent[0], 1u)) * targets.scale.factor(0);
    const float h = float(std::max(vp.xy_extent[1], 1u)) * targets.scale.factor(1);
    sys.ndc_offset[0] += 2.0f * scene_upscaler->jitter_x() / w;
    sys.ndc_offset[1] -= 2.0f * scene_upscaler->jitter_y() / h;
  } else if (const Upscaler* redraw = PostSceneRedraw(r.upscaler(), surface_info.value,
                                                      key.depth_enable, key.depth_write);
             redraw && !(debug_mask & kDebugNoJitter)) {
    // The same shift in clip space as the scene's draws took at the render size.
    const RenderScale render = redraw->scale();
    const float w = float(std::max(vp.xy_extent[0], 1u)) * render.factor(0);
    const float h = float(std::max(vp.xy_extent[1], 1u)) * render.factor(1);
    sys.ndc_offset[0] += 2.0f * redraw->jitter_x() / w;
    sys.ndc_offset[1] -= 2.0f * redraw->jitter_y() / h;
  }
  if (prim == xenos::PrimitiveType::kPointList) {
    auto minmax = regs.Get<reg::PA_SU_POINT_MINMAX>();
    auto size = regs.Get<reg::PA_SU_POINT_SIZE>();
    sys.point_vertex_diameter_min = float(minmax.min_size) * (2.0f / 16.0f);
    sys.point_vertex_diameter_max = float(minmax.max_size) * (2.0f / 16.0f);
    sys.point_constant_diameter[0] = float(size.width) * (2.0f / 16.0f);
    sys.point_constant_diameter[1] = float(size.height) * (2.0f / 16.0f);
    sys.point_screen_diameter_to_ndc_radius[0] = 1.0f / float(std::max(vp.xy_extent[0], 1u));
    sys.point_screen_diameter_to_ndc_radius[1] = 1.0f / float(std::max(vp.xy_extent[1], 1u));
  }
  uint32_t remaining = used_textures;
  while (remaining) {
    uint32_t i = uint32_t(std::countr_zero(remaining));
    remaining &= remaining - 1;
    sys.texture_swizzled_signs[i >> 2] |= uint32_t(signs[i]) << ((i & 3) * 8);
    // What Xenos returns for the fetch (Q16 fractions, integer scales, biased widths: SDK patch
    // 0049, Xenia Canary's texture_integer_scale_bits).
#if REXNATIVE_SDK_0049
    xenos::TextureFetch fetch_constant;
    std::memcpy(&fetch_constant, s.fetch(i), sizeof(fetch_constant));
    sys.texture_integer_scale_bits[i] = TextureIntegerScaleBits(fetch_constant, signs[i]);
#endif
    if (profile::On()) {
      const uint32_t* f = s.fetch(i);
      const uint8_t sg = signs[i];
      ++diag.fetch_classes[sg == 0 ? 0 : sg == 0x3F ? 1 : sg == 0xFF ? 2 : sg == 0x55 ? 3 : 4];
      if ((f[3] >> 13) & 0x3F) ++diag.fetch_classes[5];
      if ((f[4] >> 12) & 0x3FF) ++diag.fetch_classes[6];
    }
  }
  // The host targets' (the scene's own with the upscaler or --rexnative_msaa). 8x takes 4x's:
  // the translator's alpha to coverage gives samples 4:7 the coverage of 0:3 (patches/0051).
  sys.sample_count_log2[0] = targets.samples >= 4 ? 1 : 0;
  sys.sample_count_log2[1] = targets.samples >= 2 ? 1 : 0;
  sys.alpha_test_reference = regs.Get<float>(XE_GPU_REG_RB_ALPHA_REF);
  if (colorcontrol.alpha_to_mask_enable) {
    const uint32_t offsets = colorcontrol.value >> 24;
    sys.alpha_to_mask =
        (scene_upscaler ? scene_upscaler->AlphaToMaskOffsets(offsets) : offsets) | (1 << 8);
  }
  for (uint32_t i = 0; i < 4; ++i) {
    auto ci = regs.Get<reg::RB_COLOR_INFO>(kColorInfoRegs[i]);
    int32_t bias = ci.color_exp_bias;
    // snorm16 render targets use the full -32...32 range (the plugin's default).
    if (ci.color_format == xenos::ColorRenderTargetFormat::k_16_16 ||
        ci.color_format == xenos::ColorRenderTargetFormat::k_16_16_16_16)
      bias -= 5;
    uint32_t bits = uint32_t(0x3F800000 + (bias << 23));
    std::memcpy(&sys.color_exp_bias[i], &bits, 4);
    const std::array<float, 4> clamp = ColorClamp(ci.color_format);
    std::memcpy(sys.edram_rt_clamp[i], clamp.data(), sizeof(sys.edram_rt_clamp[i]));
  }
}

void DrawRenderer::Impl::Draw(const DrawState& s, const DrawPrep* prep) {
  CommandStream* list = r.command_list();
  SyncListFrame();
  last_vs = last_ps = nullptr;
  last_index = ~0u;
  // A skipped draw counts in the stats and, with the draw log on, says why there (before the
  // index of the next draw it logs).
  auto skip = [&](const char* why) {
    ++stats.skipped;
    if (draw_log)
      std::fprintf(draw_log, "skip (before draw %u) %s fn=%08X prim=%u n=%u\n", frame_draws, why,
                   uint32_t(s.fn), uint32_t(s.primitive), s.count);
  };
  if (prep && prep->regs_hash[0]) {
    uint64_t now[5];
    HashRegisterBlocks(s.regs, now);
    if (std::memcmp(now, prep->regs_hash, sizeof(now))) {
      ++stats.reg_mismatches;
      REXNATIVE_LOG_FIRST(100, WARN,
                     "ReXNative coherency: frame {} draw {} registers differ from Prepare's in "
                     "blocks{}{}{}{}{}",
                     r.frame_index(), frame_draws, now[0] != prep->regs_hash[0] ? " state" : "",
                     now[1] != prep->regs_hash[1] ? " vs-float" : "",
                     now[2] != prep->regs_hash[2] ? " ps-float" : "",
                     now[3] != prep->regs_hash[3] ? " fetch" : "",
                     now[4] != prep->regs_hash[4] ? " bool-loop" : "");
    }
  }
  if (prep) {
    // The guest thread copied the ranges (and marked their pages valid): they go into shared
    // memory whether or not the draw is issued.
    if (prep->copy_count) {
      ++stats.copy_batches;
      TransitionShared(list, D3D12_RESOURCE_STATE_COPY_DEST);
      for (uint32_t i = 0; i < prep->copy_count; ++i) {
        const VertexCopy& c = prep->copies[i];
        list->CopyBufferRegion(shared.Get(), c.dst, c.src, c.src_offset, c.size);
      }
    }
    if (prep->audit_count) AuditDraw(list, *prep);
    if (prep->emulated) {
      skip("emulated memory copy");
      return;
    }
    if (!prep->upload_ok) {
      ++stats.failed;
      return;
    }
  }
  // Here, before shaders and render targets: a skipped draw leaves no trace on any target.
  if (debug_mask & (kDebugNoCommandBuffers | kDebugOnlyCommandBuffers)) [[unlikely]] {
    const bool replayed = s.fn == HookFn::kRunCommandBuffer;
    if ((debug_mask & kDebugNoCommandBuffers) ? replayed : !replayed) {
      ++stats.skipped;
      return;
    }
  }
  const RegisterFile& regs = *reinterpret_cast<const RegisterFile*>(s.regs);
  const xenos::PrimitiveType prim = xenos::PrimitiveType(s.primitive);
  // A visibility survey (the D3D's BeginConditionalSurvey: PA_SC_VIZ_QUERY enabled with
  // kill_pix_post_hi_z): the GPU only counts the pixels that pass the depth test for a later
  // conditional draw and kills them, before any colour or depth write. Command buffers drop
  // them in their replay (kDropViz); a hooked draw is one too. Forza Motorsport 4's career
  // menu car tests its four wheels with boxes whose pixel shader outputs magenta: drawn, they
  // were flat magenta areas that also wrote depth over the floor and shadow drawn after.
  if (const auto viz = regs.Get<reg::PA_SC_VIZ_QUERY>(); viz.viz_query_ena && viz.kill_pix_post_hi_z) {
    skip("visibility survey");
    return;
  }

  // Shaders.
  if (!s.vs.ucode || !s.vs.dwords) {
    skip("no vertex shader");
    return;
  }
  DxbcShader* vs = prep ? prep->vs : LoadShader(vs_memo, vs_last, s.vs, xenos::ShaderType::kVertex);
  DxbcShader* ps = prep ? prep->ps : LoadShader(ps_memo, ps_last, s.ps, xenos::ShaderType::kPixel);
  last_vs = vs;
  last_ps = ps;
  // A pixel shader given but not loaded is ucode that is not a shader (ShaderCache::Load): the
  // draw is skipped, not drawn without one (depth only).
  if (!vs || (!ps && s.ps.ucode && s.ps.dwords)) {
    ++stats.failed;
    return;
  }
  DxbcShader* const vs_generic = vs;
  DxbcShader* const ps_generic = ps;
  if (bool_specialize) {
    const uint32_t* bools = &regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031];
    vs = vs_bools.Get(vs, bools);
    ps = ps_bools.Get(ps, bools);
  }

  // SelectModifications reads only prim_type; the index count would defeat mods_memo.
  reg::VGT_DRAW_INITIATOR initiator;
  initiator.value = 0;
  initiator.prim_type = prim;

  ShaderDrawRegs sdr;
  sdr.sq_program_cntl = regs[XE_GPU_REG_SQ_PROGRAM_CNTL];
  sdr.sq_context_misc = regs[XE_GPU_REG_SQ_CONTEXT_MISC];
  sdr.sq_interpolator_cntl = regs[XE_GPU_REG_SQ_INTERPOLATOR_CNTL];
  sdr.pa_cl_clip_cntl = regs[XE_GPU_REG_PA_CL_CLIP_CNTL];
  sdr.vgt_draw_initiator = initiator.value;
  sdr.vgt_output_path_cntl = regs[XE_GPU_REG_VGT_OUTPUT_PATH_CNTL];
  sdr.pa_su_sc_mode_cntl = regs[XE_GPU_REG_PA_SU_SC_MODE_CNTL];
  sdr.rb_modecontrol = regs[XE_GPU_REG_RB_MODECONTROL];
  sdr.rb_surface_info = regs[XE_GPU_REG_RB_SURFACE_INFO];
  sdr.rb_colorcontrol = regs[XE_GPU_REG_RB_COLORCONTROL];
  sdr.rb_color_mask = regs[XE_GPU_REG_RB_COLOR_MASK];
  for (uint32_t i = 0; i < 4; ++i) sdr.rb_color_info[i] = regs[kColorInfoRegs[i]];
  sdr.rb_depth_info = regs[XE_GPU_REG_RB_DEPTH_INFO];
  sdr.rb_depthcontrol = regs[XE_GPU_REG_RB_DEPTHCONTROL];
  sdr.depth_float24 = depth_float24;
  if (mods_memo.vs == vs && mods_memo.ps == ps &&
      std::memcmp(&mods_memo.sdr, &sdr, sizeof(sdr)) == 0) {
    ++diag.mods_hits;
  } else {
    mods_memo.vs = vs;
    mods_memo.ps = ps;
    mods_memo.sdr = sdr;
    mods_memo.mods = SelectModifications(shaders.translator(), *vs, ps, sdr);
    mods_memo.ps_textures = 0;
    if (mods_memo.mods.pixel_shader_used)
      for (const auto& tb : ps->GetTextureBindings())
        mods_memo.ps_textures |= 1u << tb.fetch_constant;
  }
  ShaderModifications mods = mods_memo.mods;
  const reg::RB_DEPTHCONTROL depth_control = GetNormalizedDepthControl(regs);
  // The upscaler's scene: its opaque draws write their motion too. Those are the ones that write
  // depth, and the depth-tested ones that replace the color without writing depth: the sky, drawn
  // after the opaque geometry where it left the cleared depth (td-408 draw log), whose own motion
  // is the camera's turning.
  // A draw into the scene's surface after its upscaled resolve: the post-processing or the HUD,
  // at the output's size, neither jittered nor in the motion (Upscaler::EnterPostScene).
  if (Upscaler* up = r.upscaler(); up && Upscaler::IsScene(sdr.rb_surface_info)) {
    // The scene's pass goes on, its geometry where it writes depth (Upscaler::SceneResolveDue),
    // or with --rexnative_upscaler_depth_test where it tests it: Diablo III draws its hero into
    // the scene's surface, resolves it, and draws it into its menu with a pass that tests depth
    // only. Upscaling the hero's pass left it invisible (FSR) or black (DLSS).
    // A draw writing depth into two or more colour targets fills a G-buffer (Overlord II): the
    // lighting passes after it test depth without writing it, and they are the scene's colour,
    // so from then on depth-tested draws count as --rexnative_upscaler_depth_test makes them.
    // A draw testing depth for equal redraws the scene's own geometry over its depth (a
    // multipass renderer's later passes), and it counts as well: after the upscaled resolve it
    // would be drawn without the jitter the depth was drawn with, and an equal test passes almost
    // nowhere then. Halo CEA's classic graphics draw their surfaces' base maps in such a pass
    // after a resolve: upscaled before it, the floors and walls showed their lighting alone,
    // white, but for the one frame in eight whose jitter is nought.
    bool gbuffer = false;
    if (depth_control.z_enable && depth_control.z_write_enable && ps) {
      const uint32_t cm = GetNormalizedColorMask(regs, ps->GetWritesColorTargets());
      uint32_t targets = 0;
      for (uint32_t i = 0; i < 4; ++i) targets += ((cm >> (4 * i)) & 0xFu) != 0;
      gbuffer = targets >= 2;
    }
    const bool redraws = depth_control.zfunc == xenos::CompareFunction::kEqual;
    up->NoteSceneDraw(depth_control.z_enable &&
                          (depth_control.z_write_enable || redraws ||
                           REXCVAR_GET(rexnative_upscaler_depth_test) || up->deferred()),
                      gbuffer);
    // Which way up the scene is drawn, from its geometry's viewport (screen-space vertices,
    // without the scale, are upright).
    if (depth_control.z_enable && depth_control.z_write_enable) {
      const auto vte = regs.Get<reg::PA_CL_VTE_CNTL>();
      up->NoteSceneViewport(
          vte.vport_x_scale_ena ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XSCALE) : 1.0f,
          vte.vport_y_scale_ena ? regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YSCALE) : -1.0f);
    }
    if (up->upscaled_this_frame() && !up->post_scene())
      up->EnterPostScene(list, r.render_targets(), SurfaceRegsFromRegisters(s.regs));
    // FSR's reactive mask: the scene before its first blended draw that writes no depth, in a
    // deferred scene the first that does not read the G-buffer (its lights do).
    if (up->WantsOpaqueSnapshot() && ps && depth_control.z_enable &&
        !depth_control.z_write_enable && GetRtBlend(regs, 0).Blends() &&
        (GetNormalizedColorMask(regs, ps->GetWritesColorTargets()) & 0xFu)) {
      bool lighting = false;
      if (up->deferred()) {
        for (const auto& tb : ps->GetTextureBindings()) {
          TextureKey key;
          if (TextureKeyFromFetch(s.fetch(tb.fetch_constant), &key) &&
              up->ReadsGBuffer(key.base_page << 12)) {
            lighting = true;
            break;
          }
        }
      }
      if (!lighting) {
        up->SnapshotOpaque(list, r.render_targets(), SurfaceRegsFromRegisters(s.regs));
        ResetListState();  // the copy set its own heaps, root signature and pipeline
      }
    }
  }
  const Upscaler* const scene_upscaler =
      Upscaler::IsScene(sdr.rb_surface_info) && r.upscaler() && !r.upscaler()->post_scene()
          ? r.upscaler()
          : nullptr;
  const bool no_motion =
      (debug_mask & kDebugNoMotion) &&
      (debug_skip_from >= debug_skip_to ||
       (frame_draws >= debug_skip_from && frame_draws < debug_skip_to));
  // Not for a vertex shader that writes memory: the motion pass runs its ucode a second time,
  // memexport included, with the temporaries of the first pass freed (patch 0010 only asserts).
  // The vertex shader as a domain shader (tessellation, SelectModifications): those draws go
  // without motion vectors for now (the motion pass would need its own domain shader).
  const auto host_vs_type =
      DxbcShaderTranslator::Modification(mods.vertex).vertex.host_vertex_shader_type;
  const bool domain = rex::gpu::Shader::IsHostVertexShaderTypeDomain(host_vs_type);
  // Not for a pixel shader that writes depth itself: Overlord II restores the scene's depth
  // from a texture with a full-screen quad before lighting it, and that quad's motion (none)
  // wiped the G-buffer's over the whole screen, so FSR 3 got no motion at all and ghosted.
  const bool motion = scene_upscaler && !no_motion && !domain && mods.pixel_shader_used &&
                      !vs->GetMemExportEMWritten() && !(ps && ps->IsDepthWritten()) &&
                      depth_control.z_enable &&
                      (depth_control.z_write_enable ||
                       ((GetNormalizedColorMask(regs, ps->GetWritesColorTargets()) & 0xF) &&
                        !GetRtBlend(regs, 0).Blends()));
  if (motion) mods = WithMotionVectors(mods);
  // RT0 blended with MIN or MAX, SRC_ALPHA and ONE: the shader premultiplies by alpha, the source
  // factor D3D12's blender ignores for MIN and MAX and Xenos applies (Xenia canary 0676416).
  if (REXNATIVE_SDK_0049 && mods.pixel_shader_used && ps && (ps->GetWritesColorTargets() & 1)) {
#if REXNATIVE_SDK_0049
    const auto bc = regs.Get<reg::RB_BLENDCONTROL>(kBlendControlRegs[0]);
    const auto min_max = [](xenos::BlendOp op) {
      return op == xenos::BlendOp::kMin || op == xenos::BlendOp::kMax;
    };
    DxbcShaderTranslator::Modification pm(mods.pixel);
    pm.pixel.rt0_premult_rgb_src_alpha = min_max(bc.color_comb_fcn) &&
                                         bc.color_srcblend == xenos::BlendFactor::kSrcAlpha &&
                                         bc.color_destblend == xenos::BlendFactor::kOne;
    pm.pixel.rt0_premult_a_src_alpha = min_max(bc.alpha_comb_fcn) &&
                                       bc.alpha_srcblend == xenos::BlendFactor::kSrcAlpha &&
                                       bc.alpha_destblend == xenos::BlendFactor::kOne;
    mods.pixel = pm.value;
#endif
  }
  const uint64_t generic_pixel_mod = mods.pixel;
  mods.pixel = SpecializePixelTextures(mods.pixel, s.fetch(0), mods_memo.ps_textures,
                                       signed_is_unsigned_formats);

  if (!mods.draw) {
    skip("the shader modifications draw nothing");
    return;
  }
  if (!mods.pixel_shader_used) ps = nullptr;
  // Memexport: the shaders write guest memory, through shared memory as a UAV.
  const bool memexport = vs->GetMemExportEMWritten() || (ps && ps->GetMemExportEMWritten());
  if (memexport) {
    NoteMemexportDraw(regs, *vs, ps);
    if (!memexport_on) {
      REXNATIVE_WARN_ONCE("ReXNative draw: memexport draws skipped (--rexnative_memexport=false)");
      ++stats.unsupported;
      return;
    }
    if (!memexport_draw_logged) {
      memexport_draw_logged = true;
      REXLOG_INFO("ReXNative memexport: running memexport draws (first: vertex shader {:016X}{}), "
                  "readback {}",
                  vs->GetUcodeDataHash(),
                  ps && ps->GetMemExportEMWritten() ? ", exporting pixel shader" : "",
                  memexport_readback ? "on" : "off");
    }
  }
  const bool tess = xenos::IsMajorModeExplicit(initiator.major_mode, initiator.prim_type) &&
                    regs.Get<reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
                        xenos::VGTOutputPath::kTessellationEnable;
  const xenos::TessellationMode tess_mode = regs.Get<reg::VGT_HOS_CNTL>().tess_mode;
  if (tess) {
    // What the plugin tessellates (PrimitiveProcessor::Process): triangle and quad lists in the
    // discrete and continuous modes, triangle and quad patches in all three, the adaptive mode
    // with its edge factors as 32-bit floats in the index buffer.
    using T = rex::gpu::Shader::HostVertexShaderType;
    const bool patch = host_vs_type == T::kTriangleDomainPatchIndexed ||
                       host_vs_type == T::kQuadDomainPatchIndexed;
    const bool supported =
        domain && (tess_mode != xenos::TessellationMode::kAdaptive ||
                   (patch && s.indexed && s.index_32bit));
    if (!supported) {
      REXNATIVE_WARN_ONCE("ReXNative draw: tessellation of primitive {} in mode {} unsupported",
                          s.primitive, uint32_t(tess_mode));
      ++stats.unsupported;
      return;
    }
    REXNATIVE_LOG_FIRST(1, INFO,
                        "ReXNative draw: tessellated draws (first: primitive {}, mode {}, vertex "
                        "shader {:016X})",
                        s.primitive, uint32_t(tess_mode), vs->GetUcodeDataHash());
  }
  profile::Mark(profile::kShaders);
  const bool polygonal = rex::gpu::draw_state::IsPrimitivePolygonal(tess, prim);
  const bool rasterization = IsRasterizationPotentiallyDone(regs, polygonal);

  // Host primitive (the plugin's primitive processor on D3D12: points, rectangles and quads go
  // through a geometry shader, triangle fans through converted indices; patches of one control
  // point, or of the list's three or four, with the tessellator).
  D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
  if (tess) {
    const bool triangles = prim == xenos::PrimitiveType::kTriangleList ||
                           prim == xenos::PrimitiveType::kTrianglePatch;
    if (prim == xenos::PrimitiveType::kTriangleList)
      topology = D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST;
    else if (prim == xenos::PrimitiveType::kQuadList)
      topology = D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST;
    else if (tess_mode == xenos::TessellationMode::kAdaptive)
      topology = triangles ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
                           : D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST;
    else
      topology = D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
  } else switch (prim) {
    case xenos::PrimitiveType::kPointList:
      topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
      break;
    case xenos::PrimitiveType::kLineList:
      topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST;
      break;
    case xenos::PrimitiveType::kLineStrip:
      topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
      break;
    case xenos::PrimitiveType::kTriangleList:
    case xenos::PrimitiveType::kRectangleList:
      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      break;
    case xenos::PrimitiveType::kTriangleStrip:
      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
      break;
    case xenos::PrimitiveType::kQuadList:
      topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
      break;
    case xenos::PrimitiveType::kTriangleFan:
      // As a triangle list with host indices (v1, v2, v0), (v2, v3, v0)... like the plugin's
      // primitive processor; guest indices are copied raw (the VS still swaps them).
      topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      break;
    default:
      REXNATIVE_WARN_ONCE("ReXNative draw: primitive type {} unsupported", s.primitive);
      ++stats.unsupported;
      return;
  }
  uint32_t count = s.count;
  if (!count) {
    skip("no vertices");
    return;
  }

  // Index buffer (kGuestDMA) and primitive reset.
  xenos::Endian index_endian = xenos::Endian::kNone;
  uint8_t strip_cut = 0;
  if (s.indexed) {
    index_endian = xenos::Endian(s.index_endian);
    if (!s.index_32bit && index_endian != xenos::Endian::kNone &&
        index_endian != xenos::Endian::k8in16)
      index_endian =
          index_endian == xenos::Endian::k8in32 ? xenos::Endian::k8in16 : xenos::Endian::kNone;
    if (regs.Get<reg::PA_SU_SC_MODE_CNTL>().multi_prim_ib_ena &&
        (prim == xenos::PrimitiveType::kLineStrip ||
         prim == xenos::PrimitiveType::kTriangleStrip)) {
      uint32_t reset =
          xenos::GPUSwap(regs.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx, index_endian);
      if (!s.index_32bit) {
        if (reset <= 0xFFFF) {
          if (reset != 0xFFFF) {
            REXNATIVE_WARN_ONCE("ReXNative draw: primitive reset index {:X} unsupported", reset);
            ++stats.unsupported;
            return;
          }
          strip_cut = 1;
        }
      } else {
        // The host compares all 32 bits; the guest only the low 24. Where they would cut
        // apart (a reset marker other than 0xFFFFFFFF), the draw binds a copy (UploadReset32):
        // Forza Horizon's wheels and tyres, reset index 0x00FFFFFF, ran their strips on through
        // the marker, a vertex outside the mesh to the host: the rims drawn as solid discs
        // streaked with thin triangles, the tyres on jagged dark blocks.
        strip_cut = 2;
      }
    }
    if (!s.index_address) {
      ++stats.failed;
      return;
    }
  }

  // Render targets.
  const uint32_t color_mask = ps ? GetNormalizedColorMask(regs, ps->GetWritesColorTargets()) : 0;
  const bool depth_used = rasterization && (depth_control.z_enable || depth_control.stencil_enable);
  uint32_t rt_mask = 0;
  for (uint32_t i = 0; i < 4; ++i)
    if ((color_mask >> (4 * i)) & 0xF) rt_mask |= 1u << i;
  // A memexport draw writes memory without any target too (its vertex shader alone when
  // rasterization is off): it runs with none bound.
  if (!rt_mask && !depth_used && !memexport) {
    skip("no target to write or test");  // so an occlusion query does not count it
    return;
  }
  if constexpr (rexnative::game::kStreamOnly) {
    // Tiles side by side, drawn at once (RenderTargets::NoteTiledWidth): the window scissor,
    // moved by the window offset, inside the screen scissor.
    auto tl = regs.Get<reg::PA_SC_WINDOW_SCISSOR_TL>();
    int32_t right = int32_t(regs.Get<reg::PA_SC_WINDOW_SCISSOR_BR>().br_x);
    if (!tl.window_offset_disable)
      right += regs.Get<reg::PA_SC_WINDOW_OFFSET>().window_x_offset;
    right = std::min(right, int32_t(regs.Get<reg::PA_SC_SCREEN_SCISSOR_BR>().br_x));
    if (right > 0)
      r.render_targets().NoteTiledWidth(regs.Get<reg::RB_SURFACE_INFO>().surface_pitch,
                                        uint32_t(right));
  }
  Scissor scissor;
  HostScissor(regs, scissor,
              r.render_targets().WidthFor(regs.Get<reg::RB_SURFACE_INFO>().surface_pitch));
  ViewportInfo vp;
  HostViewportInfo(regs, ps && ps->IsDepthWritten(), vp);
  const uint32_t height = std::clamp(scissor.offset[1] + scissor.extent[1], 1u, 2048u);
  profile::Mark(profile::kSetup);
  BoundTargets targets;
  if ((rt_mask || depth_used) &&
      !r.render_targets().Bind(list, SurfaceRegsFromRegisters(s.regs), rt_mask, depth_used, height,
                               &targets)) {
    REXNATIVE_WARN_ONCE("ReXNative draw: RenderTargets::Bind failed (surface {:08X})",
                   regs[XE_GPU_REG_RB_SURFACE_INFO]);
    ++stats.failed;
    return;
  }
  if (targets.list_state_lost) ResetListState();
  // A 3D draw into a colour surface, for the scene's detection (scene.h).
  if (rt_mask && depth_control.z_enable) SceneNoteDraw(regs[XE_GPU_REG_RB_SURFACE_INFO]);
  profile::Mark(profile::kRtBind);

  // Translations.
  DxbcShader::Translation* vst = Translated(*vs, mods.vertex);
  DxbcShader::Translation* pst = ps ? Translated(*ps, mods.pixel) : nullptr;
  if (!vst || (ps && !pst)) {
    REXNATIVE_WARN_ONCE("ReXNative draw: shader translation failed");
    ++stats.failed;
    return;
  }
  profile::Mark(profile::kTranslate);

  const auto sc = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  PipelineKey key = BuildPipelineKey(regs, prim, mods, vst, pst, strip_cut, rasterization,
                                     polygonal, sc, depth_control, color_mask, targets);
  // A draw after the upscaled resolve that tests the scene's depth without writing it (copied
  // over by Upscaler::EnterPostScene): the scene drew it with the upscaler's sub-pixel jitter
  // (and at the render size), this draw has neither, and on a slope the same surface lands on
  // either side of it. Asura's Wrath redraws its hero this way with "greater or equal", which
  // would fail on part of each slope. An offset of the slope over the largest error (half a render pixel on
  // each axis, twice that when the depth was upscaled) toward the test's passing side.
  if (const Upscaler* up = r.upscaler();
      up && up->upscaled_this_frame() && up->post_scene() && key.depth_enable &&
      !key.depth_write && Upscaler::IsScene(sdr.rb_surface_info)) {
    const auto func = D3D12_COMPARISON_FUNC(key.depth_func);
    const int toward =
        func == D3D12_COMPARISON_FUNC_GREATER || func == D3D12_COMPARISON_FUNC_GREATER_EQUAL ? 1
        : func == D3D12_COMPARISON_FUNC_LESS || func == D3D12_COMPARISON_FUNC_LESS_EQUAL ? -1
                                                                                        : 0;
    if (toward) {
      const RenderScale render = up->scale();
      const float ratio = std::max(targets.scale.factor(0) / render.factor(0),
                                   targets.scale.factor(1) / render.factor(1));
      key.slope_scaled_depth_bias += float(toward) * (ratio > 1.01f ? 2.0f * ratio : 1.0f);
      key.depth_bias += 2 * toward;
    }
  }
  const uint32_t draw_index = frame_draws++;
  last_index = draw_index;
  if (draw_index == test_skip_draw) [[unlikely]] {
    ++stats.test_skipped;
    return;
  }
  dbg::Event event(list, "d{} prim {} n {} vs {:016X} ps {:016X}{}", draw_index,
                   uint32_t(s.primitive), s.count, vs_generic->GetUcodeDataHash(),
                   ps_generic ? ps_generic->GetUcodeDataHash() : 0,
                   s.fn == HookFn::kRunCommandBuffer ? " (command buffer)" : "");
  bool debug_skip = (debug_max_draws && draw_index >= debug_max_draws) ||
                    (!(debug_mask & kDebugNoMotion) && draw_index >= debug_skip_from &&
                     draw_index < debug_skip_to);
  uint32_t snap_now = 0;
  if (debug_hash_count) {
    const uint64_t vs_hash = vs->GetUcodeDataHash(), ps_hash = ps ? ps->GetUcodeDataHash() : 0;
    uint32_t listed = 0;
    for (uint32_t i = 0; i < debug_hash_count; ++i)
      if (debug_hashes[i] == vs_hash || (ps && debug_hashes[i] == ps_hash)) listed |= 1u << i;
    if (debug_mask & kDebugSnapshots)
      snap_now = listed & snap_pending;
    else
      debug_skip |= bool(listed) != bool(debug_mask & kDebugOnlyListed);
  } else if ((snap_pending >> 31) && draw_index == debug_skip_from) {
    snap_now = 1u << 31;
  }
  if (debug_skip) {
    ++stats.skipped;
    return;
  }
  if (draw_log) LogDraw(s, regs, draw_index, count, *vs, ps, mods, key, vp, scissor);
  // With dynamic depth bias the polygon offset is not part of the pipeline.
  const float depth_bias = float(key.depth_bias);
  const float slope_bias = key.slope_scaled_depth_bias;
  if (dynamic_depth_bias) {
    key.depth_bias = 0;
    key.slope_scaled_depth_bias = 0;
  }
  const DxbcShader* const vs_selected = vs;
  const DxbcShader* const ps_selected = ps;
  // Draws whose result is not drawn again next frame wait for their pipeline instead of being
  // skipped: memexport (guest memory), a draw an occlusion query counts (a skipped draw counts no
  // samples: a lens flare goes dark, an object is culled), and one to a surface at most two
  // EDRAM tiles wide, 160 pixels at 1x (data kept past the frame: a 1x1 eye adaptation history,
  // a lookup table), as Xenia Canary's IsAsyncPipelineWaitNeededForDraw (f9431eb).
  const auto surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  const uint32_t pitch_tiles =
      ((uint32_t(surface_info.surface_pitch)
        << (surface_info.msaa_samples >= xenos::MSAASamples::k4X ? 1 : 0)) +
       xenos::kEDRAMTileWidthSamples - 1) / xenos::kEDRAMTileWidthSamples;
  const bool must_draw = (memexport && memexport_on) ||
                         (r.occlusion() && r.occlusion()->counting()) ||
                         (surface_info.surface_pitch && pitch_tiles <= 2);
  ID3D12PipelineState* const pso =
      SelectPipeline(key, *vst, pst, vs, ps, vs_generic, ps_generic, mods.pixel,
                     generic_pixel_mod, sdr, prim, must_draw);
  if (draw_log)
    std::fprintf(draw_log, "  pso=%s\n",
                 !pso                ? "pending"
                 : vs != vs_selected ? "generic"
                                     : "ready");
  if (!pso) return;
  profile::Mark(profile::kPipeline);

  // Textures and samplers (bindless descriptor indices, b4).
  const uint32_t used_textures = vs->GetUsedTextureMaskAfterTranslation() |
                                 (ps ? ps->GetUsedTextureMaskAfterTranslation() : 0);
  // The texture cache loads textures from guest memory: what the batch's memexport draws wrote
  // goes there before a texture over it is bound.
  if ((!memexport_pending.empty() || memexport_inflight.active) && used_textures &&
      TexturesReadMemexport(regs, used_textures)) {
    FinishMemexportInFlight(true);
    FlushMemexport(kFlushTextures);
  }
  // A redraw of the scene's geometry after the upscaled resolve (PostSceneRedraw) samples its
  // textures at the mips the scene's draws sampled, so that an alpha kill leaves the same
  // pixels: AMD's bias at the render size, log2(render / output) - 1, is one level less at the
  // output's size, whatever the render size.
  uint32_t lod_bias = scene_upscaler ? scene_upscaler->mip_bias_quarters() : 0;
  if (!scene_upscaler && PostSceneRedraw(r.upscaler(), sdr.rb_surface_info,
                                         depth_control.z_enable, depth_control.z_write_enable))
    lod_bias = 4;
  uint32_t desc_vs[64], desc_ps[64];
  uint8_t signs[32] = {};
  const TextureBindContext bind = {s,
                                   regs,
                                   list,
                                   r.textures(),
                                   r.frame_fence(),
                                   prep ? prep->captured : TextureCache::kCapturedNow,
                                   signs,
                                   lod_bias};
  const uint32_t n_desc_vs = BindTextures(bind, *vs, desc_vs);
  const uint32_t n_desc_ps = ps ? BindTextures(bind, *ps, desc_ps) : 1;
  if (!ps) desc_ps[0] = 0;
  profile::Mark(profile::kTextures);

  DxbcShaderTranslator::SystemConstants sys;
  FillSystemConstants(s, regs, prim, polygonal, index_endian, vp, used_textures, signs, targets,
                      key, sys);
  // The shaders' exports, and their vertex fetches, go through the shared memory UAV.
  if (memexport) sys.flags |= DxbcShaderTranslator::kSysFlagSharedMemoryIsUAV;
  profile::Mark(profile::kSysConst);

  // Float constants packed by the shaders' maps (UpdateBindings), compared and staged in place.
  PackFloats(cb_float_vs, vs, s.regs, XE_GPU_REG_SHADER_CONSTANT_000_X);
  // The game's per-draw pixel constant hook (rex/graphics/draw_hook.h; From Dust's water flow
  // at 60 FPS, water_flow.cpp), as the Xenos backends call it: on a copy of the 256 constants.
  if (REXCVAR_GET(rexnative_trace_camera)) {
    // The first full-width draw per frame whose vertex shader reads c8, c11 and c28-c31.
    static uint64_t traced_frame = UINT64_MAX;
    const uint64_t* vb = vs->GetConstantRegisterMap().float_bitmap;
    const uint32_t* vr = s.regs + XE_GPU_REG_SHADER_CONSTANT_000_X;
    const float width =
        2.0f * std::abs(std::bit_cast<float>(s.regs[XE_GPU_REG_PA_CL_VPORT_XSCALE]));
    // Every distinct matrix of the frame (up to 4), by its last row.
    static float seen[4] = {};
    static int seen_count = 0;
    if (traced_frame != r.frame_index()) seen_count = 0;
    const float key = std::bit_cast<float>(vr[31 * 4 + 3]);
    bool known = false;
    for (int i = 0; i < seen_count; ++i) known |= seen[i] == key;
    if (!known && seen_count < 4 && width >= 1000.0f && (vb[0] >> 8 & 1) &&
        (vb[0] >> 11 & 1) && ((vb[0] >> 28) & 0xF) == 0xF) {
      seen[seen_count++] = key;
      traced_frame = r.frame_index();
      float m[16];
      for (int i = 0; i < 16; ++i) m[i] = std::bit_cast<float>(vr[28 * 4 + i]);
      REXLOG_INFO("camera {} {} {} {:.6f} {:.6f} {:.6f} {:.6f} {:.6f} {:.6f} {:.6f} {:.6f} {:.6f} {:.6f} "
                  "{:.6f} {:.6f} {:.6f} {:.6f} {:.6f} {:.6f}",
                  r.frame_index(), RexNativeGameWorldStepped() ? 1 : 0, seen_count, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9],
                  m[10], m[11], m[12], m[13], m[14], m[15]);
    }
  }
  bool hooked = false;
  if (ps) {
    if (const rex::graphics::PixelConstantHook hook = rex::graphics::GetPixelConstantHook()) {
      const uint64_t* used = ps->GetConstantRegisterMap().float_bitmap;
      if (hook(ps->GetUcodeDataHash(), used, nullptr)) {
        alignas(16) uint32_t constants[256 * 4];
        std::memcpy(constants, s.regs + XE_GPU_REG_SHADER_CONSTANT_256_X, sizeof(constants));
        if (hook(ps->GetUcodeDataHash(), used, constants)) {
          PackFloats(cb_float_ps, ps, constants, 0);
          hooked = true;
        }
      }
    }
  }
  if (!hooked && ps && !pixel_overrides.empty()) [[unlikely]] {
    const uint64_t hash = ps->GetUcodeDataHash();
    bool any = false;
    for (const PixelOverride& o : pixel_overrides) any |= o.hash == hash;
    if (any) {
      alignas(16) uint32_t constants[256 * 4];
      std::memcpy(constants, s.regs + XE_GPU_REG_SHADER_CONSTANT_256_X, sizeof(constants));
      for (const PixelOverride& o : pixel_overrides)
        if (o.hash == hash) constants[o.index] = o.bits;
      PackFloats(cb_float_ps, ps, constants, 0);
      hooked = true;
    }
  }
  if (!hooked) PackFloats(cb_float_ps, ps, s.regs, XE_GPU_REG_SHADER_CONSTANT_256_X);
  profile::Mark(profile::kPack);

  // Vertex data and indices into shared memory (made by Prepare with `prep`).
  const uint32_t index_bytes = count * (s.index_32bit ? 4u : 2u);
  const bool fan = prim == xenos::PrimitiveType::kTriangleFan;
  if (!prep) {
    upload_fence = r.frame_fence();
    if (!RequestVertices(s, *vs, copies) || !RequestMemexport(s, *vs, ps, copies)) {
      // The copies made before the failed range go out: their pages are marked valid already.
      FlushCopies(list);
      ++stats.failed;
      return;
    }
  }
  FlushCopies(list);
  // Memexport: the readback's snapshot of the destinations, the indices out of shared memory, and
  // shared memory as a UAV.
  D3D12_INDEX_BUFFER_VIEW memexport_ibv = {};
  if (memexport) {
    draw_memexport_ranges.clear();
    AppendMemExportRanges(regs, *vs, draw_memexport_ranges);
    if (ps) AppendMemExportRanges(regs, *ps, draw_memexport_ranges);
    if (memexport_readback) SnapshotMemexport(list, prep);
    if (s.indexed && !fan &&
        !CopyMemexportIndices(list, s.index_address, index_bytes, s.index_32bit, &memexport_ibv)) {
      ++stats.failed;
      return;
    }
    TransitionShared(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  }
  profile::Mark(profile::kVertices);

  // Fixed-function state, in the targets' host pixels. The pixel position PsParamGen gives
  // stays in host pixels: the scene's shader that reads it in the race (3F533EA17A8E6CFC, draw
  // logs of td-265) uses only its facing sign.
  const float sx = targets.scale.factor(0), sy = targets.scale.factor(1);
  D3D12_VIEWPORT viewport = {float(vp.xy_offset[0]) * sx,
                             float(vp.xy_offset[1]) * sy,
                             float(vp.xy_extent[0]) * sx,
                             float(vp.xy_extent[1]) * sy,
                             vp.z_min,
                             vp.z_max};
  const D3D12_RECT scissor_rect = targets.scale.Rect(
      {LONG(scissor.offset[0]), LONG(scissor.offset[1]),
       LONG(scissor.offset[0] + scissor.extent[0]), LONG(scissor.offset[1] + scissor.extent[1])});

  // Root state. A tessellated draw takes the root signature whose vertex constants the domain
  // shader sees; changing it leaves every root argument undefined, so all are bound again.
  ID3D12RootSignature* const draw_root_signature =
      domain ? root_signature_ds.Get() : root_signature.Get();
  if (draw_root_signature != bound_root_signature) {
    if (bound_root_signature) {
      for (CachedCbv* cb : Cbvs()) cb->bound = 0;
      bound_previous_float = bound_previous_fetch = 0;
    }
    bound_root_signature = draw_root_signature;
    list_dirty = true;
  }
  if (list_dirty) {
    ID3D12DescriptorHeap* heaps[] = {view_heap.Get(), sampler_heap.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(bound_root_signature);
    list->SetGraphicsRootDescriptorTable(kBindlessRoot_SharedMemory, view_gpu);
    list->SetGraphicsRootDescriptorTable(kBindlessRoot_SamplerHeap, sampler_gpu);
    D3D12_GPU_DESCRIPTOR_HANDLE table = view_gpu;
    table.ptr += uint64_t(kViewTableStart) * view_stride;
    list->SetGraphicsRootDescriptorTable(kBindlessRoot_ViewHeap, table);
    list_dirty = false;
  }
  static_assert(sizeof(sys) <= CachedCbv::kMaxSize);
  // The fetch constants as the guest wrote them: integer fetches are scaled in the shaders
  // (SystemConstants::texture_integer_scale_bits, SDK patch 0049).
  uint32_t fetch_constants[32 * 6];
  std::memcpy(fetch_constants, &regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], sizeof(fetch_constants));
#if !REXNATIVE_SDK_0049
  // A kit before 0049: the integer range folded into exp_adjust of the copy (integer_fetch.h).
  rex::graphics::AdjustIntegerTextureFetchConstants(fetch_constants,
                                                    &regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0]);
#endif
  bool ok =
      UploadCbv(cb_system, &sys, sizeof(sys), kBindlessRoot_SystemConstants, list) &&
      CommitCbv(cb_float_vs, kBindlessRoot_FloatConstantsVertex, list) &&
      CommitCbv(cb_float_ps, kBindlessRoot_FloatConstantsPixel, list) &&
      UploadCbv(cb_bool_loop, &regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031], (8 + 32) * 4,
                kBindlessRoot_BoolLoopConstants, list) &&
      UploadCbv(cb_fetch, fetch_constants, 32 * 6 * 4, kBindlessRoot_FetchConstants, list) &&
      UploadCbv(cb_desc_vs, desc_vs, n_desc_vs * 4, kBindlessRoot_DescriptorIndicesVertex, list) &&
      UploadCbv(cb_desc_ps, desc_ps, n_desc_ps * 4, kBindlessRoot_DescriptorIndicesPixel, list);
  if (!ok) {
    ++stats.failed;
    return;
  }
  if (motion)
    BindPreviousConstants(s, *vs_generic, vs, list, fetch_constants, sys.vertex_index_offset);
  profile::Mark(profile::kCbv);
  if (bound_pso != pso) {
    list->SetPipelineState(pso);
    bound_pso = pso;
    // SetPipelineState loads the pipeline's depth bias, dynamic or not (DirectX-Specs
    // VulkanOn12, "initial dynamic depth bias state"). These pipelines are keyed with zero bias.
    if (dynamic_depth_bias) bound_depth_bias = bound_slope_bias = 0.0f;
  }
  if (bound_topology != topology) {
    list->IASetPrimitiveTopology(topology);
    bound_topology = topology;
  }
  if (std::memcmp(&bound_viewport, &viewport, sizeof(viewport))) {
    list->RSSetViewports(1, &viewport);
    bound_viewport = viewport;
  }
  if (std::memcmp(&bound_scissor, &scissor_rect, sizeof(scissor_rect))) {
    list->RSSetScissorRects(1, &scissor_rect);
    bound_scissor = scissor_rect;
  }
  float blend[4] = {
      regs.Get<float>(XE_GPU_REG_RB_BLEND_RED), regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN),
      regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE), regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA)};
  {
    // D3D12's blend factor has no separate alpha for the colour factors: CONSTANT_ALPHA and its
    // inverse map to the four-component factor, right where the colour factors use only them,
    // with the factor's A in its RGB (Xenia Canary 4cc584f; MIN and MAX ignore factors).
    bool constant_color = false, constant_alpha = false;
    const uint32_t color_mask = regs[XE_GPU_REG_RB_COLOR_MASK];
    for (uint32_t i = 0; i < 4; ++i) {
      if (key.rtv[i] == DXGI_FORMAT_UNKNOWN || !((color_mask >> (i * 4)) & 0b0111)) continue;
      const auto bc = regs.Get<reg::RB_BLENDCONTROL>(kBlendControlRegs[i]);
      if (bc.color_comb_fcn == xenos::BlendOp::kMin || bc.color_comb_fcn == xenos::BlendOp::kMax)
        continue;
      for (const auto f : {uint32_t(bc.color_srcblend), uint32_t(bc.color_destblend)}) {
        constant_color |= f == 12 || f == 13;
        constant_alpha |= f == 14 || f == 15;
      }
    }
    if (constant_alpha && !constant_color) blend[0] = blend[1] = blend[2] = blend[3];
  }
  if (std::memcmp(bound_blend, blend, sizeof(blend))) {
    list->OMSetBlendFactor(blend);
    std::memcpy(bound_blend, blend, sizeof(blend));
  }
  {
    // Back faces take RB_STENCILREFMASK_BF's reference when the draw has its own for them.
    const bool two_sided = polygonal && depth_control.backface_enable;
    const uint32_t front = regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK).stencilref;
    const uint32_t back =
        two_sided ? regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK_BF).stencilref
                  : front;
    uint32_t ref = front, ref_back = back;
    if (!independent_stencil_ref) {
      // One for both: the faces drawn's (the back's when only they are).
      ref = ref_back = two_sided && sc.cull_front && !sc.cull_back ? back : front;
    }
    if (ref != bound_stencil_ref || ref_back != bound_stencil_ref_back) {
      if (ref == ref_back)
        list->OMSetStencilRef(ref);
      else
        list->OMSetFrontAndBackStencilRef(ref, ref_back);
      bound_stencil_ref = ref;
      bound_stencil_ref_back = ref_back;
    }
  }
  if (dynamic_depth_bias && (depth_bias != bound_depth_bias || slope_bias != bound_slope_bias)) {
    list->RSSetDepthBias(depth_bias, 0.0f, slope_bias);
    bound_depth_bias = depth_bias;
    bound_slope_bias = slope_bias;
  }
  // Render targets: only the ones the pipeline declares (the guest's, null ones up to the motion
  // vectors with them), the DSV only when it is used.
  D3D12_CPU_DESCRIPTOR_HANDLE rtv[DxbcShaderTranslator::kMotionVectorRenderTarget + 1] = {};
  uint32_t rt_count = key.num_rts;
  if (motion) {
    rt_count = DxbcShaderTranslator::kMotionVectorRenderTarget + 1;
    for (uint32_t i = 0; i < DxbcShaderTranslator::kMotionVectorRenderTarget; ++i)
      rtv[i] = i < key.num_rts && key.rtv[i] == kGammaBlendFormat ? targets.color[i]->srgb_view
                                                                  : targets.rtv[i];
    rtv[DxbcShaderTranslator::kMotionVectorRenderTarget] = r.upscaler()->MotionTarget(list);
  } else {
    for (uint32_t i = 0; i < key.num_rts; ++i)
      rtv[i] = key.rtv[i] == kGammaBlendFormat ? targets.color[i]->srgb_view : targets.rtv[i];
  }
  D3D12_CPU_DESCRIPTOR_HANDLE dsv = {};
  if (key.dsv != DXGI_FORMAT_UNKNOWN) dsv = targets.dsv;
  if (bound_rt_count != rt_count || std::memcmp(bound_rtv, rtv, sizeof(rtv)) ||
      bound_dsv.ptr != dsv.ptr) {
    list->OMSetRenderTargets(rt_count, rt_count ? rtv : nullptr, FALSE, dsv.ptr ? &dsv : nullptr);
    std::memcpy(bound_rtv, rtv, sizeof(rtv));
    bound_dsv = dsv;
    bound_rt_count = rt_count;
  }

  uint32_t draw_count = count, first_index = 0;
  bool draw_indexed = true;
  if (fan) {
    if (count < 3) {
      ++stats.skipped;
      return;
    }
    const FanIndices f = prep ? FanIndices{prep->fan_indices, prep->fan_count, prep->fan_wide}
                              : UploadFanIndices(s, r.frame_fence());
    if (!f.count) {
      ++stats.failed;
      return;
    }
    D3D12_INDEX_BUFFER_VIEW ibv;
    ibv.BufferLocation = f.gpu;
    ibv.SizeInBytes = f.count * (f.wide ? 4 : 2);
    ibv.Format = f.wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    list->IASetIndexBuffer(&ibv);
    bound_ibv = ibv;
    draw_count = f.count;
  } else if (s.indexed && memexport) {
    list->IASetIndexBuffer(&memexport_ibv);
    bound_ibv = memexport_ibv;
  } else if (D3D12_GPU_VIRTUAL_ADDRESS reset_copy = 0;
             strip_cut == 2 &&
             (prep && prep->reset_checked ? (reset_copy = prep->reset_indices) != 0
                                          : (UploadReset32(s, r.frame_fence(), &reset_copy) &&
                                             reset_copy != 0))) {
    D3D12_INDEX_BUFFER_VIEW ibv;
    ibv.BufferLocation = reset_copy;
    ibv.SizeInBytes = count * 4;
    ibv.Format = DXGI_FORMAT_R32_UINT;
    list->IASetIndexBuffer(&ibv);
    bound_ibv = ibv;
  } else if (s.indexed) {
    // The whole shared memory buffer is the index buffer and the draw starts at the guest
    // address, so consecutive draws only rebind it when the index format changes.
    const uint32_t index_size = s.index_32bit ? 4u : 2u;
    const bool aligned = (s.index_address & (index_size - 1)) == 0;
    D3D12_INDEX_BUFFER_VIEW ibv;
    ibv.BufferLocation = aligned ? shared_gpu : shared_gpu + s.index_address;
    ibv.SizeInBytes = aligned ? kSharedMemorySize : index_bytes;
    ibv.Format = s.index_32bit ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    if (std::memcmp(&bound_ibv, &ibv, sizeof(ibv))) {
      list->IASetIndexBuffer(&ibv);
      bound_ibv = ibv;
    }
    first_index = aligned ? s.index_address / index_size : 0;
  } else {
    draw_indexed = false;
  }
  // A memexport draw that rewrites its own vertex buffer (MemexportChunk): in chunks, in order.
  const uint32_t chunk = memexport && !draw_indexed ? MemexportChunk(regs, *vs, draw_count) : 0;
  auto issue = [&] {
    if (draw_indexed) {
      list->DrawIndexedInstanced(draw_count, 1, first_index, 0, 0);
    } else if (chunk) {
      const uint32_t chunks = (draw_count + chunk - 1) / chunk;
      D3D12_RESOURCE_BARRIER b = {};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      b.UAV.pResource = shared.Get();
      for (uint32_t k = 0; k < chunks; ++k) {
        const uint32_t first = k * chunk;
        if (k) list->ResourceBarrier(1, &b);
        list->DrawInstanced(std::min(chunk, draw_count - first), 1, first, 0);
      }
    } else {
      list->DrawInstanced(draw_count, 1, 0, 0);
    }
  };
  OcclusionQueries* const occlusion = r.occlusion();
  const uint32_t pair =
      occlusion && occlusion->counting() && (rt_mask || depth_used) ? occlusion->Acquire()
                                                                    : OcclusionQueries::kNoPair;
  if (pair == OcclusionQueries::kNoPair) {
    issue();
  } else {
    occlusion->BeginPass(list, pair);
    issue();
    occlusion->EndPass(list, pair);
    // Without a depth target nothing is tested, and every sample passes. A generic pipeline's
    // shaders differ from the key's, which the bindings were made for, and a coverage pipeline
    // still compiling leaves the pair uncounted rather than reported fully visible.
    ID3D12PipelineState* cover = nullptr;
    auto coverage = OcclusionQueries::Coverage::kUnknown;
    if (key.dsv == DXGI_FORMAT_UNKNOWN) {
      coverage = OcclusionQueries::Coverage::kPasses;
    } else if (vs == vs_selected && ps == ps_selected) {
      cover = CoveragePipeline(key, *vst, pst);
      if (cover) coverage = OcclusionQueries::Coverage::kCounted;
    }
    occlusion->BeginCoverage(list, pair);
    if (cover) {
      list->SetPipelineState(cover);
      bound_pso = cover;
      if (dynamic_depth_bias) bound_depth_bias = bound_slope_bias = 0.0f;
      issue();
    }
    const RenderTarget* const t = targets.depth ? targets.depth : targets.color[0];
    const float guest_per_host =
        t ? float(t->edram_samples) /
                (float(t->samples) * targets.scale.factor(0) * targets.scale.factor(1))
          : 1.0f;
    occlusion->EndCoverage(list, pair, coverage, guest_per_host);
    if (draw_log) std::fprintf(draw_log, "  occ pair=%u cov=%u\n", pair, uint32_t(coverage));
  }
  if (memexport) {
    // The next memexport draw sees this one's writes (leaving the UAV state orders the rest).
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = shared.Get();
    list->ResourceBarrier(1, &b);
    ++mx.draws;
  }
  ++stats.draws;
  ++diag.draws;
  if (snap_now) {
    snap_pending &= ~snap_now;
    SnapshotTargets(list, targets, draw_index);
  }
  profile::Mark(profile::kRecord);
}

void DrawRenderer::Impl::SnapshotTargets(CommandStream* list, const BoundTargets& targets,
                                         uint32_t draw_index) {
  const std::string stem =
      (std::filesystem::path(REXCVAR_GET(rexnative_capture_dir)) / "snap-f").string() +
      std::to_string(r.frame_index()) + "-d" + std::to_string(draw_index);
  for (uint32_t i = 0; i < targets.color_count; ++i)
    Snapshot(list, targets.color[i], stem + "-c" + std::to_string(i));
  Snapshot(list, targets.depth, stem + "-depth");
  snap_fence = r.frame_fence();
  REXLOG_INFO("ReXNative draw: snapshot of draw {} ({} targets) to {}-*", draw_index,
              snaps.size(), stem);
  ResetListState();  // the barriers moved the targets out of their bound states
}

void DrawRenderer::Impl::Snapshot(CommandStream* list, RenderTarget* rt, const std::string& stem) {
  if (!rt) return;
  D3D12_RESOURCE_DESC desc = rt->resource->GetDesc();
  Snap s;
  s.stem = stem;
  ID3D12Resource* source = rt->resource.Get();
  const D3D12_RESOURCE_STATES state = rt->state;
  if (rt->samples != 1) {
    // A multisampled color target: its resolve (the samples' mean), into a texture of its own.
    // Depth has none.
    if (rt->depth) {
      REXNATIVE_LOG_FIRST(4, INFO, "ReXNative draw: no snapshot of a {}x depth target (base {})",
                          rt->samples, rt->edram_base);
      return;
    }
    desc.SampleDesc.Count = 1;
    desc.Format = rt->view_format;
    desc.Alignment = 0;  // the multisampled target's is 4 MB
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (Failed(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr,
                                               IID_PPV_ARGS(&s.resolved)),
               "snapshot resolve texture"))
      return;
    RenderTargets::Transition(list, rt, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    list->Call([dst = s.resolved.Get(), src = source, format = rt->view_format](
                   ID3D12GraphicsCommandList* l) { l->ResolveSubresource(dst, 0, src, 0, format); });
    const D3D12_RESOURCE_BARRIER b = TransitionBarrier(
        s.resolved.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &b);
    source = s.resolved.Get();
  }
  uint64_t total = 0;
  // Subresource 0: the color target, or a depth target's depth plane.
  device->GetCopyableFootprints(&desc, 0, 1, 0, &s.layout, &s.rows, &s.row_bytes, &total);
  if (!CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST,
                    "snapshot readback", &s.readback))
    return;
  if (source == rt->resource.Get())
    RenderTargets::Transition(list, rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
  src.pResource = source;
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  dst.pResource = s.readback.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = s.layout;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  RenderTargets::Transition(list, rt, state);
  snaps.push_back(std::move(s));
}

void DrawRenderer::Impl::WriteSnapshots(uint64_t completed_fence) {
  if (snaps.empty() || completed_fence < snap_fence) return;
  for (Snap& s : snaps) {
    void* data = nullptr;
    const D3D12_RANGE range = {0, size_t(s.layout.Footprint.RowPitch) * s.rows};
    if (FAILED(s.readback->Map(0, &range, &data))) continue;
    if (std::FILE* f = std::fopen((s.stem + ".bin").c_str(), "wb")) {
      for (uint32_t y = 0; y < s.rows; ++y)
        std::fwrite(static_cast<const uint8_t*>(data) + size_t(y) * s.layout.Footprint.RowPitch, 1,
                    size_t(s.row_bytes), f);
      std::fclose(f);
    }
    const D3D12_RANGE none = {0, 0};
    s.readback->Unmap(0, &none);
    if (std::FILE* f = std::fopen((s.stem + ".txt").c_str(), "w")) {
      std::fprintf(f, "%u %u %llu %u\n", s.layout.Footprint.Width, s.rows,
                   (unsigned long long)s.row_bytes, uint32_t(s.layout.Footprint.Format));
      std::fclose(f);
    }
  }
  REXLOG_INFO("ReXNative draw: wrote {} snapshot targets", snaps.size());
  snaps.clear();
}

DrawRenderer::DrawRenderer(NativeRenderer& renderer)
    : renderer_(renderer), impl_(std::make_unique<Impl>(renderer, stats_)) {}
DrawRenderer::~DrawRenderer() = default;

bool DrawRenderer::Initialize() { return impl_->Initialize(); }

void DrawRenderer::OnDraw(const DrawState& state, const DrawPrep* prep) {
  impl_->Draw(state, prep);
}

void DrawRenderer::Prepare(const DrawState& state, uint64_t upload_tag, DrawPrep* prep,
                           std::vector<VertexCopy>* copies, std::vector<AuditRange>* audit,
                           std::vector<uint8_t>* memexport_guest) {
  impl_->Prepare(state, upload_tag, prep, copies, audit, memexport_guest);
}

void DrawRenderer::GuestWritten(uint32_t start, uint32_t length) {
  Impl::InvalidationThunk(impl_.get(), start, length, true);
}

void DrawRenderer::StartAudit(uint32_t frames) { impl_->audit_left = frames; }

void DrawRenderer::LogFrames(uint32_t frames) {
  impl_->draw_log_left = std::max(impl_->draw_log_left, frames);
}

void DrawRenderer::BeginCopySegment() { impl_->NewSegment(); }

DrawRenderer::PrepareCounters DrawRenderer::EndFramePrepare(uint64_t done) {
  Impl& m = *impl_;
  PrepareCounters c;
  if (m.coherency) {
    m.CheckLateWrites();
    c.stale_pages = std::exchange(m.coherency->stale, 0);
    c.late_pages = std::exchange(m.coherency->late, 0);
    c.job = m.MakeCoherencyJob();
  }
  if (m.audit_left) {
    --m.audit_left;
    REXLOG_INFO(
        "ReXNative audit: frame {} queued: {} draws, {} ranges ({:.1f} MB) to read back{}, {} "
        "shaders differ from the guest's ucode",
        m.watch_frame.load(std::memory_order_relaxed), m.audit_draws, m.audit_ranges,
        double(m.audit_bytes) / (1 << 20),
        m.audit_over ? std::format(", {} not (read back full)", m.audit_over) : std::string(),
        m.audit_shaders);
    m.audit_seen.clear();
    m.audit_draws = m.audit_ranges = m.audit_bytes = m.audit_over = m.audit_shaders = 0;
  }
  m.watch_frame.fetch_add(1, std::memory_order_relaxed);
  m.vertex_upload.EndFrame(done);
  c.upload_bytes = std::exchange(m.prep_upload_bytes, 0);
  c.uploads = std::exchange(m.prep_uploads, 0);
  c.diag = std::exchange(m.prep_diag, {});
  return c;
}

void DrawRenderer::AddPrepareCounters(const PrepareCounters& c) {
  stats_.upload_bytes += c.upload_bytes;
  stats_.uploads += c.uploads;
  stats_.stale_pages += c.stale_pages;
  stats_.late_pages += c.late_pages;
  PrepareDiag& d = impl_->diag.prep;
  d.shader_loads += c.diag.shader_loads;
  d.shader_loads_immediate += c.diag.shader_loads_immediate;
  d.ranges += c.diag.ranges;
  d.range_pages += c.diag.range_pages;
  d.range_runs += c.diag.range_runs;
  d.unwatched += c.diag.unwatched;
  if (c.job) impl_->coherency_next = c.job;
}

void DrawRenderer::BeforeSubmit() {
  Impl& m = *impl_;
  if (m.audit_job) {
    m.audit_job->fence = m.r.frame_fence();
    m.audit_inflight.push_back(std::move(m.audit_job));
  }
  if (!m.coherency_next) return;
  std::shared_ptr<CoherencyJob> job = std::move(m.coherency_next);
  if (!m.coherency_readbacks.empty()) {
    job->readback = std::move(m.coherency_readbacks.back());
    m.coherency_readbacks.pop_back();
  } else {
    if (!CreateBuffer(m.device, D3D12_HEAP_TYPE_READBACK, Impl::kCoherencyReadback,
                      D3D12_RESOURCE_STATE_COPY_DEST, "coherency readback", &job->readback))
      return;
  }
  CommandStream* list = m.r.command_list();
  m.SyncListFrame();  // a frame without draws
  m.TransitionShared(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
  uint64_t offset = 0;
  for (const auto& [start, size] : job->runs) {
    list->CopyBufferRegion(job->readback.Get(), offset, m.shared.Get(), start, size);
    offset += size;
  }
  job->fence = m.r.frame_fence();
  m.coherency_inflight.push_back(std::move(job));
}

void DrawRenderer::FlushMemexport() { impl_->DeferMemexport(); }

void DrawRenderer::InvalidateListState(ListBreak why) {
  impl_->ResetListState();
  // Recording goes on in a new list, and the submitted one left shared memory in the common
  // state once it completed.
  const bool submit = why == ListBreak::kSubmit;
  if (submit) {
    impl_->shared_state = D3D12_RESOURCE_STATE_COMMON;
    impl_->memexport_indices_state = D3D12_RESOURCE_STATE_COMMON;
    impl_->motion_history.DropPending();  // their constants are the GPU's now
  }
  if (impl_->draw_log)
    std::fprintf(impl_->draw_log, "%s (after draw %u)\n", submit ? "submit" : "resolve",
                 impl_->frame_draws);
}

DrawRenderer::LastDraw DrawRenderer::last_draw() const {
  const Impl& m = *impl_;
  return {m.last_vs ? m.last_vs->GetUcodeDataHash() : 0,
          m.last_ps ? m.last_ps->GetUcodeDataHash() : 0, m.last_index};
}

std::pair<uint64_t, uint64_t> DrawRenderer::ShaderHashes(const DrawPrep& prep) {
  return {prep.vs ? prep.vs->GetUcodeDataHash() : 0, prep.ps ? prep.ps->GetUcodeDataHash() : 0};
}

uint32_t DrawRenderer::FirstTextureSize(const DrawState& state, const DrawPrep& prep) {
  if (!prep.ps) return 0;
  const auto& bindings = prep.ps->GetTextureBindings();
  if (bindings.empty()) return 0;
  TextureKey key;
  if (!TextureKeyFromFetch(state.fetch(bindings[0].fetch_constant), &key)) return 0;
  return (key.width << 16) | (key.height & 0xFFFF);
}

std::string DrawRenderer::ShaderDisassembly(uint64_t hash) const {
  const DxbcShader* shader = impl_->shaders.Find(hash);
  return shader ? shader->GetUcodeDisassembly() : std::string();
}

void DrawRenderer::LogClear(const ClearCall& c) {
  std::FILE* f = impl_->draw_log;
  if (!f) return;
  std::fprintf(
      f,
      "clear (after draw %u) flags=%X colors=%X depth_bound=%d z=%g stencil=%u height=%u si=%08X "
      "ci0=%08X di=%08X rects",
      impl_->frame_draws, c.p.flags, c.bound_colors, int(c.depth_bound), c.p.depth,
      uint32_t(c.p.stencil), c.height, c.regs.surface_info, c.regs.color_info[0],
      c.regs.depth_info);
  for (const D3D12_RECT& r : c.p.rects)
    std::fprintf(f, " %ld,%ld-%ld,%ld", r.left, r.top, r.right, r.bottom);
  std::fprintf(f, " edram");
  for (const D3D12_RECT& r : c.p.edram_rects)
    std::fprintf(f, " %ld,%ld-%ld,%ld", r.left, r.top, r.right, r.bottom);
  std::fprintf(f, "\n");
}

void DrawRenderer::LogResolve(const ResolveParams& p) {
  std::FILE* f = impl_->draw_log;
  if (!f) return;
  std::fprintf(f,
               "resolve params (after draw %u) src=%u si=%08X ci0=%08X di=%08X rect=%d,%d-%d,%d "
               "dest=%08X fmt=%u %ux%u at %d,%d clear=%X z=%g stencil=%u edram=%d,%d\n",
               impl_->frame_draws, p.source, p.regs.surface_info, p.regs.color_info[0],
               p.regs.depth_info, p.x0, p.y0, p.x1, p.y1, p.dest_base, p.dest_format, p.dest_width,
               p.dest_height, p.dest_x, p.dest_y, p.clear_flags, p.clear_depth,
               uint32_t(p.clear_stencil), p.edram_x, p.edram_y);
}

bool DrawRenderer::FrameIncomplete() const {
  return impl_->Holds();
}

void DrawRenderer::EndFrame(uint64_t completed_fence) {
  impl_->WaitForPipelines();  // after the frame's submission: the GPU runs it meanwhile
  // The next frame's draw to leave out now and then (--rexnative_journal_test_skip; frame_index
  // counted up already): one of as many as this frame had, another each time (a draw that shows,
  // or one hidden behind others: what scripts/triage.py finds of both is what it is measured by).
  {
    Impl& m = *impl_;
    const int32_t every = REXCVAR_GET(rexnative_journal_test_skip);
    m.test_skip_draw = ~0u;
    if (every > 0 && m.frame_draws > 0 && renderer_.frame_index() % uint64_t(every) == 0) {
      const uint32_t k = m.test_skips++;
      m.test_skip_draw = uint32_t((uint64_t(k) * 2654435761u + 977) % m.frame_draws);
    }
  }
  // Texture filtering as it is now (the settings menu's, or the game's settings file changed
  // while it runs): the next frame's draws take it. Their samplers are kept by key, the new
  // ones made as draws need them (2048 in the heap; a game uses a few hundred at most).
  if (const int32_t samples = std::clamp(REXCVAR_GET(rexnative_anisotropy), 1, 16);
      samples != impl_->aniso_samples) {
    impl_->aniso_samples = samples;
    impl_->min_aniso = samples > 1 ? xenos::AnisoFilter(std::bit_width(uint32_t(samples)))
                                   : xenos::AnisoFilter::kDisabled;
  }
  {
    const ShaderCacheStats& ss = impl_->shaders.stats();
    stats_.translations = ss.translations - impl_->translations_seen;
    stats_.translate_us = ss.translate_us - impl_->translate_us_seen;
    stats_.translate_max_us = impl_->shaders.TakeLongestUs();
    impl_->translations_seen = ss.translations;
    impl_->translate_us_seen = ss.translate_us;
  }
  stats_.views =
      impl_->views_allocated - (kViewTableStart + kFirstTexture) - impl_->free_views.size();
  stats_.watch_faults = impl_->watch_faults.exchange(0, std::memory_order_relaxed);
  stats_.watch_arms = impl_->watch_arms.exchange(0, std::memory_order_relaxed);
  stats_.watch_arm_pages = impl_->watch_arm_pages.exchange(0, std::memory_order_relaxed);
  stats_.watch_arm_changed = impl_->watch_arm_changed.exchange(0, std::memory_order_relaxed);
  stats_.watch_arm_ns = impl_->watch_arm_ns.exchange(0, std::memory_order_relaxed);
  stats_.hash_pages = impl_->hash_pages.exchange(0, std::memory_order_relaxed);
  stats_.hash_copies = impl_->hash_copies.exchange(0, std::memory_order_relaxed);
  if (!impl_->threaded) impl_->watch_frame.fetch_add(1, std::memory_order_relaxed);
  if (impl_->trace.file) {
    {
      std::lock_guard<std::mutex> lock(impl_->trace.mutex);
      ++impl_->trace.frame;
    }
    if ((impl_->trace.frame & 255) == 0) impl_->trace.Flush();
  }
  if (!impl_->threaded) impl_->vertex_upload.EndFrame(completed_fence);
  impl_->constant_upload.EndFrame(completed_fence);
  if (!impl_->coherency_inflight.empty()) impl_->CheckCoherencyJobs(completed_fence);
  if (!impl_->audit_inflight.empty()) impl_->CheckAuditJobs(completed_fence);
  impl_->Prewarm();
  impl_->store.Flush();
  impl_->frame_draws = 0;
  impl_->MemexportFrame(completed_fence);
  impl_->WriteSnapshots(completed_fence);
  if (profile::On() && ++impl_->diag.frames >= 300) {
    Impl::Diag& d = impl_->diag;
    const double n = double(std::max<uint64_t>(d.draws, 1));
    auto per = [&](uint64_t v) { return double(v) / n; };
    REXLOG_INFO(
        "ReXNative draw diag: {} draws/frame; per draw: shader loads {:.3f} ({:.3f} immediate), "
        "mods hits {:.3f}, translation hits {:.3f}, pso hits {:.3f}, ranges {:.3f} (pages "
        "{:.1f}, copied runs {:.3f}), unwatched copies {:.3f}, copy flushes {:.3f}",
        d.draws / d.frames, per(d.prep.shader_loads), per(d.prep.shader_loads_immediate),
        per(d.mods_hits), per(d.translation_hits), per(d.pso_hits), per(d.prep.ranges),
        per(d.prep.range_pages), per(d.prep.range_runs), per(d.prep.unwatched), per(d.flushes));
    std::string cbv;
    for (uint32_t i = 0; i < 16; ++i) {
      if (!d.cbv_uploads[i]) continue;
      char part[64];
      std::snprintf(part, sizeof(part), " r%u=%.3f/%.0fB", i, per(d.cbv_uploads[i]),
                    double(d.cbv_bytes[i]) / double(d.cbv_uploads[i]));
      cbv += part;
    }
    REXLOG_INFO("ReXNative draw diag: cbv uploads per draw / bytes per upload:{}", cbv);
    const uint64_t* fc = d.fetch_classes;
    REXLOG_INFO(
        "ReXNative draw diag: textures per draw by signs: unsigned {:.3f}, gamma rgb "
        "{:.3f}, gamma {:.3f}, signed {:.3f}, other {:.3f}; exp bias {:.3f}, lod bias {:.3f}",
        per(fc[0]), per(fc[1]), per(fc[2]), per(fc[3]), per(fc[4]), per(fc[5]), per(fc[6]));
    if (d.motion_draws)
      REXLOG_INFO(
          "ReXNative draw diag: motion vector draws {:.1f}/frame, {:.2f} % with previous "
          "constants: {:.1f}/frame told apart from copies of their mesh, {:.1f}/frame moved with "
          "the camera, {:.1f}/frame from their previous vertex buffer, {:.1f}/frame told apart "
          "by their first vertex, {:.1f}/frame refused theirs for its distance, {:.1f}/frame "
          "refused another mesh's vertex buffer, {:.1f}/frame moved with the camera by a draw "
          "later in the frame, {:.1f}/frame without one{}",
          double(d.motion_draws) / double(d.frames),
          100.0 * double(d.motion_matched) / double(d.motion_draws),
          double(d.motion_copies) / double(d.frames), double(d.motion_camera) / double(d.frames),
          double(d.motion_moved) / double(d.frames), double(d.motion_nearest) / double(d.frames),
          double(d.motion_far) / double(d.frames),
          double(d.motion_other_buffers) / double(d.frames),
          double(d.motion_late) / double(d.frames), double(d.motion_unresolved) / double(d.frames),
          impl_->motion_history.stable() ? " (vertex buffers kept)" : "");
    d = Impl::Diag{};
  }
  if (!impl_->debug_path.empty() && ++impl_->debug_poll >= 15) {
    impl_->debug_poll = 0;
    uint32_t mask = 0, max_draws = 0, skip_from = 0, skip_to = 0, hash_count = 0;
    std::array<uint64_t, 8> hashes{};
    if (std::FILE* f = std::fopen(impl_->debug_path.c_str(), "r")) {
      if (std::fscanf(f, "%u %u %u %u", &mask, &max_draws, &skip_from, &skip_to) < 1) mask = 0;
      unsigned long long h;
      while (hash_count < hashes.size() && std::fscanf(f, "%llx", &h) == 1)
        hashes[hash_count++] = h;
      std::fclose(f);
    }
    if (mask != impl_->debug_mask || max_draws != impl_->debug_max_draws ||
        skip_from != impl_->debug_skip_from || skip_to != impl_->debug_skip_to ||
        hash_count != impl_->debug_hash_count || hashes != impl_->debug_hashes)
      REXLOG_INFO("ReXNative draw: debug mask {} max draws {} skip [{}, {}), {} shader hashes",
                  mask, max_draws, skip_from, skip_to, hash_count);
    impl_->debug_hashes = hashes;
    impl_->debug_hash_count = hash_count;
    // Set, not held: the next frames' draws are logged once (to <capture dir>\draws-f<frame>.txt)
    // and the snapshots taken once.
    const auto set = [&](uint32_t bit) { return (mask & bit) && !(impl_->debug_mask & bit); };
    if (set(Impl::kDebugLogDraws))
      impl_->draw_log_left = uint32_t(std::max(REXCVAR_GET(rexnative_draw_log_frames), 1));
    if (set(Impl::kDebugSnapshots))
      impl_->snap_pending = hash_count ? (1u << hash_count) - 1 : 1u << 31;
    impl_->debug_mask = mask;
    impl_->upload_every_draw.store(mask & Impl::kDebugUploadEveryDraw, std::memory_order_relaxed);
    impl_->debug_max_draws = max_draws;
    impl_->debug_skip_from = skip_from;
    impl_->debug_skip_to = skip_to;
  }
  if (impl_->draw_log) {
    std::fclose(impl_->draw_log);
    impl_->draw_log = nullptr;
    renderer_.render_targets().SetLog(nullptr);
  }
  if (const int32_t from = REXCVAR_GET(rexnative_draw_log_from);
      from >= 0 && renderer_.frame_index() == uint64_t(from))
    impl_->draw_log_left = uint32_t(std::max(REXCVAR_GET(rexnative_draw_log_frames), 1));
  if (impl_->draw_log_left) {
    --impl_->draw_log_left;
    const std::filesystem::path dir(REXCVAR_GET(rexnative_capture_dir));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path path =
        dir / ("draws-f" + std::to_string(renderer_.frame_index()) + ".txt");
    impl_->draw_log = std::fopen(path.string().c_str(), "w");
    renderer_.render_targets().SetLog(impl_->draw_log);
  }
  // The next frame's list finds the shared buffer in the common state, to which buffers decay
  // when ExecuteCommandLists completes: SyncListFrame resets shared_state at its first use.
}

}  // namespace rexnative
