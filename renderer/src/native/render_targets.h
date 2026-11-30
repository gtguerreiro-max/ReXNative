// ReXNative renderer: host render targets for the guest's EDRAM
// surfaces, and the guest Clear calls.
//
// No EDRAM emulation and no tiles: every guest surface (RB_SURFACE_INFO pitch and MSAA,
// RB_COLOR_INFO / RB_DEPTH_INFO base and format) gets one host render target at full size,
// whatever predicated tiling the guest D3D does behind the API.
//
// Aliasing (tools/rt_passes.py over tap traces of the menus and the race): PGR4 reuses EDRAM base 0
// for most passes of a frame (shadow-map depth, the 128x128 mip chain, the 1280x720 2x scene,
// the 1x post chain, 80-pitch luminance reductions, the UI), and the 256x256 4x cube faces
// sit at color base 224 over depth base 0. Every surface use starts with a Clear/ClearF of
// that surface (BeginTiling's ClearF for the scene), a Resolve with clear flags on the same
// surface, or a full-screen draw that overwrites its color, so surfaces at the same base are
// separate host targets and rendered data never moves between them, but for depth taken into
// an MSAA surface over a 1x one (AliasDepth: Iron Brigade's half-resolution particles). Cleared
// values do: the
// post chain's first 1x pass writes RGB only and keeps the alpha EndTiling's resolve clears
// left in the EDRAM (the motion blur mask: every tile is rendered at the base, so the 1x
// surface's rows 0-479 hold the last tile's clear, alpha 0, and rows 480-719 the first
// tile's, alpha 1). Clears
// are therefore also recorded as EDRAM fills that other surfaces over the same tiles take
// over when they are next used (EdramFill below).
//
// Targets are keyed by the host view format, not the guest format: guest formats with one host
// format (2_10_10_10_FLOAT, its _AS_16_16_16_16 variant and 16_16_16_16_FLOAT, all
// R16G16B16A16_FLOAT; 8_8_8_8 and its _GAMMA variant; 2_10_10_10 and its _AS_10_10_10_10
// variant) share one target at the same base, pitch and MSAA, and so its contents. The pair
// that must share storage is 2_10_10_10_FLOAT and 2_10_10_10_FLOAT_AS_16_16_16_16 (PGR4 flips
// between them inside one pass for blending precision), as in ReXGlue's host RT path. It is the
// only pair PGR4's traces show on one surface, so sharing the others' targets is harmless here.
// The D3D's own clear quads at half pitch with 4x MSAA (inside Clear/ClearF) are not game
// draws and never reach this module.
//
// Threading: DecodeClear runs on the guest thread; everything else on the thread that records
// the frames (NativeRenderer::Execute*: the render thread by default, else the guest thread).
#pragma once

#include "d3d12_device.h"
#include "game_layer.h"  // this game's layer (rexnative adapt): addresses, offsets

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <unordered_map>
#include <vector>

namespace rexnative {

struct HookArgs;

// Raw EDRAM surface registers of the current render targets.
struct SurfaceRegs {
  uint32_t surface_info = 0;    // RB_SURFACE_INFO (0x2000)
  uint32_t color_info[4] = {};  // RB_COLOR_INFO (0x2001), RB_COLOR1..3_INFO (0x2003..0x2005)
  uint32_t depth_info = 0;      // RB_DEPTH_INFO (0x2002)
};

// From a register file indexed by register number (DrawState::regs).
SurfaceRegs SurfaceRegsFromRegisters(const uint32_t* regs);
// From the guest device's register shadow (block 0x2000 at device+10368).
SurfaceRegs SurfaceRegsFromDevice(const uint8_t* base, uint32_t device);

// Samples per pixel of RB_SURFACE_INFO's msaa_samples (bits 16-17): 1, 2 or 4.
inline uint32_t SurfaceSamples(uint32_t surface_info) {
  const uint32_t msaa = (surface_info >> 16) & 3;
  return msaa >= 2 ? 4 : msaa == 1 ? 2 : 1;
}

// Guest D3D device fields this module reads (tools/scan_d3d_surface.py, d3d_state.h).
constexpr uint32_t kDevShadow2000 = rexnative::game::rt::kDevShadow2000;     // registers 0x2000..0x2012
constexpr uint32_t kDevShadow2100 = rexnative::game::rt::kDevShadow2100;     // registers 0x2100..0x2114
constexpr uint32_t kDevShadow2300 = rexnative::game::rt::kDevShadow2300;     // registers from 0x2300 (the RB_COPY_* block)
constexpr uint32_t kDevColorSurfaces = rexnative::game::rt::kDevColorSurfaces;  // 4 x guest D3D surface object
constexpr uint32_t kDevDepthSurface = rexnative::game::rt::kDevDepthSurface;
// Predicated tiling, as BeginTiling (fn_820EC610) stores it: the tile count, each tile's
// rectangle in surface pixels {x1, y1, x2, y2} (16 bytes), and each tile's origin rounded down
// to 32 pixels {x, y} (8 bytes), the surface pixel the guest renders at the EDRAM base.
constexpr uint32_t kDevTileCount = rexnative::game::rt::kDevTileCount;
constexpr uint32_t kDevTileRects = rexnative::game::rt::kDevTileRects;
constexpr uint32_t kDevTileOrigins = rexnative::game::rt::kDevTileOrigins;
constexpr uint32_t kMaxTiles = 15;

// Host pixels per guest pixel of a target, per axis, as num / den (1 / 1: the guest's size).
// Only the upscaler's scene renders at another size (RenderTargets::OverrideScene); everything
// outside the host resources (guest rectangles, heights, the EDRAM) stays in guest pixels.
struct RenderScale {
  uint32_t num[2] = {1, 1}, den[2] = {1, 1};
  bool identity() const { return num[0] == den[0] && num[1] == den[1]; }
  float factor(int axis) const { return float(num[axis]) / float(den[axis]); }
  // A guest pixel edge on the host, rounded to the nearest host pixel edge.
  LONG Edge(LONG e, int axis) const {
    return LONG((uint64_t(std::max<LONG>(e, 0)) * num[axis] + den[axis] / 2) / den[axis]);
  }
  // Host pixels holding `e` guest pixels.
  uint32_t Extent(uint32_t e, int axis) const {
    return uint32_t((uint64_t(e) * num[axis] + den[axis] - 1) / den[axis]);
  }
  D3D12_RECT Rect(const D3D12_RECT& r) const {
    if (identity()) return r;
    return {Edge(r.left, 0), Edge(r.top, 1), Edge(r.right, 0), Edge(r.bottom, 1)};
  }
  bool operator==(const RenderScale&) const = default;
};

// The values of one host target's clear: color, or depth and stencil.
struct ClearValue {
  uint32_t flags = 0;  // a color target: 1; a depth target: D3D12_CLEAR_FLAGS
  float color[4] = {};
  float depth = 1.0f;
  uint8_t stencil = 0;
  bool operator==(const ClearValue&) const = default;
};

// A clear of a host target not recorded yet: `value` over `rect` (empty: the whole target).
struct PendingClear {
  ClearValue value;
  D3D12_RECT rect;
};
constexpr uint32_t kMaxPendingClears = 16;
constexpr uint32_t kMaxClearRects = 64;  // of one guest Clear; more are ignored

// One host render target.
struct RenderTarget {
  bool depth = false;
  uint32_t edram_base = 0;         // tiles
  uint32_t pitch = 0;              // pixels (RB_SURFACE_INFO surface_pitch)
  uint32_t samples = 1;            // 1, 2, 4 or 8
  uint32_t edram_samples = 1;      // the guest surface's (RenderTargets::OverrideScene)
  uint32_t width = 0, height = 0;  // guest pixels; the resource is size_scale.Extent of them
  // Draws and reads take `scale`; the resource has room for `size_scale` (the upscaler's largest
  // render size), at least as large.
  RenderScale scale, size_scale;
  uint32_t guest_format = 0;  // last xenos::ColorRenderTargetFormat / DepthRenderTargetFormat
  // A depth target: the depth of its last clear. 0 is a reversed depth (near 1, far 0), as the
  // upscalers ask (DLSS DepthInverted, FSR FFX_UPSCALE_ENABLE_DEPTH_INVERTED).
  float clear_depth = 1.0f;
  DXGI_FORMAT resource_format = DXGI_FORMAT_UNKNOWN;
  DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;         // RTV or DSV
  DXGI_FORMAT srv_format = DXGI_FORMAT_UNKNOWN;          // color, or the depth plane
  DXGI_FORMAT stencil_srv_format = DXGI_FORMAT_UNKNOWN;  // depth only: the stencil plane
  ComPtr<ID3D12Resource> resource;
  D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
  D3D12_CPU_DESCRIPTOR_HANDLE view{};  // RTV or DSV
  uint32_t view_index = 0;
  // R8G8B8A8 color targets (resource R8G8B8A8_TYPELESS): an R8G8B8A8_UNORM_SRGB RTV too, for the
  // draws that blend into a k_8_8_8_8_GAMMA surface (draw.cpp, kGammaBlendFormat).
  D3D12_CPU_DESCRIPTOR_HANDLE srgb_view{};
  uint32_t srgb_view_index = UINT32_MAX;
  uint64_t last_frame = 0;  // frame of the last use, for eviction
  uint64_t fill_seq = 0;    // EDRAM fills up to this sequence are applied (SyncEdram)
  // Under predicated tiling (BeginTiling's clear, until a whole-surface clear): the rows its tiles
  // take in the EDRAM, each tile rendered at the base. The rows below them are the other tiles'
  // and no other surface's EDRAM: Overlord II's three G-buffer targets at bases 0, 368 and 736
  // took each other's clears into their second tile. 0: the whole height.
  uint32_t edram_rows = 0;
  // Depth targets: when their depth last changed (bound, cleared, copied in; AliasDepth).
  uint64_t depth_seq = 0;
  // Color targets: when their color last changed (bound, copied in; AliasColor).
  uint64_t color_seq = 0;
  // Color targets: the target AliasColor last converted into this one, and this one's color_seq
  // then (RenderTargets::ConvertedFrom).
  RenderTarget* converted_from = nullptr;
  uint64_t converted_seq = 0;
  // Clears not recorded yet, oldest first (RenderTargets::Clear).
  std::array<PendingClear, kMaxPendingClears> pending{};
  uint32_t pending_count = 0;
};

// Host targets for one draw.
struct BoundTargets {
  RenderTarget* color[4] = {};
  D3D12_CPU_DESCRIPTOR_HANDLE rtv[4] = {};
  uint32_t color_count = 0;  // highest bound color index + 1 (null RTVs below it)
  RenderTarget* depth = nullptr;
  D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
  uint32_t samples = 1;
  uint32_t width = 0, height = 0;  // smallest bound target (the draw's maximum extent)
  RenderScale scale;               // of every bound target (they are one surface's)
  // Bind recorded calls of its own (RenderTargets::AliasDepth): the caller's cached list state
  // (pipeline, root signature, heaps, targets, viewport) is gone.
  bool list_state_lost = false;
};

// Decoded Clear / ClearF arguments.
struct ClearParams {
  uint32_t flags = 0;   // D3DCLEAR_TARGET0..3 = 1..8, ZBUFFER = 0x10, STENCIL = 0x20
  float color[4] = {};  // RGBA
  float depth = 1.0f;
  uint8_t stencil = 0;
  std::vector<D3D12_RECT> rects;  // surface pixels, up to kMaxClearRects; empty: whole surface
  // The EDRAM the guest clears, in pixels from the surface's EDRAM base, where it is not
  // `rects`: under predicated tiling every tile is rendered at the base, so BeginTiling's
  // ClearF clears the largest tile's extent there once (and `rects` holds every tile), and
  // EndTiling's resolve clears land at the base whatever the tile's position.
  std::vector<D3D12_RECT> edram_rects;
  bool tiling = false;  // the D3D's predicated tiling was on (its tile count above 1)
  // A clear without rectangles of a surface smaller than the targets: `rects` holds the
  // surface's extent (DecodeClear), and the clear is still a whole-surface one for the
  // tiling's bookkeeping (RenderTarget::edram_rows).
  bool surface_extent = false;
  // A clear the registers describe (DecodeRegisterClear): the D3D's Clear quad draws a 1x
  // surface as 4x MSAA of half its pitch and height, another view of the same EDRAM tiles. Its
  // color reaches the other targets there as an EDRAM fill; its depth and stencil clear the
  // other depth targets on those tiles too (ClearDepthAliases).
  bool edram_alias = false;
  // The color as RB_COLOR_CLEAR packs it for the EDRAM (a resolve's clear, UnpackClearColor),
  // not a shader's output: the target's color exponent bias does not apply to it.
  bool edram_value = false;
};

// One Clear / ClearF call, decoded from its arguments and the device (guest memory).
struct ClearCall {
  ClearParams p;
  SurfaceRegs regs;
  uint32_t bound_colors = 0;  // bit i: a surface is bound as render target i
  bool depth_bound = false;
  uint32_t height = 0;
  // A clear inside predicated tiling of a surface smaller than the targets (DecodeClear): `p`
  // clears its rows at the base, and the rows from here to `height` are cleared only once
  // another call in the tiling needs them (NativeRenderer::IssueTileClearRest). 0: none.
  uint32_t rest_from = 0;
};

class RenderTargets {
 public:
  RenderTargets();
  ~RenderTargets();

  bool Initialize(ID3D12Device* device);

  // Host targets for a draw. color_mask bit i: guest RT i is used (its RB_COLOR_MASK nibble is
  // non-zero); depth_used: depth or stencil test/write enabled. height: rows the draw can
  // touch (bottom of its scissor/viewport, clamped to 2048). Records the targets' pending
  // clears and the barriers to RENDER_TARGET / DEPTH_WRITE into `list`; the caller sets the
  // RTVs/DSV from `out`.
  bool Bind(CommandStream* list, const SurfaceRegs& regs, uint32_t color_mask, bool depth_used,
            uint32_t height, BoundTargets* out);

  // Guest Clear / ClearF (HookFn kClear / kClearF), after the guest call returned: the surfaces
  // bound in the device's register shadow and the clear values (reads guest memory only);
  // false: nothing to clear. Clear then clears their host targets. Each clear is recorded at
  // its target's next use (Bind, PrepareRead), and one that a later clear or EDRAM fill covers
  // is dropped: EndTiling's resolve clears the scene's tiles, and the next frame's BeginTiling
  // clears them again before anything reads them.
  static bool DecodeClear(const uint8_t* base, const HookArgs& args, ClearCall* out);
  void Clear(CommandStream* list, const SurfaceRegs& regs, uint32_t bound_colors, bool depth_bound,
             uint32_t height, const ClearParams& p);

  // The host target of guest color RT `index` (0..3) or of the depth surface, created if
  // missing (resolve sources). nullptr for an invalid format.
  RenderTarget* GetColor(const SurfaceRegs& regs, uint32_t index, uint32_t height);
  RenderTarget* GetDepth(const SurfaceRegs& regs, uint32_t height);
  // The target whose pixels `rt` holds converted to its own format (AliasColor: a 2_10_10_10
  // surface read over the 2_10_10_10_FLOAT one the game drew, its 7e3 bits as unorm), when `rt`
  // was not drawn since; otherwise null.
  RenderTarget* ConvertedFrom(const RenderTarget* rt) const {
    const RenderTarget* src = rt->converted_from;
    return src && rt->converted_seq == rt->color_seq && src->color_seq < rt->color_seq
               ? rt->converted_from
               : nullptr;
  }
  // `src`'s pixels (guest format `src_format`) as guest format `dst_format`'s EDRAM bits into
  // `dst`, AliasColor's conversion, over the guest pixels both hold (1x targets). For a target
  // outside the EDRAM (the upscaler's output). Returns whether it recorded calls.
  bool ConvertColor(CommandStream* list, RenderTarget* src, uint32_t src_format, RenderTarget* dst,
                    uint32_t dst_format);
  // Copies `src`'s depth into `dst` (`src` 1x, `dst` 1x or MSAA with each pixel's samples
  // alike, both at their own scales over the same guest pixels; stencil is left) after `dst`'s pending clears, which are older: the upscaler's scene depth
  // into the surface's full-size target (Upscaler::EnterPostScene). Returns whether it recorded
  // calls.
  bool CopyDepth(CommandStream* list, RenderTarget* src, RenderTarget* dst);

  // Host width of a surface of `pitch`: the pitch, or the right edge of the predicated tiles
  // drawn on it when they lie side by side (Clear learns it from BeginTiling's clear). The
  // host surface holds every tile at its place, so tiles in columns (Double Dragon Neon: four
  // of 480 of a 1920 x 1080 scene, the EDRAM pitch 480) need it wider than the pitch, as tiles
  // in rows need it taller than the EDRAM.
  uint32_t WidthFor(uint32_t pitch) const {
    auto it = tiled_width_.find(pitch);
    return it == tiled_width_.end() ? pitch : std::max(pitch, it->second);
  }
  // The same learned from a draw: with game::kStreamOnly no BeginTiling is hooked, and the walk
  // (cmd_replay.cpp's tile groups) draws the tiles at once under their scissors' union, which
  // reaches past the pitch when they lie side by side (Marble Blast Ultra: two of 672 on a
  // 1280-wide scene, the EDRAM pitch 720).
  void NoteTiledWidth(uint32_t pitch, uint32_t right);

  // Before reading rt's pixels in `r` outside a draw (resolve sources): records the EDRAM fills
  // over its tiles since its last use, and its pending clears if one touches `r`, in the order
  // the guest made them.
  void PrepareRead(CommandStream* list, RenderTarget* rt, const D3D12_RECT& r);

  static void Transition(CommandStream* list, RenderTarget* rt, D3D12_RESOURCE_STATES state);

  // Once per frame before recording it (renderer start and after each Swap): `frame_fence`
  // is the fence the frame being recorded will signal, `completed_fence` the GPU's progress.
  // Frees replaced targets the GPU is done with and drops targets unused for kMaxAge frames.
  void BeginFrame(uint64_t frame, uint64_t frame_fence, uint64_t completed_fence);

  // Host targets of the surfaces whose RB_SURFACE_INFO has `value` under `mask` (the 3D scene)
  // have `samples` samples whatever the guest's MSAA (1 for the upscaler, --rexnative_msaa's
  // otherwise) and `scale`'s size; mask 0: none. They are other targets than the surfaces' guest
  // ones. Between frames. SetSceneScale then draws them at a smaller scale.
  // The most samples, up to `want` (a power of 2), that the host formats of every target allow.
  uint32_t SupportedSamples(uint32_t want) const;

  void OverrideScene(uint32_t mask, uint32_t value, uint32_t samples, const RenderScale& scale) {
    scene_mask_ = mask;
    scene_value_ = value;
    scene_samples_ = samples;
    scene_scale_ = scene_size_scale_ = scale;
  }
  // For the rest of a frame after the upscaler's resolve (Upscaler::EnterPostScene): the scene's
  // surface takes its own full-size targets again, so what the game draws over the upscaled scene
  // (post-processing, the HUD) is drawn at the output's size. Until the next frame.
  void SuspendSceneOverride(bool on) { scene_suspended_ = on; }
  // Calls recorded outside the draws (EnterPostScene's copy) changed the list's state: the next
  // Bind says so (BoundTargets::list_state_lost).
  void MarkListStateLost() { state_lost_ = true; }
  // This port: the screen-sized surfaces (the scene's pitch, scene.h ScenePitch) render at
  // `scale` host pixels per guest pixel (--rexnative_resolution_scale); before the first
  // target. A scene learned at run time applies to the targets made after it.
  void SetResolutionScale(uint32_t scale) {
    resolution_scale_ = scale;
    base_scale_ = {{scale, scale}, {1, 1}};
  }
  uint32_t resolution_scale() const { return resolution_scale_; }
  // The scale the screen is really drawn at: that of the scene's own 1x colour target, the
  // most recently used, when it has one; the resolution scale otherwise. A scene learned at run
  // time with a pitch other than the game layer's (Halo CEA: 1200, not 1280) leaves the targets of
  // its pitch made before it at 1x, and they stay in use: the screen, its post-processing and the
  // front buffer at 1x whatever the resolution scale. The upscaler takes this scale, not the
  // resolution scale: at 2x over that 1x screen, Halo CEA's scene came out at 2x and its passes at
  // 1x read a corner of it (the ship unlit, outlines in the top-left quarter).
  RenderScale ScreenScale() const;
  // Between frames: the overridden targets' scale from the next frame on, at most OverrideScene's.
  // Their content keeps its old scale; the scene clears them every frame before it draws.
  void SetSceneScale(const RenderScale& scale);

  // Forgets every recorded EDRAM fill, for clears that are not guest content (the resolve self
  // test), so no game surface over the same tiles takes them over.
  void DropAllFills() { fills_.clear(); }

  // The draw log (DrawRenderer) while one is open: target creations and EDRAM fills applied.
  void SetLog(std::FILE* log) { log_ = log; }

 private:
  static constexpr uint64_t kMaxAge = 120;

  // EDRAM residue. A color clear leaves one value in the EDRAM tiles it covers, and another
  // surface of the same storage format over those tiles reads it until something renders
  // there. A fill is one cleared rectangle in EDRAM terms: dword columns and sample rows on the
  // cleared surface's tile grid (tiles of 80 dwords x 16 sample rows, `pitch` tiles per row
  // from tile `base`). A draw or a depth clear over any of its tiles drops a fill whole.
  struct EdramFill {
    uint64_t seq = 0;
    uint32_t base = 0, pitch = 1;  // tiles
    uint32_t x0 = 0, x1 = 0;       // dword columns within a tile row
    uint32_t y0 = 0, y1 = 0;       // sample rows from base's tile row
    uint32_t format = 0;           // xenos color format as stored (the _AS_ variants folded)
    float color[4] = {};
    uint32_t first_tile() const { return base + y0 / 16 * pitch + x0 / 80; }
    uint32_t end_tile() const { return base + (y1 - 1) / 16 * pitch + (x1 - 1) / 80 + 1; }
  };
  static constexpr size_t kMaxFills = 32;
  // `r`: pixels from rt's EDRAM base.
  void RecordFill(const RenderTarget& rt, const D3D12_RECT& r, const float color[4]);
  // Drops the fills over rt's first `rows` rows of pixels.
  void DropFills(const RenderTarget& rt, uint32_t rows);
  // Clears color target `rt` to the EDRAM fills recorded over its tiles since its last use
  // (after its pending clears, which are older).
  void SyncEdram(CommandStream* list, RenderTarget* rt);

  // EDRAM aliasing across MSAA. A guest MSAA surface holds its samples where a 1x surface of
  // the same base holds pixels: with 4x MSAA at pitch P, sample (sx, sy) of pixel (x, y) is the
  // 1x pitch-2P surface's pixel (2x + sx, 2y + sy) (2x MSAA: pitch P, pixel (x, 2y + s)).
  // Iron Brigade draws its particles at half resolution with 4x MSAA over the depth of its
  // full-resolution 1x scene that way, so that the scene hides them. Here every surface is a
  // target of its own: when depth target `rt` is bound and such a 1x depth target changed
  // since `rt` did, its depth is copied into `rt`'s samples (stencil is left). Returns whether
  // it recorded calls.
  bool AliasDepth(CommandStream* list, RenderTarget* rt);
  bool InitAliasDepth();
  // AliasDepth's and CopyDepth's pass: `src`'s depth into `rt`, `step` source pixels a target
  // pixel's samples (1, 1 for a 1x target).
  bool DepthPass(CommandStream* list, RenderTarget* src, RenderTarget* rt, uint32_t step_x,
                 uint32_t step_y);
  // EDRAM aliasing across color formats: a surface written in one format and read in another
  // at the same base, pitch and MSAA takes the same EDRAM bits, which separate host targets
  // (keyed by host format) do not share. Unreal Engine 3 (Brothers - A Tale of Two Sons)
  // renders its scene in 2_10_10_10_FLOAT (7e3, an R16G16B16A16_FLOAT target here) and resolves
  // that EDRAM as 2_10_10_10_AS_10_10_10_10 and as 8_8_8_8, to read the 7e3 bits in its post
  // processing: the targets it got were others, empty, and the screen black. When color target
  // `rt` is bound or read and the last target written at its base is another of the 32-bit
  // formats handled here (8_8_8_8, 2_10_10_10, 2_10_10_10_FLOAT and their variants), that one's
  // pixels are converted into `rt` through the 32-bit word the EDRAM holds. Across MSAA as well:
  // an MSAA target over a 1x one at its base (pitch twice its own for 4x) takes the 1x
  // surface's pixels as its samples, as AliasDepth does with depth. Blur draws its HDR scene
  // into a 1280x720 1x 7e3 surface and resolves the same EDRAM as 640x360 4x MSAA, the resolve's
  // sample average a half-size copy for its exposure and depth of field: the 4x target was
  // another, empty, so its exposure was measured on black (the race overexposed to white) and
  // its depth of field blended black into the scene. Returns whether it recorded calls.
  bool AliasColor(CommandStream* list, RenderTarget* rt);
  bool InitAliasColor();
  // AliasColor's and ConvertColor's pass: `src` (alias kind `from`) into `rt` (kind `to`),
  // `step` source pixels a target pixel's samples ((1, 1) for the same MSAA).
  bool ColorPass(CommandStream* list, RenderTarget* src, RenderTarget* rt, int from, int to,
                 uint32_t step_x, uint32_t step_y);
  // The color target last written at each EDRAM base, pitch and MSAA (AliasColor).
  std::unordered_map<uint64_t, RenderTarget*> color_owner_;
  static uint64_t OwnerKey(const RenderTarget& rt) {
    return uint64_t(rt.edram_base) | uint64_t(rt.pitch) << 20 | uint64_t(rt.edram_samples) << 40;
  }
  void NoteColorWrite(RenderTarget* rt) {
    rt->color_seq = ++color_seq_;
    if (last_owner_ != rt) {  // most draws bind the target the previous one did
      color_owner_[OwnerKey(*rt)] = rt;
      last_owner_ = rt;
    }
  }
  RenderTarget* last_owner_ = nullptr;
  std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> alias_color_pso_;
  // [source kind][target kind][source MSAA]; kinds: 0 8_8_8_8, 1 2_10_10_10, 2 7e3.
  ComPtr<ID3DBlob> alias_color_ps_[3][3][2];
  bool alias_color_init_ = false, alias_color_ok_ = false;
  uint64_t color_seq_ = 0;
  ComPtr<ID3D12RootSignature> alias_rs_;
  std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> alias_pso_;
  ComPtr<ID3DBlob> alias_vs_, alias_ps_[2];  // [source MSAA on the host]
  ComPtr<ID3D12DescriptorHeap> alias_heap_;
  uint32_t alias_heap_next_ = 0, alias_srv_stride_ = 0;
  bool alias_init_ = false, alias_ok_ = false;
  uint64_t depth_seq_ = 0;

  // Adds `v` over `rects` (guest pixels; none: all of the target) to rt's pending clears.
  void Defer(CommandStream* list, RenderTarget* rt, const ClearValue& v,
             const std::vector<D3D12_RECT>& rects);
  // Drops rt's pending clears that a later write of planes `flags` over `rects` (host pixels, as
  // the pending clears are; none: all of the target) overwrites.
  void DropCovered(RenderTarget* rt, uint32_t flags, const D3D12_RECT* rects, size_t n);
  // Records rt's pending clears into `list`, oldest first.
  void Flush(CommandStream* list, RenderTarget* rt);
  // ClearParams::edram_alias: `v` over `rects` (src's pixels from its EDRAM base) into the
  // other depth targets of src's format whose pixels lie on the same EDRAM tiles (any MSAA; on
  // another tile pitch or base, only rectangles of whole tile rows).
  void ClearDepthAliases(CommandStream* list, const RenderTarget& src, const ClearValue& v,
                         const std::vector<D3D12_RECT>& rects);

  RenderTarget* Get(bool depth, uint32_t surface_info, uint32_t info, uint32_t height);
  bool IsOverridden(uint32_t surface_info) const {
    return scene_mask_ && !scene_suspended_ && (surface_info & scene_mask_) == scene_value_;
  }
  uint32_t HostSamples(uint32_t surface_info) const {
    return IsOverridden(surface_info) ? scene_samples_ : SurfaceSamples(surface_info);
  }
  // Frees `resource` and the view (UINT32_MAX: none) once the GPU finished the current frame.
  void Retire(ComPtr<ID3D12Resource> resource, uint32_t view_index, bool depth);
  bool Create(RenderTarget* rt, uint32_t height, uint32_t width);
  uint32_t AllocView(bool depth);

  ID3D12Device* device_ = nullptr;
  ComPtr<ID3D12DescriptorHeap> rtv_heap_, dsv_heap_;
  uint32_t rtv_stride_ = 0, dsv_stride_ = 0;
  std::vector<uint32_t> free_rtv_, free_dsv_;
  std::unordered_map<uint64_t, std::unique_ptr<RenderTarget>> targets_;
  std::unordered_map<uint32_t, uint32_t> tiled_width_;  // pitch -> right edge of its tiles (WidthFor)
  // Get's last hits, direct-mapped by key, in front of targets_ (cleared when targets are
  // dropped); and the RTV heap start (null RTVs).
  struct GetMemo {
    uint64_t key = 0;
    RenderTarget* rt = nullptr;
  };
  GetMemo get_memo_[16];
  D3D12_CPU_DESCRIPTOR_HANDLE rtv_start_{};
  struct Retired {
    ComPtr<ID3D12Resource> resource;
    uint64_t fence;
    uint32_t view_index;
    bool depth;
  };
  std::vector<Retired> retired_;
  uint64_t frame_ = 0, frame_fence_ = 0;
  std::vector<EdramFill> fills_;  // oldest first
  uint64_t fill_seq_ = 0;
  std::FILE* log_ = nullptr;
  uint32_t scene_mask_ = 0, scene_value_ = 0, scene_samples_ = 1;
  bool scene_suspended_ = false;  // SuspendSceneOverride
  bool state_lost_ = false;       // MarkListStateLost
  RenderScale scene_scale_, scene_size_scale_;
  uint32_t resolution_scale_ = 1;
  RenderScale base_scale_;  // of the screen-sized surfaces that are not overridden
};

}  // namespace rexnative
