// ReXNative renderer: host render targets and Clear. See render_targets.h for the
// model (one host target per guest surface, no EDRAM emulation).
#include "render_targets.h"
#include "debug_tools.h"

#include "guest_memory.h"
#include "hook_args.h"
#include "log.h"
#include "scene.h"

#include "native/sdk.h"
#include <rex/logging.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <utility>

namespace rexnative {
namespace {

namespace xenos = rex::graphics::xenos;

constexpr uint32_t kMaxViews = 256;     // RTVs and DSVs each; PGR4 uses ~20 surfaces per frame
constexpr uint32_t kMaxRtvs = 2 * kMaxViews;  // R8G8B8A8 targets have an sRGB RTV as well
constexpr uint32_t kNullRtvs = 2;       // null RTVs for 1 and more samples, at the heap's start
constexpr uint32_t kEdramTiles = 2048;  // 10 MiB of 80x16-sample tiles
constexpr uint32_t kMaxHeight = 2048;
constexpr uint32_t kOverriddenKeyBit = 56;  // of RenderTargets::Get's target keys

bool Is64bpp(uint32_t color_format) {
  return xenos::IsColorRenderTargetFormat64bpp(xenos::ColorRenderTargetFormat(color_format));
}

// Host DXGI format of a guest color render target format (UNKNOWN if unsupported).
DXGI_FORMAT ColorFormat(uint32_t f) {
  switch (f) {
    case 0:  // k_8_8_8_8
    case 1:  // k_8_8_8_8_GAMMA: the pixel shader writes PWL gamma (draw.cpp, gamma_targets)
      return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 2:   // k_2_10_10_10
    case 10:  // k_2_10_10_10_AS_10_10_10_10
      return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 3:   // k_2_10_10_10_FLOAT (7e3)
    case 12:  // k_2_10_10_10_FLOAT_AS_16_16_16_16: same EDRAM data, 16-bit blending
    case 7:   // k_16_16_16_16_FLOAT
      return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 4:
      return DXGI_FORMAT_R16G16_SNORM;  // k_16_16 (-32..32 on Xenos; scaled)
    case 5:
      return DXGI_FORMAT_R16G16B16A16_SNORM;  // k_16_16_16_16
    case 6:
      return DXGI_FORMAT_R16G16_FLOAT;
    case 14:
      return DXGI_FORMAT_R32_FLOAT;
    case 15:
      return DXGI_FORMAT_R32G32_FLOAT;
    default:
      return DXGI_FORMAT_UNKNOWN;
  }
}

// Rows of pixels the EDRAM holds from `base` for this surface (what a non-tiling guest could
// render); the host target is at least this tall so it rarely has to grow.
uint32_t EdramRows(uint32_t base, uint32_t pitch, uint32_t samples, bool wide) {
  const uint32_t sx = samples >= 4 ? 2 : 1, sy = samples >= 2 ? 2 : 1;
  const uint32_t tiles_x = std::max(1u, (pitch * sx * (wide ? 2 : 1) + 79) / 80);
  const uint32_t free_tiles = base < kEdramTiles ? kEdramTiles - base : 0;
  return (free_tiles / tiles_x) * 16 / sy;
}

// A surface's EDRAM layout: tiles of 80 dwords x 16 sample rows; a pixel takes 2 x 2 samples
// with 4x MSAA and 1 x 2 with 2x, and a 64bpp sample takes 2 dwords.
struct EdramGrid {
  uint32_t base;   // tile
  uint32_t pitch;  // tiles per row
  uint32_t dx;     // dwords per pixel
  uint32_t dy;     // sample rows per pixel
};

EdramGrid GridOf(const RenderTarget& rt) {
  EdramGrid g;
  g.base = rt.edram_base;
  g.dx = (rt.edram_samples >= 4 ? 2 : 1) * (!rt.depth && Is64bpp(rt.guest_format) ? 2 : 1);
  g.dy = rt.edram_samples >= 2 ? 2 : 1;
  g.pitch = std::max(1u, (rt.pitch * g.dx + 79) / 80);
  return g;
}

// Tiles [base, end) under a surface's first `rows` rows of pixels.
uint32_t GridEnd(const EdramGrid& g, uint32_t rows) {
  return g.base + (rows * g.dy + 15) / 16 * g.pitch;
}

// The EDRAM format a color format stores as (the _AS_ formats only change blending).
uint32_t StorageFormat(uint32_t color_format) {
  return color_format == 10 ? 2u : color_format == 12 ? 3u : color_format;
}

// Dword columns and sample rows on a tile grid (an EDRAM fill's rectangle, render_targets.h).
struct GridSpan {
  int64_t x0, x1, y0, y1;
};

// The spans of grid `g` that `s` on the grid at tile `base` with `pitch` covers: one on the
// same pitch at a whole number of rows from g's base, up to three (a row's tail, whole rows, a
// row's head) for whole tile rows on another pitch. 0 when it covers nothing of g, -1 when its
// shape does not map (part of a row on another pitch).
int32_t MapSpan(uint32_t base, uint32_t pitch, const GridSpan& s, const EdramGrid& g,
                GridSpan* out) {
  const int64_t d = int64_t(base) - int64_t(g.base);  // tiles
  const int64_t p = g.pitch;
  if (pitch == g.pitch && d % p == 0) {
    out[0] = {s.x0, s.x1, s.y0 + d / p * 16, s.y1 + d / p * 16};
    return 1;
  }
  if (s.x0 != 0 || s.x1 != int64_t(pitch) * 80 || s.y0 % 16 || s.y1 % 16) return -1;
  const int64_t a = std::max<int64_t>(d + s.y0 / 16 * pitch, 0);
  const int64_t b = d + s.y1 / 16 * pitch;
  if (b <= a) return 0;
  const int64_t ra = a / p, rb = b / p;
  if (ra == rb) {
    out[0] = {a % p * 80, b % p * 80, ra * 16, ra * 16 + 16};
    return 1;
  }
  int32_t n = 0;
  int64_t full = ra;
  if (a % p) {
    out[n++] = {a % p * 80, p * 80, ra * 16, ra * 16 + 16};
    ++full;
  }
  if (rb > full) out[n++] = {0, p * 80, full * 16, rb * 16};
  if (b % p) out[n++] = {0, b % p * 80, rb * 16, rb * 16 + 16};
  return n;
}

// A pending clear's rectangle: empty for the whole target.
bool IsWhole(const D3D12_RECT& r) { return r.right <= r.left || r.bottom <= r.top; }

bool Contains(const D3D12_RECT& outer, const D3D12_RECT& r) {
  return outer.left <= r.left && outer.top <= r.top && outer.right >= r.right &&
         outer.bottom >= r.bottom;
}

bool Intersects(const D3D12_RECT& a, const D3D12_RECT& b) {
  return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

// `n` rectangles in rt's guest pixels on its host resource, into `out`, without those that cover
// no host pixel; returns how many are left.
size_t ScaleRects(const RenderTarget& rt, const D3D12_RECT* rects, size_t n, D3D12_RECT* out) {
  size_t kept = 0;
  for (size_t i = 0; i < n; ++i) {
    const D3D12_RECT r = rt.scale.Rect(rects[i]);
    if (!IsWhole(r)) out[kept++] = r;
  }
  return kept;
}

// One clear call of `v` over `rects` (host pixels; none: the whole target).
void Record(CommandStream* list, RenderTarget* rt, const ClearValue& v, const D3D12_RECT* rects,
            UINT n) {
  if (rt->depth) {
    RenderTargets::Transition(list, rt, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    list->ClearDepthStencilView(rt->view, D3D12_CLEAR_FLAGS(v.flags), v.depth, v.stencil, n,
                                n ? rects : nullptr);
  } else {
    RenderTargets::Transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ClearRenderTargetView(rt->view, v.color, n, n ? rects : nullptr);
  }
}

}  // namespace

SurfaceRegs SurfaceRegsFromRegisters(const uint32_t* regs) {
  SurfaceRegs s;
  s.surface_info = regs[0x2000];
  s.color_info[0] = regs[0x2001];
  s.depth_info = regs[0x2002];
  s.color_info[1] = regs[0x2003];
  s.color_info[2] = regs[0x2004];
  s.color_info[3] = regs[0x2005];
  return s;
}

SurfaceRegs SurfaceRegsFromDevice(const uint8_t* base, uint32_t device) {
  const uint32_t b = device + kDevShadow2000;
  SurfaceRegs s;
  s.surface_info = Load32(base, b + 0 * 4);
  s.color_info[0] = Load32(base, b + 1 * 4);
  s.depth_info = Load32(base, b + 2 * 4);
  s.color_info[1] = Load32(base, b + 3 * 4);
  s.color_info[2] = Load32(base, b + 4 * 4);
  s.color_info[3] = Load32(base, b + 5 * 4);
  return s;
}

RenderTargets::RenderTargets() = default;
RenderTargets::~RenderTargets() = default;

bool RenderTargets::Initialize(ID3D12Device* device) {
  device_ = device;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  hd.NumDescriptors = kMaxRtvs + kNullRtvs;
  if (Failed(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)),
             "RT CreateDescriptorHeap(RTV)"))
    return false;
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  hd.NumDescriptors = kMaxViews;
  if (Failed(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsv_heap_)),
             "RT CreateDescriptorHeap(DSV)"))
    return false;
  rtv_stride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  dsv_stride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
  rtv_start_ = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
  for (uint32_t i = kMaxRtvs; i-- > 0;) free_rtv_.push_back(kNullRtvs + i);
  for (uint32_t i = kMaxViews; i-- > 0;) free_dsv_.push_back(i);
  // Null RTVs fill the gaps below the highest bound color target (D3D12 needs a descriptor in
  // every slot of OMSetRenderTargets; the sample count of a null view must match the others).
  for (uint32_t i = 0; i < kNullRtvs; ++i) {
    D3D12_RENDER_TARGET_VIEW_DESC v = {};
    v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    v.ViewDimension = i == 0 ? D3D12_RTV_DIMENSION_TEXTURE2D : D3D12_RTV_DIMENSION_TEXTURE2DMS;
    D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += size_t(i) * rtv_stride_;
    device->CreateRenderTargetView(nullptr, &v, h);
  }
  return true;
}

void RenderTargets::SetSceneScale(const RenderScale& scale) {
  scene_scale_ = scale;
  for (auto& [key, rt] : targets_)
    if (key >> kOverriddenKeyBit & 1) rt->scale = scale;
}

uint32_t RenderTargets::SupportedSamples(uint32_t want) const {
  std::vector<DXGI_FORMAT> formats = {DXGI_FORMAT_D24_UNORM_S8_UINT,
                                      DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
  for (uint32_t f = 0; f < 16; ++f)
    if (const DXGI_FORMAT d = ColorFormat(f); d != DXGI_FORMAT_UNKNOWN) formats.push_back(d);
  for (uint32_t n = want; n > 1; n >>= 1) {
    if (std::all_of(formats.begin(), formats.end(), [&](DXGI_FORMAT f) {
          D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q = {};
          q.Format = f;
          q.SampleCount = n;
          return SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS,
                                                        &q, sizeof(q))) &&
                 q.NumQualityLevels > 0;
        }))
      return n;
  }
  return 1;
}

uint32_t RenderTargets::AllocView(bool depth) {
  auto& list = depth ? free_dsv_ : free_rtv_;
  if (list.empty()) return UINT32_MAX;
  uint32_t i = list.back();
  list.pop_back();
  return i;
}

void RenderTargets::Retire(ComPtr<ID3D12Resource> resource, uint32_t view_index, bool depth) {
  if (resource || view_index != UINT32_MAX)
    retired_.push_back({std::move(resource), frame_fence_, view_index, depth});
}

bool RenderTargets::Create(RenderTarget* rt, uint32_t height, uint32_t width) {
  width = std::max({1u, rt->pitch, width});
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.Width = rt->size_scale.Extent(width, 0);
  d.Height = rt->size_scale.Extent(height, 1);
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.Format = rt->resource_format;
  d.SampleDesc.Count = rt->samples;
  d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  d.Flags =
      rt->depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  const D3D12_RESOURCE_STATES initial =
      rt->depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
  // A view of its own: the old one may be in calls the command stream has not made yet, which
  // read it then.
  const uint32_t view_index = AllocView(rt->depth);
  const bool srgb = rt->resource_format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
  const uint32_t srgb_view_index = srgb ? AllocView(false) : UINT32_MAX;
  if (view_index == UINT32_MAX || (srgb && srgb_view_index == UINT32_MAX)) {
    REXLOG_ERROR("ReXNative RT: out of {} views", rt->depth ? "depth" : "color");
    if (view_index != UINT32_MAX) (rt->depth ? free_dsv_ : free_rtv_).push_back(view_index);
    if (srgb_view_index != UINT32_MAX) free_rtv_.push_back(srgb_view_index);
    return false;
  }
  ComPtr<ID3D12Resource> res;
  HRESULT hr = device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initial, nullptr,
                                                IID_PPV_ARGS(&res));
  if (FAILED(hr)) {
    REXLOG_ERROR("ReXNative RT: CreateCommittedResource {}x{} fmt {} x{} failed: {:08X}", d.Width,
                 d.Height, int(d.Format), rt->samples, uint32_t(hr));
    (rt->depth ? free_dsv_ : free_rtv_).push_back(view_index);
    if (srgb_view_index != UINT32_MAX) free_rtv_.push_back(srgb_view_index);
    return false;
  }
  dbg::Name(res.Get(), "rt @{} {} {} {}x{} x{}", rt->edram_base, rt->depth ? "depth" : "color",
            rt->depth ? xenos::GetDepthRenderTargetFormatName(
                            xenos::DepthRenderTargetFormat(rt->guest_format))
                      : xenos::GetColorRenderTargetFormatName(
                            xenos::ColorRenderTargetFormat(rt->guest_format)),
            d.Width, d.Height, rt->samples);
  if (log_)
    std::fprintf(log_, "rt created %s base %u pitch %u x%u format %d %ux%u%s\n",
                 rt->depth ? "depth" : "color", rt->edram_base, rt->pitch, rt->samples,
                 int(rt->view_format), uint32_t(d.Width), d.Height, rt->resource ? " (grown)" : "");
  Retire(std::move(rt->resource), std::exchange(rt->view_index, view_index), rt->depth);
  Retire(nullptr, std::exchange(rt->srgb_view_index, srgb_view_index), false);
  rt->resource = std::move(res);
  rt->state = initial;
  rt->width = width;
  rt->height = height;
  rt->pending_count = 0;  // a grown target loses the old one's content
  if (rt->depth) {
    D3D12_DEPTH_STENCIL_VIEW_DESC v = {};
    v.Format = rt->view_format;
    v.ViewDimension =
        rt->samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
    rt->view = dsv_heap_->GetCPUDescriptorHandleForHeapStart();
    rt->view.ptr += size_t(rt->view_index) * dsv_stride_;
    device_->CreateDepthStencilView(rt->resource.Get(), &v, rt->view);
  } else {
    D3D12_RENDER_TARGET_VIEW_DESC v = {};
    v.Format = rt->view_format;
    v.ViewDimension =
        rt->samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
    rt->view = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    rt->view.ptr += size_t(rt->view_index) * rtv_stride_;
    device_->CreateRenderTargetView(rt->resource.Get(), &v, rt->view);
    rt->srgb_view = {};
    if (srgb) {
      v.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
      rt->srgb_view = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
      rt->srgb_view.ptr += size_t(rt->srgb_view_index) * rtv_stride_;
      device_->CreateRenderTargetView(rt->resource.Get(), &v, rt->srgb_view);
    }
  }
  return true;
}

RenderTarget* RenderTargets::Get(bool depth, uint32_t surface_info, uint32_t info,
                                 uint32_t height) {
  const uint32_t pitch = surface_info & 0x3FFF;
  const uint32_t edram_samples = SurfaceSamples(surface_info);
  const bool overridden = IsOverridden(surface_info);
  const uint32_t samples = HostSamples(surface_info);
  const uint32_t base = info & 0xFFF;
  DXGI_FORMAT resource, view, srv, stencil_srv = DXGI_FORMAT_UNKNOWN;
  uint32_t guest_format;
  bool wide = false;
  if (depth) {
    guest_format = (info >> 16) & 1;
    if (guest_format) {  // kD24FS8: 20e4 float depth, kept as 32-bit float on the host
      resource = DXGI_FORMAT_R32G8X24_TYPELESS;
      view = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
      srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
      stencil_srv = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    } else {  // kD24S8
      resource = DXGI_FORMAT_R24G8_TYPELESS;
      view = DXGI_FORMAT_D24_UNORM_S8_UINT;
      srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
      stencil_srv = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    }
  } else {
    guest_format = (info >> 16) & 0xF;
    view = ColorFormat(guest_format);
    if (view == DXGI_FORMAT_UNKNOWN) {
      REXNATIVE_LOG_FIRST(8, WARN, "ReXNative RT: unsupported color format {}", guest_format);
      return nullptr;
    }
    resource = srv = view;
    // Typeless, for the sRGB RTV next to the UNORM one (RenderTarget::srgb_view).
    if (view == DXGI_FORMAT_R8G8B8A8_UNORM) resource = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    wide = Is64bpp(guest_format);
  }
  if (pitch == 0) return nullptr;
  // An overridden target is not the guest one of the same surface's pitch and sample count.
  const uint64_t key = (uint64_t(depth) << 63) | (uint64_t(samples >> 1) << 60) |
                       (uint64_t(overridden) << kOverriddenKeyBit) | (uint64_t(base) << 44) |
                       (uint64_t(pitch) << 30) | uint64_t(view);
  GetMemo& memo = get_memo_[(key ^ (key >> 30) ^ (key >> 44) ^ (key >> 60)) & 15];
  const uint32_t want_width = WidthFor(pitch);
  if (memo.rt && memo.key == key && std::min(height, kMaxHeight) <= memo.rt->height &&
      want_width <= memo.rt->width) {
    memo.rt->guest_format = guest_format;
    memo.rt->last_frame = frame_;
    return memo.rt;
  }
  uint32_t want =
      std::max(std::min(height, kMaxHeight), EdramRows(base, pitch, edram_samples, wide));
  want = std::min((std::max(want, 8u) + 7) & ~7u, kMaxHeight);
  auto it = targets_.find(key);
  RenderTarget* rt;
  if (it == targets_.end()) {
    auto owned = std::make_unique<RenderTarget>();
    rt = owned.get();
    rt->depth = depth;
    rt->edram_base = base;
    rt->pitch = pitch;
    rt->samples = samples;
    rt->edram_samples = edram_samples;
    if (overridden) {
      rt->scale = scene_scale_;
      rt->size_scale = scene_size_scale_;
    } else if (pitch == ScenePitch()) {
      rt->scale = rt->size_scale = base_scale_;
    }
    rt->resource_format = resource;
    rt->view_format = view;
    rt->srv_format = srv;
    rt->stencil_srv_format = stencil_srv;
    rt->view_index = UINT32_MAX;
    if (!Create(rt, want, want_width)) return nullptr;
    targets_.emplace(key, std::move(owned));
  } else {
    rt = it->second.get();
    if (std::min(height, kMaxHeight) > rt->height || want_width > rt->width) {
      // Taller (or, for tiles side by side, wider) than anything this surface had: a new, larger
      // target. The old content is lost (not seen in PGR4's traces: every surface is created at
      // its EDRAM height or more; a tiled surface grows at its first BeginTiling clear).
      const uint32_t rows = std::max(want, rt->height);
      REXLOG_WARN("ReXNative RT: growing {} base {} pitch {} x{} from {}x{} to {}x{}",
                  depth ? "depth" : "color", base, pitch, samples, rt->width, rt->height,
                  want_width, rows);
      if (!Create(rt, rows, want_width)) return nullptr;
    }
  }
  rt->guest_format = guest_format;
  rt->last_frame = frame_;
  memo = {key, rt};
  return rt;
}

RenderTarget* RenderTargets::GetColor(const SurfaceRegs& regs, uint32_t index, uint32_t height) {
  return Get(false, regs.surface_info, regs.color_info[index & 3], height);
}

RenderTarget* RenderTargets::GetDepth(const SurfaceRegs& regs, uint32_t height) {
  return Get(true, regs.surface_info, regs.depth_info, height);
}

void RenderTargets::Transition(CommandStream* list, RenderTarget* rt, D3D12_RESOURCE_STATES state) {
  if (!rt || rt->state == state) return;
  D3D12_RESOURCE_BARRIER b = TransitionBarrier(rt->resource.Get(), rt->state, state);
  list->ResourceBarrier(1, &b);
  rt->state = state;
}

bool RenderTargets::Bind(CommandStream* list, const SurfaceRegs& regs, uint32_t color_mask,
                         bool depth_used, uint32_t height, BoundTargets* out) {
  *out = BoundTargets{};
  const uint32_t samples = HostSamples(regs.surface_info);
  out->samples = samples;
  out->width = UINT32_MAX;
  out->height = UINT32_MAX;
  if (state_lost_) {
    out->list_state_lost = true;
    state_lost_ = false;
  }
  D3D12_CPU_DESCRIPTOR_HANDLE null_rtv = rtv_start_;
  null_rtv.ptr += size_t(samples > 1) * rtv_stride_;
  for (uint32_t i = 0; i < 4; ++i) {
    out->rtv[i] = null_rtv;
    if (!(color_mask >> i & 1)) continue;
    RenderTarget* rt = GetColor(regs, i, height);
    if (!rt) return false;
    Transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (rt->fill_seq != fill_seq_) SyncEdram(list, rt);
    if (rt->pending_count) Flush(list, rt);
    if (!color_owner_.empty() && AliasColor(list, rt)) out->list_state_lost = true;
    NoteColorWrite(rt);
    out->color[i] = rt;
    out->rtv[i] = rt->view;
    out->color_count = i + 1;
    out->scale = rt->scale;
    out->width = std::min(out->width, rt->width);
    out->height = std::min(out->height, rt->height);
  }
  if (depth_used) {
    RenderTarget* rt = GetDepth(regs, height);
    if (!rt) return false;
    Transition(list, rt, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    if (rt->pending_count) Flush(list, rt);
    if (rt->edram_samples > 1 && AliasDepth(list, rt)) out->list_state_lost = true;
    rt->depth_seq = ++depth_seq_;
    out->depth = rt;
    out->dsv = rt->view;
    out->scale = rt->scale;
    out->width = std::min(out->width, rt->width);
    out->height = std::min(out->height, rt->height);
  }
  if (out->width == UINT32_MAX) out->width = out->height = 0;
  // The draw renders over these tiles (conservatively: its targets' rows above `height`).
  if (!fills_.empty()) {
    for (uint32_t i = 0; i < out->color_count; ++i)
      if (out->color[i]) DropFills(*out->color[i], height);
    if (out->depth) DropFills(*out->depth, height);
  }
  return true;
}

bool RenderTargets::DecodeClear(const uint8_t* base, const HookArgs& args, ClearCall* out) {
  ClearParams& p = out->p;
  auto read_rect = [&](uint32_t a) {
    // D3DRECT {x1, y1, x2, y2}, big-endian LONGs.
    D3D12_RECT r;
    r.left = LONG(int32_t(Load32(base, a)));
    r.top = LONG(int32_t(Load32(base, a + 4)));
    r.right = LONG(int32_t(Load32(base, a + 8)));
    r.bottom = LONG(int32_t(Load32(base, a + 12)));
    if (r.right > r.left && r.bottom > r.top) p.rects.push_back(r);
  };
  if (args.fn == HookFn::kClear) {
    // Clear(dev, Count r4, pRects r5, Flags r6, Color r7, Z f1, Stencil r9): Z takes r8's
    // argument slot (Clear passes r9 on to ClearF as its stencil).
    const uint32_t count = args.r[1], rects = args.r[2], color = args.r[4];
    p.flags = args.r[3];
    p.color[0] = float((color >> 16) & 0xFF) / 255.0f;
    p.color[1] = float((color >> 8) & 0xFF) / 255.0f;
    p.color[2] = float(color & 0xFF) / 255.0f;
    p.color[3] = float(color >> 24) / 255.0f;
    p.depth = float(args.f[0]);
    p.stencil = uint8_t(args.r[6]);
    if (rects)
      for (uint32_t i = 0; i < count && i < kMaxClearRects; ++i) read_rect(rects + i * 16);
    if (rects && count && p.rects.empty()) return false;  // only empty rectangles
  } else if (args.fn == HookFn::kClearF) {
    // ClearF(dev, Flags r4, pRect r5, pColor r6 (D3DVECTOR4), Z f1, Stencil r8): Z takes r7's
    // argument slot (sub_826D1250 reads the stencil from r8).
    p.flags = args.r[1];
    if (args.r[3])
      for (int i = 0; i < 4; ++i) p.color[i] = LoadFloat(base, args.r[3] + 4 * i);
    p.depth = float(args.f[0]);
    p.stencil = uint8_t(args.r[5]);
    if (args.r[2]) {
      read_rect(args.r[2]);
      if (p.rects.empty()) return false;
    }
    // Inside BeginTiling (fn_820EC610) the rectangle is the largest tile's extent at the EDRAM
    // base. Every tile starts from these values: the first from this clear, each later one
    // from the previous tile's resolve, which EndTiling clears with BeginTiling's color, Z and
    // stencil. The host surface holds all tiles, so it clears each of them.
    if (args.tiling == TilingCall::kBegin && !p.rects.empty()) {
      const uint32_t tiles = std::min(Load32(base, args.device + kDevTileCount), kMaxTiles);
      if (tiles) {
        p.edram_rects = std::move(p.rects);
        p.rects.clear();
        for (uint32_t i = 0; i < tiles; ++i) read_rect(args.device + kDevTileRects + 16 * i);
      }
    }
  } else {
    return false;
  }
  const uint32_t device = args.device;
  // The D3D's predicated tiling is on (BeginTiling set its tile count): a whole-surface clear
  // then is one tile's EDRAM, not the end of the tiling (RenderTarget::edram_rows).
  p.tiling = Load32(base, device + kDevTileCount) > 1;
  out->regs = SurfaceRegsFromDevice(base, device);
  uint32_t bound = 0;
  for (uint32_t i = 0; i < 4; ++i)
    if (Load32(base, device + kDevColorSurfaces + 4 * i)) bound |= 1u << i;
  out->bound_colors = bound;
  out->depth_bound = Load32(base, device + kDevDepthSurface) != 0;
  // The surfaces' height is not in the registers; the viewport bottom is the best hint
  // (PA_CL_VPORT_YSCALE 0x2111, YOFFSET 0x2112). Targets are at least their EDRAM height.
  const float ys = LoadFloat(base, device + kDevShadow2100 + 0x11 * 4);
  const float yo = LoadFloat(base, device + kDevShadow2100 + 0x12 * 4);
  float bottom = std::fabs(ys) + yo;
  uint32_t height =
      (bottom > 0.0f && bottom <= float(kMaxHeight)) ? uint32_t(std::ceil(bottom)) : 0;
  for (const D3D12_RECT& r : p.rects)
    height = std::max(height, uint32_t(std::max<LONG>(r.bottom, 0)));
  out->height = height;
  // Without rectangles the D3D's ClearF clears {0, 0, width, height} of the surface bound as
  // target 0 (the depth surface when none is): its own size, from the descriptor at +36
  // (width - 1 in bits 18-31, height - 1 in bits 3-17), not the viewport. Between BeginTiling
  // and EndTiling (TilingCall::kInside: the device's tile count stays set after EndTiling) the
  // GPU runs the clear for each tile, every tile at the EDRAM base: the host surface, all the
  // tiles side by side, is cleared whole for the calls after it in the tiling, but the EDRAM
  // below a tile's rows is never cleared, and a pass after the tiling sees what it held. The
  // Bureau clears the depth of its tiled G-buffer's 1280x256 surfaces as the tiling's last call,
  // then restores the top 256 rows from the resolved depth and counts on the rows below still
  // holding its depth prepass: cleared whole, its translucent draws (fog, the windows, the sky
  // outside) showed through the walls and the player there. So the tile's rows are cleared
  // now and the rest only if another call of the tiling comes (`rest_from`). The descriptor is
  // taken only when its width is the registers' pitch.
  if (p.rects.empty() && args.tiling == TilingCall::kInside) {
    uint32_t surface = Load32(base, device + kDevColorSurfaces);
    if (!surface) surface = Load32(base, device + kDevDepthSurface);
    const uint32_t size = surface ? Load32(base, surface + 36) : 0;
    const uint32_t w = (size >> 18) + 1, h = ((size >> 3) & 0x7FFF) + 1;
    if (size && w == (out->regs.surface_info & 0x3FFF) && h < height) {
      p.rects.push_back({0, 0, LONG(w), LONG(h)});
      p.surface_extent = true;
      out->rest_from = h;
      static std::atomic<uint32_t> logged{0};
      if (logged.fetch_add(1, std::memory_order_relaxed) < 4)
        REXLOG_INFO("ReXNative RT: a clear in predicated tiling of a {}x{} surface, the targets "
                    "{} rows: the rows below its own wait for the tiling's next call",
                    w, h, height);
    }
  }
  return true;
}

void RenderTargets::NoteTiledWidth(uint32_t pitch, uint32_t right) {
  right = std::min(right, 8192u);
  if (!pitch || right <= WidthFor(pitch)) return;
  tiled_width_[pitch] = right;
  REXLOG_INFO("ReXNative RT: a draw's tiles of pitch {} reach x {}: its surfaces are {} wide",
              pitch, right, right);
}

void RenderTargets::Clear(CommandStream* list, const SurfaceRegs& regs, uint32_t bound_colors,
                          bool depth_bound, uint32_t height, const ClearParams& p) {
  // What the clear leaves in the EDRAM, in pixels from the surface's base. A whole-surface
  // clear covers the rows of the call's height hint (the target itself may be taller).
  const std::vector<D3D12_RECT>& edram = p.edram_rects.empty() ? p.rects : p.edram_rects;
  // BeginTiling's clear (edram_rects set, rects the tiles): tiles side by side make the surface
  // wider than its pitch (WidthFor).
  // The same from a clear the game makes inside the tiling, its rectangle the whole screen past
  // the pitch: Catherine calls BeginTiling with D3DTILING_SKIP_FIRST_TILE_CLEAR (no clear of its
  // own) and then ClearF {0, 0, 1280, 720} on its two 2x MSAA tiles of 640x720, side by side
  // (pitch 640); the surface stayed 640 wide, every draw was cut at x 640 and the right tile's
  // resolve copied nothing: only the left half of the screen showed.
  if (!p.edram_rects.empty() || (p.tiling && !p.rects.empty())) {
    const uint32_t pitch = regs.surface_info & 0x3FFF;
    uint32_t right = 0;
    for (const D3D12_RECT& r : p.rects) right = std::max(right, uint32_t(std::max<LONG>(r.right, 0)));
    right = std::min(right, 8192u);
    if (pitch && right > WidthFor(pitch)) {
      tiled_width_[pitch] = right;
      REXLOG_INFO("ReXNative RT: tiles of pitch {} reach x {}: its surfaces are {} wide", pitch,
                  right, right);
    }
  }
  auto edram_rows = [&](const RenderTarget& rt) {
    if (edram.empty()) return height ? std::min(height, rt.height) : rt.height;
    uint32_t rows = 0;
    for (const D3D12_RECT& r : edram) rows = std::max(rows, uint32_t(std::max<LONG>(r.bottom, 0)));
    return rows;
  };
  for (uint32_t i = 0; i < 4; ++i) {
    if (!(p.flags >> i & 1) || !(bound_colors >> i & 1)) continue;
    RenderTarget* rt = GetColor(regs, i, height);
    if (!rt) continue;
    ClearValue v;
    v.flags = 1;
    std::memcpy(v.color, p.color, sizeof(v.color));
    // k_16_16 and k_16_16_16_16 hold -32..32 over the host's snorm -1..1: the pixel shader
    // writes them through a color_exp_bias 5 lower (draw.cpp), and a clear stores c / 32 as
    // well. Unscaled, Sega Rally Revo's velocity target, cleared to "no motion" each frame, came
    // back 32 times as far and its motion blur drew the title's logo as a trail of copies.
    // A D3D Clear is its quad's pixel shader output, which the target's color exponent bias
    // scales as any draw's (bits 20-25 of RB_COLOR_INFO): Forza Motorsport 4 clears its car's
    // shadow map (k_16_16, bias 5) to 1.0, its farthest depth, which without the bias came out
    // 32 times as near and put the whole of the map's square on the road in shadow. A resolve's
    // clear packs the EDRAM value itself (edram_value).
    if (rt->guest_format == 4 || rt->guest_format == 5) {
      const int32_t bias =
          p.edram_value ? 0 : int32_t(regs.color_info[i] << 6) >> 26;  // signed 6 bits at 20
      const float scale = std::ldexp(1.0f, bias - 5);
      for (float& c : v.color) c *= scale;
    }
    Defer(list, rt, v, p.rects);
    if (edram.empty()) {
      RecordFill(*rt, {0, 0, LONG(rt->pitch), LONG(edram_rows(*rt))}, v.color);
    } else {
      for (const D3D12_RECT& r : edram) RecordFill(*rt, r, v.color);
    }
    // Tiling begins at BeginTiling's clear and ends at a whole-surface clear made outside it (or
    // a resolve taller than the tiles: Resolver::Resolve); the clears inside it (the game's
    // whole-surface ones between BeginTiling and EndTiling, EndTiling's of a tile's rectangle)
    // leave it as it is: reset there, the second G-buffer target took the third's first-tile
    // clear in its second tile's rows before they were resolved (Overlord II: no normals below
    // row 368, a brighter lower half).
    if (!p.edram_rects.empty())
      rt->edram_rows = edram_rows(*rt);
    else if ((p.rects.empty() || p.surface_extent) && !p.tiling)
      rt->edram_rows = 0;
    rt->fill_seq = fill_seq_;
  }
  D3D12_CLEAR_FLAGS df = D3D12_CLEAR_FLAGS(0);
  if (p.flags & 0x10) df |= D3D12_CLEAR_FLAG_DEPTH;
  if (p.flags & 0x20) df |= D3D12_CLEAR_FLAG_STENCIL;
  if (df && depth_bound) {
    RenderTarget* rt = GetDepth(regs, height);
    if (rt) {
      ClearValue v;
      v.flags = df;
      v.depth = std::clamp(p.depth, 0.0f, 1.0f);
      v.stencil = p.stencil;
      Defer(list, rt, v, p.rects);
      if (df & D3D12_CLEAR_FLAG_DEPTH) {
        rt->depth_seq = ++depth_seq_;
        rt->clear_depth = v.depth;
      }
      if (!fills_.empty()) DropFills(*rt, edram_rows(*rt));
      if (p.edram_alias) {
        // The EDRAM the clear reaches, in rt's pixels (a tile's resolve clears at the base).
        std::vector<D3D12_RECT> at = edram;
        if (at.empty()) at.push_back({0, 0, LONG(rt->pitch), LONG(edram_rows(*rt))});
        ClearDepthAliases(list, *rt, v, at);
      }
    }
  }
}

void RenderTargets::ClearDepthAliases(CommandStream* list, const RenderTarget& src,
                                      const ClearValue& v, const std::vector<D3D12_RECT>& rects) {
  const EdramGrid g = GridOf(src);
  for (const auto& [key, a] : targets_) {
    if (!a->depth || a.get() == &src || a->view_format != src.view_format) continue;
    const EdramGrid ga = GridOf(*a);
    // src's pixels in a's: on the same tile pitch from the same base, dword columns and sample
    // rows are the grid's; on another pitch or base, a rectangle of whole tile rows clears that
    // run of tiles (LIMBO's 4x scene, tiled at pitch 320, resolves each tile with a depth clear
    // over the tiles its 1x pass at pitch 1280 tests the grass against).
    std::vector<D3D12_RECT> mapped;
    for (const D3D12_RECT& r : rects) {
      const GridSpan s = {int64_t(std::max<LONG>(r.left, 0)) * g.dx,
                          std::min<int64_t>(int64_t(std::max<LONG>(r.right, 0)) * g.dx,
                                            int64_t(g.pitch) * 80),
                          int64_t(std::max<LONG>(r.top, 0)) * g.dy,
                          int64_t(std::max<LONG>(r.bottom, 0)) * g.dy};
      if (s.x1 <= s.x0 || s.y1 <= s.y0) continue;
      GridSpan spans[3];
      const int32_t n = MapSpan(g.base, g.pitch, s, ga, spans);
      for (int32_t i = 0; i < n; ++i) {
        const GridSpan& m = spans[i];
        const int64_t x0 = (m.x0 + ga.dx - 1) / ga.dx, x1 = m.x1 / ga.dx;
        const int64_t y0 = (std::max<int64_t>(m.y0, 0) + ga.dy - 1) / ga.dy, y1 = m.y1 / ga.dy;
        if (x1 > x0 && y1 > y0) mapped.push_back({LONG(x0), LONG(y0), LONG(x1), LONG(y1)});
      }
    }
    if (mapped.empty() || mapped.size() > kMaxClearRects) continue;
    Defer(list, a.get(), v, mapped);
    if (v.flags & D3D12_CLEAR_FLAG_DEPTH) {
      a->depth_seq = ++depth_seq_;
      a->clear_depth = v.depth;
    }
    if (log_)
      std::fprintf(log_, "rt depth clear of base %u pitch %u x%u also into base %u pitch %u x%u\n",
                   src.edram_base, src.pitch, src.edram_samples, a->edram_base, a->pitch,
                   a->edram_samples);
  }
}

void RenderTargets::Defer(CommandStream* list, RenderTarget* rt, const ClearValue& v,
                          const std::vector<D3D12_RECT>& guest_rects) {
  D3D12_RECT rects[kMaxClearRects];
  const size_t count = ScaleRects(*rt, guest_rects.data(),
                                  std::min<size_t>(guest_rects.size(), kMaxClearRects), rects);
  // Rectangles too small to cover a host pixel clear nothing (an empty one would be all of it).
  if (!guest_rects.empty() && !count) return;
  DropCovered(rt, v.flags, rects, count);
  // Outside the rectangles the target shows what the EDRAM holds there.
  if (count && rt->fill_seq != fill_seq_) SyncEdram(list, rt);
  const size_t n = std::max<size_t>(count, 1);
  if (rt->pending_count + n > kMaxPendingClears) Flush(list, rt);
  if (n > kMaxPendingClears) {
    Record(list, rt, v, rects, UINT(count));
    return;
  }
  if (!count) {
    rt->pending[rt->pending_count++] = {v, {}};
  } else {
    for (size_t i = 0; i < count; ++i) rt->pending[rt->pending_count++] = {v, rects[i]};
  }
}

void RenderTargets::DropCovered(RenderTarget* rt, uint32_t flags, const D3D12_RECT* rects,
                                size_t n) {
  PendingClear* const begin = rt->pending.data();
  PendingClear* const end =
      std::remove_if(begin, begin + rt->pending_count, [&](const PendingClear& c) {
        if ((flags & c.value.flags) != c.value.flags) return false;
        if (!n) return true;
        return !IsWhole(c.rect) && std::any_of(rects, rects + n, [&](const D3D12_RECT& r) {
          return Contains(r, c.rect);
        });
      });
  const uint32_t kept = uint32_t(end - begin);
  if (log_ && kept != rt->pending_count)
    std::fprintf(log_, "rt pending clears of %s base %u pitch %u x%u: %u dropped\n",
                 rt->depth ? "depth" : "color", rt->edram_base, rt->pitch, rt->samples,
                 rt->pending_count - kept);
  rt->pending_count = kept;
}

void RenderTargets::Flush(CommandStream* list, RenderTarget* rt) {
  // Neighbours of one value (a tiled clear's tiles) go in one call.
  D3D12_RECT rects[kMaxPendingClears];
  uint32_t calls = 0;
  for (uint32_t i = 0; i < rt->pending_count; ++calls) {
    const PendingClear& first = rt->pending[i];
    UINT n = 0;
    if (IsWhole(first.rect)) {
      ++i;
    } else {
      for (; i < rt->pending_count && !IsWhole(rt->pending[i].rect) &&
             rt->pending[i].value == first.value;
           ++i)
        rects[n++] = rt->pending[i].rect;
    }
    Record(list, rt, first.value, rects, n);
  }
  if (!rt->depth && rt->pending_count) NoteColorWrite(rt);
  if (log_)
    std::fprintf(log_, "rt pending clears of %s base %u pitch %u x%u: %u recorded in %u calls\n",
                 rt->depth ? "depth" : "color", rt->edram_base, rt->pitch, rt->samples,
                 rt->pending_count, calls);
  rt->pending_count = 0;
}

void RenderTargets::PrepareRead(CommandStream* list, RenderTarget* rt, const D3D12_RECT& r) {
  if (!rt->depth) SyncEdram(list, rt);
  if (!rt->depth && !color_owner_.empty() && AliasColor(list, rt)) state_lost_ = true;
  const D3D12_RECT host = rt->scale.Rect(r);
  if (std::any_of(
          rt->pending.begin(), rt->pending.begin() + rt->pending_count,
          [&](const PendingClear& c) { return IsWhole(c.rect) || Intersects(c.rect, host); }))
    Flush(list, rt);
}

void RenderTargets::RecordFill(const RenderTarget& rt, const D3D12_RECT& r, const float color[4]) {
  const EdramGrid g = GridOf(rt);
  EdramFill f;
  f.base = g.base;
  f.pitch = g.pitch;
  f.x0 = uint32_t(std::max<LONG>(r.left, 0)) * g.dx;
  f.x1 = std::min(uint32_t(std::max<LONG>(r.right, 0)) * g.dx, g.pitch * 80);
  f.y0 = uint32_t(std::max<LONG>(r.top, 0)) * g.dy;
  f.y1 = uint32_t(std::max<LONG>(r.bottom, 0)) * g.dy;
  if (f.x1 <= f.x0 || f.y1 <= f.y0) return;
  f.format = StorageFormat(rt.guest_format);
  std::memcpy(f.color, color, sizeof(f.color));
  // Older fills inside this one are gone from the EDRAM: on the same grid, or anywhere in its
  // run of tiles when it covers whole tile rows.
  const bool whole_rows = f.x0 == 0 && f.x1 == f.pitch * 80 && f.y0 % 16 == 0 && f.y1 % 16 == 0;
  auto covered = [&](const EdramFill& o) {
    if (o.base == f.base && o.pitch == f.pitch)
      return o.x0 >= f.x0 && o.x1 <= f.x1 && o.y0 >= f.y0 && o.y1 <= f.y1;
    return whole_rows && o.first_tile() >= f.first_tile() && o.end_tile() <= f.end_tile();
  };
  fills_.erase(std::remove_if(fills_.begin(), fills_.end(), covered), fills_.end());
  if (fills_.size() >= kMaxFills) fills_.erase(fills_.begin());
  f.seq = ++fill_seq_;
  fills_.push_back(f);
}

void RenderTargets::DropFills(const RenderTarget& rt, uint32_t rows) {
  const EdramGrid g = GridOf(rt);
  const uint32_t begin = g.base, end = GridEnd(g, rows);
  fills_.erase(std::remove_if(fills_.begin(), fills_.end(),
                              [&](const EdramFill& f) {
                                return f.first_tile() < end && f.end_tile() > begin;
                              }),
               fills_.end());
}

void RenderTargets::SyncEdram(CommandStream* list, RenderTarget* rt) {
  const uint64_t since = rt->fill_seq;
  rt->fill_seq = fill_seq_;
  if (rt->depth || since == fill_seq_) return;
  const EdramGrid g = GridOf(*rt);
  // Its rows in the EDRAM: under predicated tiling only its tiles' (RenderTarget::edram_rows).
  const uint32_t rows = rt->edram_rows ? std::min(rt->edram_rows, rt->height) : rt->height;
  const uint32_t end = GridEnd(g, rows);
  const uint32_t format = StorageFormat(rt->guest_format);
  for (const EdramFill& f : fills_) {
    if (f.seq <= since || f.first_tile() >= end || f.end_tile() <= g.base) continue;
    if (f.format != format) {
      REXNATIVE_LOG_FIRST(
          4, INFO,
          "ReXNative RT: EDRAM fill of format {} at tile {} not applied to format {} at base {}",
          f.format, f.base, format, g.base);
      continue;
    }
    GridSpan spans[3];
    const int32_t n = MapSpan(f.base, f.pitch, {f.x0, f.x1, f.y0, f.y1}, g, spans);
    if (n < 0) {
      REXNATIVE_LOG_FIRST(
          4, INFO,
          "ReXNative RT: EDRAM fill at tile {} pitch {} ({}x{} dwords x rows) does not map onto "
          "base {} pitch {}",
          f.base, f.pitch, f.x1 - f.x0, f.y1 - f.y0, g.base, g.pitch);
      continue;
    }
    // The whole pixels inside each span, clipped to the target.
    D3D12_RECT guest[3], rects[3];
    UINT ng = 0;
    for (int32_t i = 0; i < n; ++i) {
      const GridSpan& s = spans[i];
      const int64_t x0 = (s.x0 + g.dx - 1) / g.dx, x1 = std::min<int64_t>(s.x1 / g.dx, rt->width);
      const int64_t y0 = (std::max<int64_t>(s.y0, 0) + g.dy - 1) / g.dy;
      const int64_t y1 = std::min<int64_t>(s.y1 / g.dy, rows);
      if (x1 > x0 && y1 > y0) guest[ng++] = {LONG(x0), LONG(y0), LONG(x1), LONG(y1)};
    }
    const UINT nr = UINT(ScaleRects(*rt, guest, ng, rects));
    if (!nr) continue;
    // The pending clears are older than the fill: those under it are never seen.
    if (rt->pending_count) {
      DropCovered(rt, 1, rects, nr);
      if (rt->pending_count) Flush(list, rt);
    }
    Transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ClearRenderTargetView(rt->view, f.color, nr, rects);
    if (log_)
      std::fprintf(log_,
                   "edram fill seq %llu at tile %u pitch %u color %g,%g,%g,%g applied to base %u "
                   "pitch %u x%u rows %ld-%ld (%u rects)\n",
                   (unsigned long long)f.seq, f.base, f.pitch, f.color[0], f.color[1], f.color[2],
                   f.color[3], g.base, g.pitch, rt->samples, rects[0].top, rects[nr - 1].bottom,
                   nr);
    REXNATIVE_LOG_FIRST(4, INFO,
                   "ReXNative RT: EDRAM fill at tile {} pitch {} (alpha {}) applied to base {} "
                   "pitch {} x{} rows {}-{}",
                   f.base, f.pitch, f.color[3], g.base, g.pitch, rt->samples, rects[0].top,
                   rects[nr - 1].bottom);
  }
}

namespace {

// RenderTargets::AliasDepth: a full-screen triangle whose pixel shader runs once per sample of
// the MSAA target and writes the depth the 1x source holds for that sample.
constexpr char kAliasDepthHlsl[] = R"(
cbuffer AliasDepth : register(b0) {
  float2 dst_to_guest;  // host pixel of the target -> its guest pixel
  float2 src_scale;     // guest pixel of the source -> host pixel
  uint2 step;           // source pixels per target pixel: (2, 2) for 4x, (1, 2) for 2x
  uint2 pad;
};
#ifdef SOURCE_MS
Texture2DMS<float> source : register(t0);
#else
Texture2D<float> source : register(t0);
#endif
float4 vs(uint id : SV_VertexID) : SV_Position {
  float2 uv = float2((id << 1) & 2, id & 2);
  return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float ps(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Depth {
  uint2 g = uint2(pos.xy * dst_to_guest);
  uint2 sub = step.x > 1 ? uint2(s & 1, s >> 1) : uint2(0, s);
  uint2 h = uint2((float2(g * step + min(sub, step - 1)) + 0.5) * src_scale);
#ifdef SOURCE_MS
  return source.Load(h, 0);
#else
  return source.Load(int3(h, 0));
#endif
}
)";

constexpr uint32_t kAliasHeapSize = 64;  // SRVs used in turn; a few copies a frame at most

// AliasColor's pixel shaders: the source pixel as the 32-bit word the EDRAM holds (SRC_KIND),
// that word as the target's format (DST_KIND). Kinds: 0 8_8_8_8 (red in bits 0-7), 1 2_10_10_10
// (red in bits 0-9, alpha 30-31), 2 2_10_10_10_FLOAT (7e3 channels, ReXGlue's xenos.cc
// Float32To7e3 / Float7e3To32).
constexpr char kAliasColorHlsl[] = R"(
cbuffer AliasColor : register(b0) {
  float2 dst_to_guest;  // host pixel of the target -> its guest pixel
  float2 src_scale;     // guest pixel of the source -> host pixel
  // Source pixels per target pixel: (1, 1) across formats; across MSAA (a 1x source under an
  // MSAA target) (2, 2) for 4x, (1, 2) for 2x, each sample of the target a pixel of the source.
  uint2 step;
  uint2 pad;
};
#ifdef SOURCE_MS
Texture2DMS<float4> source : register(t0);
#else
Texture2D<float4> source : register(t0);
#endif
uint F32To7e3(float f) {
  uint u = asuint(clamp(f, 0.0, 31.875));
  uint b;
  if (u < 0x3E800000u) {
    b = (0x800000u | (u & 0x7FFFFFu)) >> min(125u - (u >> 23), 24u);
  } else {
    b = u + 0xC2000000u;
  }
  return ((b + 0x7FFFu + ((b >> 16) & 1u)) >> 16) & 0x3FFu;
}
float F7e3To32(uint v) {
  v &= 0x3FFu;
  if (v == 0u) return 0.0;
  int m = int(v & 0x7Fu), e = int(v >> 7);
  if (e == 0) {
    int lz = 7 - int(firstbithigh(uint(m)));  // leading zeros in the 8-bit field
    e = 1 - lz;
    m = (m << lz) & 0x7F;
  }
  return asfloat(uint(e + 124) << 23 | uint(m) << 16);
}
uint Unorm(float v, float m) { return uint(round(saturate(v) * m)); }
float4 ps(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target {
  uint2 g = uint2(pos.xy * dst_to_guest);
  if (step.y > 1) {
    uint2 sub = step.x > 1 ? uint2(s & 1, s >> 1) : uint2(0, s);
    g = g * step + min(sub, step - 1);
  }
  uint2 h = uint2((float2(g) + 0.5) * src_scale);
#ifdef SOURCE_MS
  float4 c = source.Load(h, s);
#else
  float4 c = source.Load(int3(h, 0));
#endif
#if SRC_KIND == 0
  uint w = Unorm(c.r, 255.0) | Unorm(c.g, 255.0) << 8 | Unorm(c.b, 255.0) << 16 |
           Unorm(c.a, 255.0) << 24;
#elif SRC_KIND == 1
  uint w = Unorm(c.r, 1023.0) | Unorm(c.g, 1023.0) << 10 | Unorm(c.b, 1023.0) << 20 |
           Unorm(c.a, 3.0) << 30;
#else
  uint w = F32To7e3(c.r) | F32To7e3(c.g) << 10 | F32To7e3(c.b) << 20 | Unorm(c.a, 3.0) << 30;
#endif
#if DST_KIND == 0
  return float4(w & 0xFFu, (w >> 8) & 0xFFu, (w >> 16) & 0xFFu, w >> 24) / 255.0;
#elif DST_KIND == 1
  return float4(float3(w & 0x3FFu, (w >> 10) & 0x3FFu, (w >> 20) & 0x3FFu) / 1023.0,
                float(w >> 30) / 3.0);
#else
  return float4(F7e3To32(w), F7e3To32(w >> 10), F7e3To32(w >> 20), float(w >> 30) / 3.0);
#endif
}
)";

// The 32-bit guest color formats (xenos::ColorRenderTargetFormat) AliasColor converts between:
// 0 8_8_8_8 and its _GAMMA variant, 1 2_10_10_10 and its _AS_10_10_10_10 variant, 2
// 2_10_10_10_FLOAT (7e3) and its _AS_16_16_16_16 variant; -1 the others.
int AliasKind(uint32_t f) {
  switch (f) {
    case 0: case 1: return 0;
    case 2: case 10: return 1;
    case 3: case 12: return 2;
    default: return -1;
  }
}

}  // namespace

bool RenderTargets::InitAliasDepth() {
  if (alias_init_) return alias_ok_;
  alias_init_ = true;
  const pD3DCompile compile = D3DCompiler();
  if (!compile) return false;
  ComPtr<ID3DBlob> err;
  const D3D_SHADER_MACRO ms[] = {{"SOURCE_MS", "1"}, {nullptr, nullptr}};
  if (FAILED(compile(kAliasDepthHlsl, sizeof(kAliasDepthHlsl) - 1, "alias_depth", nullptr,
                     nullptr, "vs", "vs_5_1", 0, 0, &alias_vs_, &err)) ||
      FAILED(compile(kAliasDepthHlsl, sizeof(kAliasDepthHlsl) - 1, "alias_depth", nullptr,
                     nullptr, "ps", "ps_5_1", 0, 0, &alias_ps_[0], &err)) ||
      FAILED(compile(kAliasDepthHlsl, sizeof(kAliasDepthHlsl) - 1, "alias_depth", ms, nullptr,
                     "ps", "ps_5_1", 0, 0, &alias_ps_[1], &err))) {
    REXLOG_ERROR("ReXNative RT: depth alias shader: {}",
                 err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
    return false;
  }
  D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants = {0, 0, 8};
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[1].DescriptorTable = {1, &range};
  params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_SIGNATURE_DESC rs = {2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob;
  if (Failed(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err),
             "RT depth alias root signature serialize") ||
      Failed(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(&alias_rs_)),
             "RT depth alias root signature"))
    return false;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kAliasHeapSize,
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (Failed(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&alias_heap_)),
             "RT depth alias heap"))
    return false;
  alias_srv_stride_ =
      device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  alias_ok_ = true;
  return true;
}

bool RenderTargets::AliasDepth(CommandStream* list, RenderTarget* rt) {
  const uint32_t step_x = rt->edram_samples >= 4 ? 2 : 1, step_y = 2;
  // The 1x depth target at the same base whose pixels are rt's samples, written since rt was.
  RenderTarget* src = nullptr;
  for (const auto& [key, a] : targets_) {
    if (!a->depth || a.get() == rt || a->edram_base != rt->edram_base || a->edram_samples != 1 ||
        a->pitch != rt->pitch * step_x || a->view_format != rt->view_format ||
        a->depth_seq <= rt->depth_seq || (src && a->depth_seq <= src->depth_seq))
      continue;
    src = a.get();
  }
  if (!src || !DepthPass(list, src, rt, step_x, step_y)) return false;
  REXNATIVE_LOG_FIRST(4, INFO,
                      "ReXNative RT: depth of the 1x surface at base {} pitch {} copied into the "
                      "{}x MSAA surface over it (pitch {}): EDRAM aliasing",
                      src->edram_base, src->pitch, rt->edram_samples, rt->pitch);
  if (log_)
    std::fprintf(log_, "rt depth alias: base %u pitch %u -> pitch %u x%u\n", src->edram_base,
                 src->pitch, rt->pitch, rt->edram_samples);
  return true;
}

bool RenderTargets::CopyDepth(CommandStream* list, RenderTarget* src, RenderTarget* dst) {
  if (!src || !dst || src == dst || !src->depth || !dst->depth || src->samples != 1) return false;
  Transition(list, dst, D3D12_RESOURCE_STATE_DEPTH_WRITE);
  if (dst->pending_count) Flush(list, dst);
  if (!DepthPass(list, src, dst, 1, 1)) return false;
  dst->depth_seq = ++depth_seq_;
  if (log_)
    std::fprintf(log_, "rt depth copy: base %u pitch %u (scene) -> full-size target\n",
                 dst->edram_base, dst->pitch);
  return true;
}

bool RenderTargets::DepthPass(CommandStream* list, RenderTarget* src, RenderTarget* rt,
                              uint32_t step_x, uint32_t step_y) {
  if (!InitAliasDepth()) return false;
  const bool source_ms = src->samples > 1;
  const uint32_t pso_key = uint32_t(rt->view_format) << 8 | rt->samples << 1 | source_ms;
  ComPtr<ID3D12PipelineState>& pso = alias_pso_[pso_key];
  if (!pso) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = alias_rs_.Get();
    d.VS = {alias_vs_->GetBufferPointer(), alias_vs_->GetBufferSize()};
    d.PS = {alias_ps_[source_ms]->GetBufferPointer(), alias_ps_[source_ms]->GetBufferSize()};
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.DepthStencilState.DepthEnable = TRUE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.DSVFormat = rt->view_format;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.SampleDesc.Count = rt->samples;
    if (Failed(device_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)),
               "RT depth alias pipeline")) {
      alias_pso_.erase(pso_key);
      return false;
    }
  }
  // The source's depth plane, readable by the pixel shader.
  Transition(list, src, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.Format = src->srv_format;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  if (source_ms) {
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
  } else {
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
  }
  const uint32_t slot = alias_heap_next_++ % kAliasHeapSize;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = alias_heap_->GetCPUDescriptorHandleForHeapStart();
  cpu.ptr += size_t(slot) * alias_srv_stride_;
  D3D12_GPU_DESCRIPTOR_HANDLE gpu = alias_heap_->GetGPUDescriptorHandleForHeapStart();
  gpu.ptr += uint64_t(slot) * alias_srv_stride_;
  device_->CreateShaderResourceView(src->resource.Get(), &sd, cpu);

  const D3D12_RESOURCE_DESC desc = rt->resource->GetDesc();
  struct Constants {
    float dst_to_guest[2], src_scale[2];
    uint32_t step[2], pad[2];
  };
  const Constants c = {{1.0f / rt->scale.factor(0), 1.0f / rt->scale.factor(1)},
                       {src->scale.factor(0), src->scale.factor(1)},
                       {step_x, step_y},
                       {0, 0}};
  ID3D12DescriptorHeap* heap = alias_heap_.Get();
  list->SetDescriptorHeaps(1, &heap);
  list->SetGraphicsRootSignature(alias_rs_.Get());
  list->Call([c](CommandStream::List* l) { l->SetGraphicsRoot32BitConstants(0, 8, &c, 0); });
  list->SetGraphicsRootDescriptorTable(1, gpu);
  list->SetPipelineState(pso.Get());
  list->OMSetRenderTargets(0, nullptr, FALSE, &rt->view);
  const D3D12_VIEWPORT vp = {0.0f, 0.0f, float(desc.Width), float(desc.Height), 0.0f, 1.0f};
  const D3D12_RECT sc = {0, 0, LONG(desc.Width), LONG(desc.Height)};
  list->RSSetViewports(1, &vp);
  list->RSSetScissorRects(1, &sc);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->DrawInstanced(3, 1, 0, 0);
  return true;
}

bool RenderTargets::InitAliasColor() {
  if (alias_color_init_) return alias_color_ok_;
  alias_color_init_ = true;
  if (!InitAliasDepth()) return false;  // its root signature, vertex shader and SRV heap
  const pD3DCompile compile = D3DCompiler();
  if (!compile) return false;
  static const char* const kKinds[3] = {"0", "1", "2"};
  for (int from = 0; from < 3; ++from) {
    for (int to = 0; to < 3; ++to) {
      for (int ms = 0; ms < 2; ++ms) {
        D3D_SHADER_MACRO m[4] = {{"SRC_KIND", kKinds[from]}, {"DST_KIND", kKinds[to]}};
        if (ms) m[2] = {"SOURCE_MS", "1"};
        ComPtr<ID3DBlob> err;
        if (FAILED(compile(kAliasColorHlsl, sizeof(kAliasColorHlsl) - 1, "alias_color", m,
                           nullptr, "ps", "ps_5_1", 0, 0, &alias_color_ps_[from][to][ms],
                           &err))) {
          REXLOG_ERROR("ReXNative RT: color alias shader: {}",
                       err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
          return false;
        }
      }
    }
  }
  alias_color_ok_ = true;
  return true;
}

bool RenderTargets::AliasColor(CommandStream* list, RenderTarget* rt) {
  // Across formats: the target last written at rt's base, pitch and MSAA.
  RenderTarget* src = nullptr;
  if (const auto owner = color_owner_.find(OwnerKey(*rt)); owner != color_owner_.end()) {
    RenderTarget* o = owner->second;
    if (o != rt && o->color_seq > rt->color_seq && o->samples == rt->samples &&
        AliasKind(o->guest_format) >= 0 && AliasKind(rt->guest_format) >= 0 &&
        AliasKind(o->guest_format) != AliasKind(rt->guest_format))
      src = o;
  }
  // Across MSAA: an MSAA target over a 1x one at its base, whose pixels are its samples (the 1x
  // surface twice as wide for 4x), written since rt and since the other.
  uint32_t step_x = 1, step_y = 1;
  if (rt->edram_samples > 1) {
    const uint32_t sx = rt->edram_samples >= 4 ? 2 : 1;
    const uint64_t key = uint64_t(rt->edram_base) | uint64_t(rt->pitch * sx) << 20 | 1ull << 40;
    if (const auto owner = color_owner_.find(key); owner != color_owner_.end()) {
      RenderTarget* o = owner->second;
      if (o != rt && o->color_seq > rt->color_seq && (!src || o->color_seq > src->color_seq) &&
          o->samples == 1 && AliasKind(o->guest_format) >= 0 &&
          AliasKind(rt->guest_format) >= 0) {
        src = o;
        step_x = sx;
        step_y = 2;
      }
    }
  }
  if (!src) return false;
  const int from = AliasKind(src->guest_format), to = AliasKind(rt->guest_format);
  if (src->pending_count) Flush(list, src);
  if (!ColorPass(list, src, rt, from, to, step_x, step_y)) return false;
  NoteColorWrite(rt);
  if (step_y == 1) {
    rt->converted_from = src;
    rt->converted_seq = rt->color_seq;
  }
  REXNATIVE_LOG_FIRST(4, INFO,
                      "ReXNative RT: color at base {} pitch {} x{} read as guest format {} after "
                      "format {} at pitch {} x{}: EDRAM bits converted",
                      rt->edram_base, rt->pitch, rt->edram_samples, rt->guest_format,
                      src->guest_format, src->pitch, src->edram_samples);
  if (log_)
    std::fprintf(log_, "rt color alias: base %u pitch %u x%u format %u -> pitch %u x%u format %u\n",
                 rt->edram_base, src->pitch, src->edram_samples, src->guest_format, rt->pitch,
                 rt->edram_samples, rt->guest_format);
  return true;
}

bool RenderTargets::ConvertColor(CommandStream* list, RenderTarget* src, uint32_t src_format,
                                 RenderTarget* dst, uint32_t dst_format) {
  const int from = AliasKind(src_format), to = AliasKind(dst_format);
  if (from < 0 || to < 0 || from == to || src->samples != 1 || dst->samples != 1) return false;
  if (!ColorPass(list, src, dst, from, to, 1, 1)) return false;
  state_lost_ = true;
  return true;
}

bool RenderTargets::ColorPass(CommandStream* list, RenderTarget* src, RenderTarget* rt, int from,
                              int to, uint32_t step_x, uint32_t step_y) {
  if (!InitAliasColor()) return false;
  const bool source_ms = src->samples > 1;
  const uint32_t pso_key = uint32_t(rt->view_format) << 16 | rt->samples << 8 | from << 4 |
                           to << 1 | uint32_t(source_ms);
  ComPtr<ID3D12PipelineState>& pso = alias_color_pso_[pso_key];
  if (!pso) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = alias_rs_.Get();
    d.VS = {alias_vs_->GetBufferPointer(), alias_vs_->GetBufferSize()};
    ID3DBlob* ps = alias_color_ps_[from][to][source_ms].Get();
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rt->view_format;
    d.SampleDesc.Count = rt->samples;
    if (Failed(device_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)),
               "RT color alias pipeline"))
      return false;
  }
  Transition(list, src, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  Transition(list, rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
  D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.Format = src->srv_format;
  sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  if (source_ms) {
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
  } else {
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
  }
  const uint32_t slot = alias_heap_next_++ % kAliasHeapSize;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = alias_heap_->GetCPUDescriptorHandleForHeapStart();
  cpu.ptr += size_t(slot) * alias_srv_stride_;
  D3D12_GPU_DESCRIPTOR_HANDLE gpu = alias_heap_->GetGPUDescriptorHandleForHeapStart();
  gpu.ptr += uint64_t(slot) * alias_srv_stride_;
  device_->CreateShaderResourceView(src->resource.Get(), &sd, cpu);
  struct Constants {
    float dst_to_guest[2], src_scale[2];
    uint32_t step[2], pad[2];
  };
  const Constants k = {{1.0f / rt->scale.factor(0), 1.0f / rt->scale.factor(1)},
                       {src->scale.factor(0), src->scale.factor(1)},
                       {step_x, step_y},
                       {0, 0}};
  // The rows both hold, at rt's scale.
  const uint32_t w = rt->scale.Extent(std::min(rt->width, src->width / step_x), 0);
  const uint32_t hgt = rt->scale.Extent(std::min(rt->height, src->height / step_y), 1);
  ID3D12DescriptorHeap* heap = alias_heap_.Get();
  list->SetDescriptorHeaps(1, &heap);
  list->SetGraphicsRootSignature(alias_rs_.Get());
  list->Call([k](CommandStream::List* l) { l->SetGraphicsRoot32BitConstants(0, 8, &k, 0); });
  list->SetGraphicsRootDescriptorTable(1, gpu);
  list->SetPipelineState(pso.Get());
  list->OMSetRenderTargets(1, &rt->view, FALSE, nullptr);
  const D3D12_VIEWPORT vp = {0.0f, 0.0f, float(w), float(hgt), 0.0f, 1.0f};
  const D3D12_RECT sc = {0, 0, LONG(w), LONG(hgt)};
  list->RSSetViewports(1, &vp);
  list->RSSetScissorRects(1, &sc);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->DrawInstanced(3, 1, 0, 0);
  return true;
}

RenderScale RenderTargets::ScreenScale() const {
  const uint32_t pitch = ScenePitch();
  const RenderTarget* best = nullptr;
  for (const auto& [key, rt] : targets_) {
    if ((key >> kOverriddenKeyBit & 1) || rt->depth || rt->pitch != pitch || rt->edram_samples != 1)
      continue;
    if (!best || rt->last_frame > best->last_frame) best = rt.get();
  }
  return best ? best->scale : base_scale_;
}

void RenderTargets::BeginFrame(uint64_t frame, uint64_t frame_fence, uint64_t completed_fence) {
  frame_ = frame;
  frame_fence_ = frame_fence;
  retired_.erase(std::remove_if(retired_.begin(), retired_.end(),
                                [&](const Retired& r) {
                                  if (r.fence > completed_fence) return false;
                                  if (r.view_index != UINT32_MAX)
                                    (r.depth ? free_dsv_ : free_rtv_).push_back(r.view_index);
                                  return true;
                                }),
                 retired_.end());
  for (auto it = targets_.begin(); it != targets_.end();) {
    RenderTarget* rt = it->second.get();
    if (rt->last_frame + kMaxAge < frame) {
      // Last used kMaxAge frames ago: no list in flight references it, but retire it with the
      // current fence anyway (cheap) so the rule is the same everywhere.
      if (log_)
        std::fprintf(log_, "rt dropped %s base %u pitch %u x%u (last used frame %llu)\n",
                     rt->depth ? "depth" : "color", rt->edram_base, rt->pitch, rt->samples,
                     (unsigned long long)rt->last_frame);
      Retire(std::move(rt->resource), rt->view_index, rt->depth);
      Retire(nullptr, rt->srgb_view_index, false);
      if (auto o = color_owner_.find(OwnerKey(*rt)); o != color_owner_.end() && o->second == rt)
        color_owner_.erase(o);
      if (last_owner_ == rt) last_owner_ = nullptr;
      for (auto& [k, other] : targets_)
        if (other->converted_from == rt) other->converted_from = nullptr;
      it = targets_.erase(it);
      for (GetMemo& m : get_memo_) m = {};
    } else {
      ++it;
    }
  }
}

}  // namespace rexnative
