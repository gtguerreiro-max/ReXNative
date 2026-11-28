#include "frame_signature.h"

#include "clock.h"
#include "command_stream.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <thread>

REXCVAR_DECLARE(bool, rexnative_journal);
REXCVAR_DEFINE_INT32(rexnative_journal_thumbs, 150, "ReXNative",
                     "Thumbnails (256x144) of this many of the last frames kept on the GPU for a "
                     "snapshot (frame_signature.h, 147 KB each; 0: none, the tile signature only)")
    .range(0, 600)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rexnative::present_debug {
namespace {

constexpr char kHlsl[] = R"(
Texture2D<float4> src : register(t0);
RWByteAddressBuffer tiles : register(u0);
RWByteAddressBuffer thumbs : register(u1);
cbuffer C : register(b0) {
  uint width, height, tile_offset, thumb_offset, thumb_on;
};
groupshared float3 g_sum[64];
groupshared float g_min[64], g_max[64];
groupshared float g_n[64];
// One tap of a thread's block: the pixel (x0 + i * sx, y0 + j * sy) when it is in the block.
#define TAP(i, j)                                                                            \
  {                                                                                          \
    const uint x = x0 + i * sx, y = y0 + j * sy;                                             \
    const float in_block = (x < x1 && y < y1) ? 1.0 : 0.0;                                   \
    const float3 c = saturate(src.Load(int3(min(x, width - 1), min(y, height - 1), 0)).rgb); \
    const float l = dot(c, float3(0.299, 0.587, 0.114));                                     \
    sum += c * in_block;                                                                     \
    n += in_block;                                                                           \
    mn = min(mn, lerp(1.0, l, in_block));                                                    \
    mx = max(mx, l * in_block);                                                              \
  }
#define ROW(j) TAP(0, j) TAP(1, j) TAP(2, j) TAP(3, j) TAP(4, j) TAP(5, j)
// A group a tile (32 x 18), a thread a thumbnail pixel (256 x 144) and its block of the image (5 x 5
// at 1280 x 720), read in a fixed 6 x 6 grid written out (straight-line code: every load of a thread
// is in flight at once; a loop over the block's own size issued them one after the other, 0.8 ms on
// the Steam Deck, and nested [unroll] loops hung the HLSL compiler under Proton). A block wider or
// taller than 6 (a front buffer over 1536 x 864) is read every sx or sy pixels.
[numthreads(8, 8, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
  const uint px = gid.x * 8 + tid.x, py = gid.y * 8 + tid.y;
  const uint x0 = min(px * width / 256, width - 1), y0 = min(py * height / 144, height - 1);
  const uint x1 = max((px + 1) * width / 256, x0 + 1), y1 = max((py + 1) * height / 144, y0 + 1);
  const uint sx = (x1 - x0 + 5) / 6, sy = (y1 - y0 + 5) / 6;
  float3 sum = 0;
  float mn = 1, mx = 0, n = 0;
  ROW(0) ROW(1) ROW(2) ROW(3) ROW(4) ROW(5)
  if (thumb_on != 0) {
    const uint3 b = uint3(saturate(sum / n) * 255.0 + 0.5);
    thumbs.Store(thumb_offset + (py * 256 + px) * 4, b.r | (b.g << 8) | (b.b << 16));
  }
  g_sum[gi] = sum;
  g_min[gi] = mn;
  g_max[gi] = mx;
  g_n[gi] = n;
  GroupMemoryBarrierWithGroupSync();
  [unroll] for (uint s = 32; s > 0; s >>= 1) {
    if (gi < s) {
      g_sum[gi] += g_sum[gi + s];
      g_min[gi] = min(g_min[gi], g_min[gi + s]);
      g_max[gi] = max(g_max[gi], g_max[gi + s]);
      g_n[gi] += g_n[gi + s];
    }
    GroupMemoryBarrierWithGroupSync();
  }
  if (gi == 0) {
    const uint3 q = uint3(saturate(g_sum[0] / g_n[0]) * 65280.0 + 0.5);
    const uint lo = uint(g_min[0] * 255.0 + 0.5), hi = uint(g_max[0] * 255.0 + 0.5);
    tiles.Store2(tile_offset + (gid.y * 32 + gid.x) * 8,
                 uint2(q.r | (q.g << 16), q.b | (lo << 16) | (hi << 24)));
  }
}
)";

constexpr uint32_t kTileBytes = FrameSignature::kTiles * 8;
constexpr uint32_t kThumbBytes = FrameSignature::kThumbW * FrameSignature::kThumbH * 4;
constexpr uint32_t kSrvSlots = 8;  // rotated: frames in flight read theirs

struct SlotInfo {
  uint64_t frame = 0, t_us = 0;
  uint32_t size = 0;  // width << 16 | height
  FrameSignature::Kind kind = FrameSignature::kNative8888;
};

// tiles.bin and thumbs.bin: a header, then per frame a FrameHeader and its data.
struct FileHeader {
  char magic[8];
  uint32_t a, b, count, reserved;  // tiles: kTilesX, kTilesY; thumbs: kThumbW, kThumbH
};
struct FrameHeader {
  uint64_t frame, t_us;
  uint32_t size, kind;
};

}  // namespace

struct FrameSignature::State {
  ComPtr<ID3D12RootSignature> signature;
  ComPtr<ID3D12PipelineState> pso;
  ComPtr<ID3D12DescriptorHeap> heap;
  uint32_t stride = 0, srv_next = 0;
  ComPtr<ID3D12Resource> tiles, thumbs;
  uint32_t thumb_slots = 0;
  uint64_t recorded = 0;  // frames written into the rings
  std::vector<SlotInfo> tile_info = std::vector<SlotInfo>(kTileSlots);
  std::vector<SlotInfo> thumb_info;
  // A dump in flight: its readback copy, the frame it was recorded in, and what to write.
  struct Pending {
    ComPtr<ID3D12Resource> readback;
    uint64_t fence = 0;
    std::filesystem::path dir;
    Shade shade;
    std::vector<SlotInfo> tiles, thumbs;  // oldest first, in the readback in that order
  };
  std::unique_ptr<Pending> pending;
  std::thread writer;

  ~State() {
    if (writer.joinable()) writer.join();
  }
};

FrameSignature::FrameSignature() = default;
FrameSignature::~FrameSignature() = default;

bool FrameSignature::Initialize(ID3D12Device* device) {
  if (!REXCVAR_GET(rexnative_journal)) return false;
  auto s = std::make_unique<State>();
  const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0}};
  D3D12_ROOT_PARAMETER params[3] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable = {1, &ranges[0]};
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[1].DescriptorTable = {1, &ranges[1]};
  params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[2].Constants = {0, 0, 5};
  const D3D12_ROOT_SIGNATURE_DESC rs = {3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob, err, code;
  const pD3DCompile compile = D3DCompiler();
  constexpr char kName[] = "rexnative_frame_signature.hlsl";
  if (!compile || FAILED(compile(kHlsl, sizeof(kHlsl) - 1, kName, nullptr, nullptr, "main",
                                 "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
    REXLOG_ERROR("ReXNative journal: {}: {}", kName,
                 err ? static_cast<const char*>(err->GetBufferPointer()) : "no compiler");
    return false;
  }
  if (Failed(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err),
             "frame signature root signature serialize") ||
      Failed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                         IID_PPV_ARGS(&s->signature)),
             "frame signature root signature"))
    return false;
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = s->signature.Get();
  pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
  if (Failed(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&s->pso)), kName)) return false;
  const D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 + kSrvSlots,
                                         D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (Failed(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s->heap)), "frame signature heap"))
    return false;
  s->stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  s->thumb_slots = uint32_t(std::max(0, REXCVAR_GET(rexnative_journal_thumbs)));
  s->thumb_info.resize(s->thumb_slots);
  const D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
  const uint64_t sizes[2] = {uint64_t(kTileBytes) * kTileSlots,
                             uint64_t(kThumbBytes) * std::max(1u, s->thumb_slots)};
  ComPtr<ID3D12Resource>* out[2] = {&s->tiles, &s->thumbs};
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = s->heap->GetCPUDescriptorHandleForHeapStart();
  for (int i = 0; i < 2; ++i) {
    const D3D12_RESOURCE_DESC bd =
        BufferDesc(sizes[i], D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (Failed(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                               IID_PPV_ARGS(out[i]->GetAddressOf())),
               "frame signature ring"))
      return false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = UINT(sizes[i] / 4);
    ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device->CreateUnorderedAccessView(out[i]->Get(), nullptr, &ud, cpu);
    cpu.ptr += s->stride;
  }
  REXLOG_INFO("ReXNative journal: the last {} frames' tile signatures and {} thumbnails kept "
              "({:.1f} MB of GPU memory)",
              kTileSlots, s->thumb_slots, double(sizes[0] + sizes[1]) / 1048576.0);
  state_ = std::move(s);
  return true;
}

void FrameSignature::Record(ID3D12Device* device, CommandStream* list, ID3D12Resource* texture,
                            DXGI_FORMAT format, uint32_t mapping, uint32_t width, uint32_t height,
                            uint64_t frame, Kind kind) {
  State& s = *state_;
  if (!texture || !width || !height) return;
  const uint32_t srv = s.srv_next++ % kSrvSlots;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = s.heap->GetCPUDescriptorHandleForHeapStart();
  cpu.ptr += size_t(2 + srv) * s.stride;
  D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.Format = format;
  sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  sd.Shader4ComponentMapping = mapping;
  sd.Texture2D.MipLevels = 1;
  device->CreateShaderResourceView(texture, &sd, cpu);
  D3D12_GPU_DESCRIPTOR_HANDLE gpu = s.heap->GetGPUDescriptorHandleForHeapStart();
  const D3D12_GPU_DESCRIPTOR_HANDLE uavs = gpu;
  gpu.ptr += uint64_t(2 + srv) * s.stride;
  const uint64_t n = s.recorded++;
  const uint32_t tile_slot = uint32_t(n % kTileSlots);
  const uint32_t thumb_slot = s.thumb_slots ? uint32_t(n % s.thumb_slots) : 0;
  const SlotInfo info = {frame, NowNs() / 1000, width << 16 | height, kind};
  s.tile_info[tile_slot] = info;
  if (s.thumb_slots) s.thumb_info[thumb_slot] = info;
  const uint32_t c[5] = {width, height, tile_slot * kTileBytes, thumb_slot * kThumbBytes,
                         s.thumb_slots ? 1u : 0u};
  ID3D12DescriptorHeap* heaps[] = {s.heap.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(s.signature.Get());
  list->SetPipelineState(s.pso.Get());
  list->SetComputeRootDescriptorTable(0, gpu);
  list->SetComputeRootDescriptorTable(1, uavs);
  list->SetComputeRoot32BitConstants(2, 5, c, 0);
  list->Dispatch(kTilesX, kTilesY, 1);
}

void FrameSignature::Dump(ID3D12Device* device, CommandStream* list, uint64_t fence,
                          const std::filesystem::path& dir, Shade shade) {
  State& s = *state_;
  if (s.pending || !s.recorded) return;  // one at a time
  auto p = std::make_unique<State::Pending>();
  const uint64_t tiles = std::min<uint64_t>(s.recorded, kTileSlots);
  const uint64_t thumbs = std::min<uint64_t>(s.recorded, s.thumb_slots);
  const uint64_t bytes = tiles * kTileBytes + thumbs * kThumbBytes;
  if (!CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
                    "frame signature readback", &p->readback))
    return;
  D3D12_RESOURCE_BARRIER b[2] = {
      TransitionBarrier(s.tiles.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE),
      TransitionBarrier(s.thumbs.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COPY_SOURCE)};
  list->ResourceBarrier(2, b);
  uint64_t at = 0;
  // Oldest first: a copy a slot (the ring's slots in the order the frames were written).
  for (uint64_t n = s.recorded - tiles; n < s.recorded; ++n) {
    const uint32_t slot = uint32_t(n % kTileSlots);
    list->CopyBufferRegion(p->readback.Get(), at, s.tiles.Get(), uint64_t(slot) * kTileBytes,
                           kTileBytes);
    p->tiles.push_back(s.tile_info[slot]);
    at += kTileBytes;
  }
  for (uint64_t n = s.recorded - thumbs; n < s.recorded; ++n) {
    const uint32_t slot = uint32_t(n % s.thumb_slots);
    list->CopyBufferRegion(p->readback.Get(), at, s.thumbs.Get(), uint64_t(slot) * kThumbBytes,
                           kThumbBytes);
    p->thumbs.push_back(s.thumb_info[slot]);
    at += kThumbBytes;
  }
  for (D3D12_RESOURCE_BARRIER& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
  list->ResourceBarrier(2, b);
  p->fence = fence;
  p->dir = dir;
  p->shade = std::move(shade);
  s.pending = std::move(p);
}

void FrameSignature::Poll(uint64_t completed_fence) {
  State& s = *state_;
  if (!s.pending || s.pending->fence > completed_fence) return;
  if (s.writer.joinable()) s.writer.join();
  s.writer = std::thread([p = std::move(s.pending)] {
    void* mapped = nullptr;
    if (FAILED(p->readback->Map(0, nullptr, &mapped))) return;
    const uint8_t* at = static_cast<const uint8_t*>(mapped);
    std::error_code ec;
    std::filesystem::create_directories(p->dir, ec);
    bool ok = true;
    if (std::FILE* f = _wfopen((p->dir / "tiles.bin").c_str(), L"wb")) {
      const FileHeader h = {{'R', 'X', 'T', 'I', 'L', 'E', 'S', '1'},
                            kTilesX, kTilesY, uint32_t(p->tiles.size()), 0};
      ok &= std::fwrite(&h, sizeof(h), 1, f) == 1;
      for (const SlotInfo& i : p->tiles) {
        const FrameHeader fh = {i.frame, i.t_us, i.size, i.kind};
        ok &= std::fwrite(&fh, sizeof(fh), 1, f) == 1 &&
              std::fwrite(at, 1, kTileBytes, f) == kTileBytes;
        at += kTileBytes;
      }
      std::fclose(f);
    } else {
      at += p->tiles.size() * kTileBytes;
      ok = false;
    }
    if (!p->thumbs.empty()) {
      if (std::FILE* f = _wfopen((p->dir / "thumbs.bin").c_str(), L"wb")) {
        const FileHeader h = {{'R', 'X', 'T', 'H', 'U', 'M', 'B', '1'},
                              kThumbW, kThumbH, uint32_t(p->thumbs.size()), 0};
        ok &= std::fwrite(&h, sizeof(h), 1, f) == 1;
        std::vector<uint8_t> rgb(size_t(kThumbW) * kThumbH * 3);
        for (const SlotInfo& i : p->thumbs) {
          for (size_t px = 0; px < size_t(kThumbW) * kThumbH; ++px)
            std::memcpy(&rgb[px * 3], at + px * 4, 3);
          at += kThumbBytes;
          if (p->shade) p->shade(i.kind, &rgb);
          const FrameHeader fh = {i.frame, i.t_us, i.size, i.kind};
          ok &= std::fwrite(&fh, sizeof(fh), 1, f) == 1 &&
                std::fwrite(rgb.data(), 1, rgb.size(), f) == rgb.size();
        }
        std::fclose(f);
      } else {
        ok = false;
      }
    }
    p->readback->Unmap(0, nullptr);
    REXLOG_INFO("ReXNative journal: {} tile signatures and {} thumbnails {} {}", p->tiles.size(),
                p->thumbs.size(), ok ? "written to" : "failed writing", p->dir.string());
  });
}

void FrameSignature::Finish(D3D12Device& device) {
  if (!state_) return;
  State& s = *state_;
  if (s.pending) {
    // Its copy was submitted (the trace player's end submits the list first).
    device.WaitIdle();
    Poll(UINT64_MAX);
  }
  if (s.writer.joinable()) s.writer.join();
}

}  // namespace rexnative::present_debug
