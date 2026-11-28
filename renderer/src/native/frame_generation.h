// ReXNative renderer: frame generation with AMD FidelityFX Frame Generation, through
// the FidelityFX API (fidelityfx.h; amd_fidelityfx_framegeneration_dx12.dll beside the loader, or
// what OptiScaler puts behind it). --rexnative_frame_generation, with the upscaler and the frame
// pacer.
//
// Each frame with the scene's inputs is presented after a frame generated between it and the one
// before. The upscaler's Upscale records Prepare with the scene's depth and motion at the render
// size; the frame then draws into image() in place of the back buffer (D3D12Device::SetFrameImage),
// Generate records the generation of the frame before it from the last image and this one, and
// EndFrame presents that frame, then the image (D3D12Device::SetGeneratedFrame). Both presents are
// FIFO and back to back, so the display shows them on consecutive refreshes, and the pacer, which
// counts a frame shown with its second present (frame_pacer.h), begins the frames at half the
// refresh rate, in step with it.
//
// Not FidelityFX's frame generation swapchain: that presents from threads of its own on its own
// clock, signals its frame latency waitable before the display shows a frame, and waits for its
// fences by spinning, a core each, and on the Deck the CPU's power is the GPU's (td-308 to td-310:
// 28 to 38 frames per second with the GPU at 336 to 610 MHz, against 87 at 1275 MHz without frame
// generation, td-311). FidelityFX's context alone generates frames for any presenter
// (FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY).
//
// The HUD is not interpolated: drawn over the scene after its motion was taken, it would smear
// between two frames (td-314). FidelityFX generates between HUD-less copies of the frames, and
// CompositeHud takes the HUD from the frame's image where the image and its copy differ, which
// needs the two to match exactly elsewhere (FidelityFX's own HUD-less input, HUDLessColor, does the
// same but leaves its optical flow at zero: CompositeHud below). The copy is the front buffer's
// resolve (the last resolve before the previous Swap) run early (Resolver::ResolveCopy), before
// the frame's first blended draw into its surface after an opaque one, the final composite
// (BeforeDraw; draw logs of td-265: pixel shader 6B06B8CDADD9CCBF, then 40 blended quads of HUD),
// and the Presenter draws it into hudless() as it draws the front buffer into the image (SwapCopy).
// Other games blend full-screen passes over the composite before their HUD (Sega Rally Revo's
// haze): a copy before them differs from the image almost everywhere, all of it is taken for HUD
// and the generated frame is a copy of the real one (2026-11-19). So every 15th frame the copy is
// compared with the image (MeasureHudless, on the CPU a few frames later): differing in more than
// half of the pixels, the blended draws up to the copy point are full-screen passes, and their
// pixel shaders and first textures' sizes, in order, are learned (post_passes_); the copy then
// waits for them, the first blended draw that is not the next of them being the HUD's. The
// texture's size tells a HUD sprite from a full-screen overlay of the same pixel shader: Overlord
// darkens its pause screen with its sprites' shader, and after a pause the copy waited for the
// first HUD sprite as for a full-screen pass, its minion counter generated with the scene. The
// generation reads the scene's part of both (Generate's rect). A frame without the scene's
// inputs (the upscaler off, a loading screen) is presented alone, and the next one starts the
// generation over: a frame ID not one more than the last resets it.
//
// Live: --rexnative_frame_generation is read at each frame's start (NativeRenderer::BeginFrame),
// so the settings HUD turns it on and off in game. On, the next Prepare makes the context; off,
// Release drops it (its images and FidelityFX's, about 60 MB at 1280x800) and the frames are
// presented alone again, the pacer back at the display's rate.
//
// Experimental, --rexnative_frame_generation_extrapolate (the settings HUD's "Reprojection"):
// no FidelityFX. The frame made is the one after this frame, not the one before it: this frame's
// HUD-less image moved --rexnative_frame_generation_ahead frames on along the scene's motion
// vectors (Extrapolate), the HUD put back still (CompositeHud), and presented after the frame. The
// pace is the same (two presents a frame), but the frame is shown a refresh sooner: interpolation
// holds it back behind the frame generated before it. What the moved frame uncovers is not in
// it (a turn's edge, the background behind a moving object) and is filled from around it.
//
// Threading: the thread that records the frames (NativeRenderer::Execute*) but the FidelityFX
// dispatches, which run on the device's command stream (command_stream.h); the context is made
// again and released only with the stream idle (Resize, Release).
#pragma once

#include "d3d12_device.h"
#include "fidelityfx.h"
#include "resolve.h"

#include <ffx_api_types.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

namespace rexnative {

// The scene's depth for the extrapolation (Upscaler::SceneInputs): NON_PIXEL_SHADER_RESOURCE, the
// render size at its top left, read through `srv_format` (its depth plane).
struct FrameGenerationDepth {
  ID3D12Resource* depth = nullptr;
  DXGI_FORMAT srv_format = DXGI_FORMAT_UNKNOWN;
  bool inverted = true;                 // reversed: 1 at the near plane
  bool flip_x = false, flip_y = false;  // the scene drawn mirrored, upside down
};

class FrameGeneration {
 public:
  // Whether --rexnative_frame_generation asks for it now (live).
  static bool Requested();

  FrameGeneration(D3D12Device& device, Resolver& resolver) : device_(device), resolver_(resolver) {}
  ~FrameGeneration();
  FrameGeneration(const FrameGeneration&) = delete;
  FrameGeneration& operator=(const FrameGeneration&) = delete;

  // Its descriptors; false (logged) on failure. The FidelityFX API is loaded at the first
  // Prepare, when frame generation is first turned on.
  bool Initialize();
  // Frame generation turned off: waits for the GPU and drops the context and its images, once.
  void Release();

  // Upscaler::Upscale, after the upscaling of frame `frame`: records the preparation of its depth
  // and motion (in COMPUTE_READ) into `list`. The context and images follow the back buffers'
  // size and format first, with the GPU idle.
  void Prepare(uint64_t frame, CommandStream* list, const FfxApiResource& depth,
               const FfxApiResource& motion, FfxApiDimensions2D render_size,
               FfxApiFloatCoords2D jitter, FfxApiFloatCoords2D motion_scale,
               const FfxCamera& camera, float frame_ms, bool reset, bool depth_inverted);
  // Frames prepared in reset mode (a camera cut, the upscaler's history started over) since the
  // last call: FidelityFX generates no frame from them, only a copy of the frame after.
  uint64_t TakeResets() { return std::exchange(resets_, 0); }
  // Whether Prepare recorded frame `frame`, which is then drawn into image() and generated.
  bool prepared(uint64_t frame) const {
    return (context_ || extrapolating_) && prepared_frame_ == frame;
  }
  // Experimental (--rexnative_frame_generation_extrapolate): the frame Generate makes is not
  // FidelityFX's between the frame before and this one but ReXNative's after this one
  // (Extrapolate). EndFrame presents it after the frame (D3D12Device::SetGeneratedFrame's
  // `after`): nothing waits for the next frame, and the frame is shown a refresh sooner than
  // with FidelityFX's, at the same pace.
  bool generated_after() const { return extrapolating_; }
  // The frame's image: the back buffers' size and format, in PRESENT outside the frame's draws.
  ID3D12Resource* image() const { return image_.Get(); }
  D3D12_CPU_DESCRIPTOR_HANDLE image_rtv() const { return Rtv(0); }
  // The image without its HUD, of the same kind.
  ID3D12Resource* hudless() const { return hudless_.Get(); }
  D3D12_CPU_DESCRIPTOR_HANDLE hudless_rtv() const { return Rtv(1); }

  // The HUD-less copy. OnResolve: every resolve. OnSwap, `front_base` the Swap's front buffer (its
  // guest physical address).
  void OnResolve(const ResolveParams& p) { last_resolve_ = p; }
  void OnSwap(uint32_t front_base);
  // Before each draw of frame `frame` (`regs` its register file): when the draw is the HUD's first,
  // records the copy into `list` and returns true (the list's compute state changed).
  // Where the frame's scene is at a draw (the upscaler's): drawn, upscaled (its resolve ran),
  // or drawn into at the output's size after that (Upscaler::post_scene).
  enum class SceneStage { kScene, kUpscaled, kPostScene };
  // `pixel_shader`: the draw's pixel shader hash (0: unknown); `texture_size`: its first
  // texture's (DrawRenderer::FirstTextureSize).
  bool BeforeDraw(CommandStream* list, uint64_t frame, const uint32_t* regs,
                  uint64_t pixel_shader, uint32_t texture_size, SceneStage stage) {
    if (!Watching(frame)) [[likely]]
      return false;
    return CopyAtHud(list, frame, regs,
                     pixel_shader ^ (uint64_t(texture_size) * 0x9E3779B97F4A7C15ull), stage);
  }
  // Whether BeforeDraw looks at frame `frame`'s draws now (after its Prepare, with a front buffer).
  bool Watching(uint64_t frame) const { return front_ && prepared_frame_ == frame; }
  // Frame `frame`'s copy (ResolvedImage of the front buffer's format and size), nullptr without.
  const ResolvedImage* hudless_source(uint64_t frame) const {
    return copy_frame_ == frame ? copy_ : nullptr;
  }

  using SceneDepth = FrameGenerationDepth;
  // After frame `frame` was drawn into image() and, with `hudless`, into hudless(), `rect` the
  // scene's part of it: records the generation of the frame before it into `list` (extrapolating:
  // of the frame after it, from `motion` and `depth`). Returns that frame (image()'s size, format
  // and state); a failure, on the stream's thread, is logged once.
  // `motion`: the scene's motion vectors (NON_PIXEL_SHADER_RESOURCE, R16G16_FLOAT, UV, of
  // motion_width x motion_height), for the sharpening (CompositeHud); null: none.
  ID3D12Resource* Generate(CommandStream* list, uint64_t frame, FfxApiRect2D rect, bool hudless,
                           ID3D12Resource* motion = nullptr, uint32_t motion_width = 0,
                           uint32_t motion_height = 0, const SceneDepth& depth = {});

  // A capture of frame `frame` (the presenter's, --rexnative_capture_dir), after Generate:
  // records copies of the frame as presented and of the frame generated before it, written to
  // `dir` as f<frame>-fg-real.png and f<frame>-fg-generated.png (and the HUD-less copy,
  // f<frame>-fg-hudless.png, when `hudless`) by FinishCaptures once the GPU
  // finished them (HDR: the PQ image's top 8 bits, washed out). With --rexnative_capture_burst,
  // consecutive frames: each generated
  // frame lies between the real ones before and after it. `motion` (the scene's motion vectors,
  // NON_PIXEL_SHADER_RESOURCE, R16G16_FLOAT) is written too, as f<frame>-fg-motion.raw: "RXMV",
  // width and height (uint32), then the rows of half-float pairs (UV, current to previous).
  void Capture(CommandStream* list, uint64_t frame, uint64_t fence, std::filesystem::path dir,
               bool hudless, ID3D12Resource* motion = nullptr);
  void FinishCaptures(uint64_t completed_fence);

  // After the Presenter drew frame `frame` into image() and hudless(): every 15th such frame,
  // records copies of both for the HUD-less copy's check, which FinishCaptures runs once the GPU
  // finished them.
  void MeasureHudless(CommandStream* list, uint64_t frame, uint64_t fence);

 private:
  // The context and images for back buffers of this size and format, the context with FfxDebug's
  // watermark or not (the driver reads its variable at creation); false (logged) on failure.
  // depth_inverted: the game's scene depth is reversed (Upscaler::SceneKind). `ffx` false: the
  // images alone, no FidelityFX context (extrapolating).
  bool Resize(uint32_t width, uint32_t height, bool hdr, bool depth_inverted, bool debug,
              bool ffx = true);
  // The extrapolation (experimental): every pixel of the scene's part of the HUD-less image (or of
  // the image, without the copy) moved --rexnative_frame_generation_ahead frames further along
  // its motion vector, into raw_. A gather: each output pixel looks for the pixel that lands on
  // it, by fixed-point steps along the vectors, each vector taken from the nearest surface
  // around it (as FSR dilates them), so a near object's edge carries its own motion; the scene's
  // edge is repeated where a turn reveals what the frame does not hold. CompositeHud then puts
  // the HUD over it into output_.
  bool CreateExtrapolatePass();
  void WriteExtrapolateViews(ID3D12Resource* motion, const SceneDepth& depth);
  void Extrapolate(CommandStream* list, FfxApiRect2D rect, bool hudless, ID3D12Resource* motion,
                   uint32_t motion_width, uint32_t motion_height, const SceneDepth& depth);
  ComPtr<ID3D12RootSignature> extra_signature_;
  ComPtr<ID3D12PipelineState> extra_pso_;
  // hudless_'s SRV, image_'s, the motion vectors', the depth's, raw_'s UAV
  ComPtr<ID3D12DescriptorHeap> extra_heap_;
  ID3D12Resource* extra_motion_ = nullptr;  // the motion vectors and depth the heap's views are of
  ID3D12Resource* extra_depth_ = nullptr;
  DXGI_FORMAT extra_depth_format_ = DXGI_FORMAT_UNKNOWN;
  bool extra_tried_ = false, extra_ok_ = false;
  bool extrapolating_ = false;  // the last Prepare's mode
  bool extra_reset_ = false;    // its frame started over (a cut): shown again, not moved
  uint32_t extra_logs_ = 0;
  // The share of pixels where the image and its HUD-less copy differed at the last check
  // (MeasureHudless), -1 before one. Above kHudlessMaxShare the copy is not the scene without
  // its HUD (Halo CEA's: 60%, its post-processing after the copy) and CompositeHud would put most
  // of the real frame back over the extrapolated one: the whole image is extrapolated instead.
  double hudless_share_ = -1.0;
  static constexpr double kHudlessMaxShare = 0.25;
  bool hudless_refused_logged_ = false;
  void Destroy();
  D3D12_CPU_DESCRIPTOR_HANDLE Rtv(uint32_t i) const;

  struct PendingCapture {
    uint64_t frame = 0, fence = 0;
    bool hdr = false;  // R10G10B10A2 (PQ), else R8G8B8A8
    std::filesystem::path dir;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    ComPtr<ID3D12Resource> real, generated, hudless;  // readback buffers (hudless: null)
    ComPtr<ID3D12Resource> motion;                     // readback buffer, or null
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT motion_footprint{};
  };
  std::vector<PendingCapture> captures_;
  // `pass`: the draw's pixel shader hash with its first texture's size (BeforeDraw).
  bool CopyAtHud(CommandStream* list, uint64_t frame, const uint32_t* regs, uint64_t pass,
                 SceneStage stage);
  // The share of pixels where the two readbacks differ (sampled every 4th pixel each way).
  double HudlessDifference() const;
  // The HUD over the generated frame (Generate with the HUD-less copy): FidelityFX generates
  // from the HUD-less copies alone, and this pass writes the frame's own pixels over the
  // generated one where the frame and its HUD-less copy differ (the HUD), and one pixel around.
  // FidelityFX's own HUD-less input (HUDLessColor) left its optical flow at zero whenever the
  // copy was another resource than presentColor (3.1.6, 2026-11-20): the generated frames moved
  // by the game's motion vectors alone, and whatever had none (mud, dust, thin posts) smeared.
  // Elsewhere (and without the copy, `hud` false) it sharpens FidelityFX's frame where the scene
  // moves (--rexnative_frame_generation_sharpness): FidelityFX samples both frames between their
  // pixels and blends them, and its frames had three quarters of the real ones' detail (Sega
  // Rally Revo, Minecraft, Overlord: the luma Laplacian), so leaves, grass and tyre walls pulsed
  // between sharp and soft at 30 Hz as the view moved. RCAS by 0.5 brought them to 0.96 of the
  // real frames' detail (0.7 overshot); a still pixel, the real one's, is left as it is.
  bool CreateHudPass();
  void WriteHudViews();
  void WriteMotionView(ID3D12Resource* motion);
  void CompositeHud(CommandStream* list, FfxApiRect2D rect, bool hud, ID3D12Resource* motion,
                    uint32_t motion_width, uint32_t motion_height);
  ComPtr<ID3D12RootSignature> hud_signature_;
  ComPtr<ID3D12PipelineState> hud_pso_;
  // image_'s SRV, hudless_'s, raw_'s, the motion vectors', output_'s UAV
  ComPtr<ID3D12DescriptorHeap> hud_heap_;
  ID3D12Resource* motion_view_ = nullptr;  // the motion vectors the heap's view is of
  uint32_t hud_stride_ = 0;
  bool hud_tried_ = false, hud_ok_ = false;

  D3D12Device& device_;
  Resolver& resolver_;
  const FfxApi* api_ = nullptr;
  void* context_ = nullptr;  // ffxContext
  ComPtr<ID3D12Resource> image_, hudless_;
  ComPtr<ID3D12Resource> output_;          // the generated frame
  ComPtr<ID3D12Resource> raw_;             // FidelityFX's, before CompositeHud
  ComPtr<ID3D12DescriptorHeap> rtv_heap_;  // image_'s RTV, hudless_'s
  uint32_t rtv_stride_ = 0;
  uint32_t width_ = 0, height_ = 0;
  bool hdr_ = false;
  bool depth_inverted_ = true;
  bool debug_ = false;                    // FidelityFX's debug view and the watermark
  uint64_t prepared_frame_ = UINT64_MAX;  // the last frame Prepare recorded
  uint64_t resets_ = 0;                   // TakeResets
  ResolveParams last_resolve_;
  std::optional<ResolveParams> front_;      // the front buffer's resolve
  uint64_t composited_frame_ = UINT64_MAX;  // the last frame drawn opaque into front_'s surface
  uint64_t copy_frame_ = UINT64_MAX;        // the last frame CopyAtHud ran in
  const ResolvedImage* copy_ = nullptr;     // its copy
  // The HUD-less copy's place: the full-screen passes blended over the composite before the HUD,
  // in order, each its pixel shader with its first texture's size (BeforeDraw; learned by
  // MeasureHudless).
  std::vector<uint64_t> post_passes_;
  uint32_t blended_ = 0;                // blended draws since the composite, this frame
  uint32_t copy_index_ = 0;             // the one the copy was made before
  std::vector<uint64_t> frame_blends_;  // their passes, this frame (at most 32)
  struct Measure {
    bool pending = false;
    uint64_t frame = 0, fence = 0;
    uint32_t copy_index = 0;
    std::vector<uint64_t> blends;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    ComPtr<ID3D12Resource> image, hudless;  // readback buffers
  } measure_;
  uint64_t measured_frames_ = 0;  // frames since the last measurement
  uint32_t hudless_logs_ = 0;
};

}  // namespace rexnative
