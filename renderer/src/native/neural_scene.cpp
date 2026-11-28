// ReXNative renderer: DLSS 5 on the HDR scene, right after DLAA. See
// neural.h.
//
// The community's OptiScaler DLSS 5 forks (Dagherbou's module and the Skynizz, janblade and
// ShyVortex forks built on it) run the model on DLSS Super Resolution's output: the game's
// linear HDR scene before its exposure, bloom, motion blur and tone mapping, which then work on
// the model's lighting. The model takes display-referred SDR (RTX Remix feeds sRGB-encoded [0, 1]
// with alpha 1; the DLSS 5 API has no HDR or exposure input), so the scene is encoded the forks'
// way and their composition takes the model's change back into linear light:
//
//   meter    the white point W: the geometric mean of 64x64 tile means maps to 0.20861 (the
//            Skynizz meter, measured on the DLAA output before the model writes anything),
//            smoothed with a 0.4-stop dead band, 0.8 s up, 1.6 s down, at most 3 stops a second
//   encode   n = max(c, 0) / W; a soft knee on the luminance above 0.75, the peak channel to 1;
//            the sRGB curve; alpha 1
//   model    DLSS 5 on that proxy (1-3 passes), the scene's depth and motion at the render size
//   compose  in linear light over W, on the luminance (one ratio a pixel, the model's hue): below
//            the proxy the original's ratio to it, above it the knee's headroom handed back;
//            TransferStrength, ColourStrength and a two-sided MaxRatio clamp; times W, clamped to
//            the 7e3 range the scene's resolve keeps
//
// --rexnative_dlss5_reuse runs the model on one frame in two or three: a frame in between does
// not infer and carries the last inferred change along the scene's own motion, rejected where the
// depth there disagrees (a disocclusion, a cut) or where the last frame's input it comes from is
// outside this frame's 3x3 input range (a surface touching another at the same depth: Blur's car
// on the road smeared its change and its lights onto the road beside it), where the frame shows
// the game's picture as it is (the idea of Veyra's NR inference reuse,
// github.com/Likely7/Veyra-NRVideo, written here for a game's depth and motion; no code taken).
// The model, whose history is then that inferred frame, gets the motion chained back to it.
//
// --rexnative_dlss5_mv_check checks the scene's motion before the model gets it. DLSS 5 ignores
// its depth input (Veyra's controlled test: no output texel changed with any depth) but follows
// its motion closely, and these vectors are rebuilt from the draws (a draw matched with another
// mesh moves by hundreds of pixels on a still view: NOTES.md). Per texel, the model's input in a
// 3x3 box against the last frame's at the vector and at no motion: where nothing changed, or no
// motion explains it at least twice as well as the vector, the vector is zero (DLSS5-Feeder's
// "Refine" vector pipeline, its first rule). The checked motion feeds the model, the reuse chain
// and the stabilisation.
//
// --rexnative_dlss5_hold holds the shown change where the game's picture did not change: the
// model re-decides a still region from tiny differences in its input (a slope darkening for frames
// after the camera stops). Per texel, the model's input in a 3x3 box against an anchor (that box
// when the texel last changed), relative to its brightness, and the scene's motion: still, the
// last frame's change is kept by this much; changed, the model's shows and the anchor follows.
// After DLSS5-Feeder's output stabiliser (github.com/jlrouzies-fr/DLSS5-Feeder, MIT, Jean-Laurent
// Rouzies, src/feed_hold12.h), with the game's motion as a second test of change.
//
// The scene target keeps its tracked state (RenderTarget::state) for the resolve after it.
#include "neural.h"

#include "dlss5_looks.h"

#include "command_stream.h"
#include "log.h"
#include "present_debug.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

REXCVAR_DECLARE(bool, rexnative_dlss5_paused);
REXCVAR_DECLARE(bool, rexnative_dlss5_menus);
REXCVAR_DECLARE(bool, rexnative_dlss5_compare);
REXCVAR_DECLARE(int32_t, rexnative_dlss5_split);
REXCVAR_DECLARE(double, rexnative_dlss5_max_ratio);
REXCVAR_DECLARE(double, rexnative_dlss5_scale);
REXCVAR_DECLARE(std::string, rexnative_capture_dir);

REXCVAR_DEFINE_STRING(rexnative_dlss5_stage, "auto", "ReXNative",
                      "Where DLSS 5 runs: front (the finished image before the HUD, as the "
                      "community's ReShade add-ons run it on the presented frame), scene (the HDR "
                      "scene right after DLAA, before the game's exposure, bloom, motion blur and "
                      "tone mapping, as the OptiScaler forks run it), or auto (front where the "
                      "game composites its finished image before its HUD, scene elsewhere)");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_white, 0.0, "ReXNative",
                      "DLSS 5 at the scene: the scene's white point for its SDR encode (0: metered "
                      "from the scene, the Skynizz fork's automatic white point)");
REXCVAR_DEFINE_INT32(rexnative_dlss5_view, 0, "ReXNative",
                     "DLSS 5 at the scene, diagnostic: 0 the composition, 1 the model's raw output "
                     "(not stabilised), 2 its input (the encode alone)");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_stability, 0.5, "ReXNative",
                      "DLSS 5 at the scene: how much of the previous frame's change each frame "
                      "keeps, reprojected and rejected on disocclusions (0-0.95; the model's own "
                      "output flickers from frame to frame)");
REXCVAR_DEFINE_BOOL(rexnative_dlss5_log_white, false, "ReXNative",
                    "DLSS 5 at the scene, diagnostic: log the metered white point every 120 frames");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_meter_up, 0.8, "ReXNative",
                      "DLSS 5 at the scene: the white point meter's time constant (seconds) when "
                      "the scene brightens (the Skynizz meter: 0.8)");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_meter_down, 1.6, "ReXNative",
                      "DLSS 5 at the scene: the meter's time constant (seconds) when it darkens");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_meter_band, 0.4, "ReXNative",
                      "DLSS 5 at the scene: the meter's dead band (stops): changes smaller than "
                      "this leave the white point as it is");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_transfer, 1.0, "ReXNative",
                      "DLSS 5 at the scene: how much of the model's lighting is taken (the forks' "
                      "TransferStrength, 0-2)");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_colour, 1.0, "ReXNative",
                      "DLSS 5 at the scene: 0 keeps the game's hue, 1 takes the model's (the "
                      "forks' ColourStrength)");
REXCVAR_DEFINE_INT32(rexnative_dlss5_reuse, 0, "ReXNative",
                     "DLSS 5 at the scene: frames between two that run the model (0-2; 0 every "
                     "frame). A frame between carries the last frame's change along the scene's "
                     "motion, so 1 halves the model's cost; the change lags a frame behind on "
                     "surfaces it uncovers, which show the game's picture");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_hold, 0.0, "ReXNative",
                      "DLSS 5 at the scene: where the game's picture did not change (its input and "
                      "motion), how much of the last frame's change is kept (0 off, 0.9 the model's "
                      "new answer fades in over about ten frames, 1 held until the picture changes)");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_hold_tolerance, 0.04, "ReXNative",
                      "DLSS 5's hold: how much a texel's input (3x3, relative to its brightness) "
                      "may differ from its anchor and still count as still (0.04: 4 %; fully "
                      "changed at twice it)");
REXCVAR_DEFINE_BOOL(rexnative_dlss5_mv_check, false, "ReXNative",
                    "DLSS 5 at the scene: check the scene's motion against the picture first, and "
                    "give the model no motion where no motion explains the texel better (the "
                    "rebuilt vectors are wrong on some draws; DLSS 5 follows them closely)");
REXCVAR_DEFINE_DOUBLE(rexnative_dlss5_mv_still, 0.008, "ReXNative",
                      "DLSS 5's motion check: the mean change (0-1, in the model's sRGB input) "
                      "under which a texel's neighbourhood counts as unchanged (0.008: 2 of 255)");
REXCVAR_DEFINE_INT32(rexnative_dlss5_dump, 0, "ReXNative",
                     "DLSS 5 at the scene, diagnostic: on the N-th frame it runs, the model's input "
                     "and output (sRGB, its working size) and their difference x4 around grey, as "
                     "dlss5-<N>-input/output/change.png in --rexnative_capture_dir, and how much "
                     "the model changed in the log (0: off)");
REXCVAR_DEFINE_STRING(rexnative_dlss5_orientation, "auto", "ReXNative",
                      "DLSS 5: which way up the game draws its scene, which the model is given "
                      "upright: auto (from the scene's depth, the ground near at the bottom; a "
                      "mirror from its viewport), upright, mirrored, upside_down, turned (180 "
                      "degrees)");
REXCVAR_DEFINE_STRING(rexnative_dlss5_colour_space, "rgb", "ReXNative",
                      "DLSS 5 at the scene: where a colour strength between 0 and 1 mixes the "
                      "game's colour and the model's: rgb (in linear light, which greys the hues "
                      "in between) or oklab (hue and chroma mixed apart, the saturation kept)");

namespace rexnative {

namespace {

constexpr DXGI_FORMAT kSceneFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kMaskFormat4 = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr uint32_t kExposureBytes = 256;

// t0 the scene, t1 the model's output, t2 its input (the proxy); u0 the destination, u1 the
// exposure buffer: [0] log2 W smoothed, [4] set, [8] tile sum, [12] tile count, [16] W.
constexpr char kSceneHlsl[] = R"(
Texture2D<float4> scene : register(t0);
Texture2D<float4> model : register(t1);
Texture2D<float4> proxy : register(t2);
Texture2D<float> depth_in : register(t3);    // the scene's depth, render size
Texture2D<float2> motion_in : register(t4);  // its motion, render size, UV-space
Texture2D<float4> anchor_in : register(t5);  // the hold's anchors, the last frame's
RWTexture2D<float4> dst : register(u0);
RWByteAddressBuffer expo : register(u1);
RWTexture2D<float> depth_out : register(u2);    // at the working size
RWTexture2D<float2> motion_out : register(u3);  // at the working size
RWTexture2D<float4> anchor_out : register(u4);  // the hold's anchors, this frame's
SamplerState lin : register(s0);
cbuffer Constants : register(b0) {
  uint2 size;         // the scene's host pixels
  float max_ratio;    // the forks' MaxRatio; 0: no clamp
  float transfer;     // TransferStrength
  float colour;       // ColourStrength
  float white_fixed;  // > 0: a fixed white point; 0: the meter's
  float dt;           // seconds since the last frame, for the meter's smoothing
  uint flags;         // 1: left half as the game draws it (comparison), 2: the meter starts over,
                      // 4: the model's raw output shown (diagnostic), 8: the proxy shown,
                      // 16: the middle half twice, as the game draws it | with DLSS 5,
                      // 32: no history for the stabilisation (a reset),
                      // 64: chain the motion through t1 (the frame before did not infer),
                      // 128: no model this frame, the history carried (--rexnative_dlss5_reuse),
                      // 256: the colour mixed in Oklab, 512: the last frame's proxy in t1,
                      // 1024: a carried change tested against the last frame's proxy in t1,
                      // 2048 / 4096: the scene drawn mirrored / upside down (the model's
                      // textures upright, the scene's as the game drew it),
                      // 8192: reversed depth (near 1, far 0)
  uint2 work;         // the model's working size (proxy, model, depth and motion)
  uint2 render;       // the scene's depth and motion size
  float tau_up;       // the meter's time constants (seconds) and dead band (stops)
  float tau_down;
  float dead_band;
  float stability;    // how much of the previous frame's change the stabilisation keeps
  float hold;         // --rexnative_dlss5_hold; 0 off
  float hold_tolerance;
  float mv_still;     // --rexnative_dlss5_mv_still
  float pad_;
};
static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);
float Luma(float3 c) { return dot(c, kLuma); }
float3 LinToSrgb(float3 c) {
  c = saturate(c);
  return lerp(c * 12.92, 1.055 * pow(max(c, 1e-8), 1.0 / 2.4) - 0.055, step(0.0031308, c));
}
float3 SrgbToLin(float3 c) {
  c = saturate(c);
  return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c));
}
float White() { return white_fixed > 0.0 ? white_fixed : asfloat(expo.Load(16)); }
// A position in the model's textures (upright) to the scene's and back (the same flip), and a
// motion vector's signs.
float2 Orient(float2 uv) {
  return float2((flags & 2048u) != 0u ? 1.0 - uv.x : uv.x, (flags & 4096u) != 0u ? 1.0 - uv.y : uv.y);
}
float2 MotionSigns() {
  return float2((flags & 2048u) != 0u ? -1.0 : 1.0, (flags & 4096u) != 0u ? -1.0 : 1.0);
}
// n over W: the forks' soft knee on the luminance above 0.75, then the peak channel to 1.
float3 Knee(float3 n) {
  float L = Luma(n);
  if (L > 0.75) n *= (0.75 + 0.25 * (1.0 - exp(-(L - 0.75) / 0.25))) / L;
  float peak = max(n.r, max(n.g, n.b));
  if (peak > 1.0) n /= peak;
  return n;
}

// Oklab (Bjorn Ottosson, public domain), on linear BT.709.
float3 ToOklab(float3 c) {
  float3 lms = float3(dot(c, float3(0.4122214708, 0.5363325363, 0.0514459929)),
                      dot(c, float3(0.2119034982, 0.6806995451, 0.1073969566)),
                      dot(c, float3(0.0883024619, 0.2817188376, 0.6299787005)));
  lms = sign(lms) * pow(abs(lms), 1.0 / 3.0);
  return float3(dot(lms, float3(0.2104542553, 0.7936177850, -0.0040720468)),
                dot(lms, float3(1.9779984951, -2.4285922050, 0.4505937099)),
                dot(lms, float3(0.0259040371, 0.7827717662, -0.8086757660)));
}
float3 FromOklab(float3 l) {
  float3 lms = float3(l.x + 0.3963377774 * l.y + 0.2158037573 * l.z,
                      l.x - 0.1055613458 * l.y - 0.0638541728 * l.z,
                      l.x - 0.0894841775 * l.y - 1.2914855480 * l.z);
  lms = lms * lms * lms;
  return float3(dot(lms, float3(4.0767416621, -3.3077115913, 0.2309699292)),
                dot(lms, float3(-1.2684380046, 2.6097574011, -0.3413193965)),
                dot(lms, float3(-0.0041960863, -0.7034186147, 1.7076147010)));
}
// a and b (linear, >= 0) mixed by k in Oklab: the lightness and the chroma each mixed, the hue
// along the straight line between the two (no greyer than either end, as a mix in RGB is between
// two hues), the chroma lowered until no channel is negative, then the luminance Lt.
float3 OklabMix(float3 a, float3 b, float k, float Lt) {
  float3 la = ToOklab(a), lb = ToOklab(b);
  float2 dir = lerp(la.yz, lb.yz, k);
  float n = length(dir);
  float2 ab = n > 1e-6 ? dir * (lerp(length(la.yz), length(lb.yz), k) / n) : float2(0.0, 0.0);
  float L = lerp(la.x, lb.x, k);
  float3 rgb = FromOklab(float3(L, ab));
  if (any(rgb < 0.0)) {
    float lo = 0.0, hi = 1.0;
    [loop] for (int i = 0; i < 12; ++i) {
      float mid = 0.5 * (lo + hi);
      if (any(FromOklab(float3(L, ab * mid)) < 0.0)) hi = mid; else lo = mid;
    }
    rgb = max(FromOklab(float3(L, ab * lo)), 0.0);
  }
  float Lr = Luma(rgb);
  return Lr > 1e-6 ? rgb * (Lt / Lr) : lerp(a, b, k);
}

// The history's rgb at uv, Catmull-Rom from 9 filtered taps (TAA's history read): a carried
// change keeps the model's fine detail, which a filtered read halves on every frame it carries.
float3 HistoryCatmullRom(Texture2D<float4> t, float2 uv, float2 size) {
  float2 pos = uv * size;
  float2 t1 = floor(pos - 0.5) + 0.5;
  float2 f = pos - t1;
  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  float2 w3 = f * f * (-0.5 + 0.5 * f);
  float2 w12 = w1 + w2;
  float2 p0 = (t1 - 1.0) / size, p3 = (t1 + 2.0) / size, p12 = (t1 + w2 / w12) / size;
  float3 r = t.SampleLevel(lin, float2(p0.x, p0.y), 0).rgb * (w0.x * w0.y) +
             t.SampleLevel(lin, float2(p12.x, p0.y), 0).rgb * (w12.x * w0.y) +
             t.SampleLevel(lin, float2(p3.x, p0.y), 0).rgb * (w3.x * w0.y) +
             t.SampleLevel(lin, float2(p0.x, p12.y), 0).rgb * (w0.x * w12.y) +
             t.SampleLevel(lin, float2(p12.x, p12.y), 0).rgb * (w12.x * w12.y) +
             t.SampleLevel(lin, float2(p3.x, p12.y), 0).rgb * (w3.x * w12.y) +
             t.SampleLevel(lin, float2(p0.x, p3.y), 0).rgb * (w0.x * w3.y) +
             t.SampleLevel(lin, float2(p12.x, p3.y), 0).rgb * (w12.x * w3.y) +
             t.SampleLevel(lin, float2(p3.x, p3.y), 0).rgb * (w3.x * w3.y);
  return r;
}

groupshared float gs_sum[64];
groupshared uint gs_n[64];
// One group a 64x64 tile (each thread 8x8 texels): log2 of the tile's mean luminance into the sum.
[numthreads(8, 8, 1)]
void meter_main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
  uint2 base = gid.xy * 64 + gtid.xy * 8;
  float s = 0.0;
  uint n = 0;
  for (uint y = 0; y < 8; ++y)
    for (uint x = 0; x < 8; ++x) {
      uint2 p = base + uint2(x, y);
      if (all(p < size)) {
        s += Luma(max(scene.Load(int3(p, 0)).rgb, 0.0));
        ++n;
      }
    }
  gs_sum[gi] = s;
  gs_n[gi] = n;
  GroupMemoryBarrierWithGroupSync();
  if (gi == 0) {
    float t = 0.0;
    uint c = 0;
    for (uint i = 0; i < 64; ++i) {
      t += gs_sum[i];
      c += gs_n[i];
    }
    if (c > 0 && t / float(c) > 1e-5) {
      float lg = clamp(log2(t / float(c)), -20.0, 12.0);
      uint ignored;
      expo.InterlockedAdd(8, (uint)round((lg + 20.0) * 256.0), ignored);
      expo.InterlockedAdd(12, 1, ignored);
    }
  }
}

// The white point from this frame's tiles, smoothed; the sums cleared for the next frame.
[numthreads(1, 1, 1)]
void exposure_main() {
  uint sum = expo.Load(8), cnt = expo.Load(12);
  expo.Store(8, 0);
  expo.Store(12, 0);
  float cur = asfloat(expo.Load(0));
  bool set = expo.Load(4) != 0;
  if (cnt > 0) {
    float target = float(sum) / float(cnt) / 256.0 - 20.0 - log2(0.20861);
    target = clamp(target, log2(0.01), log2(65536.0));
    if (!set || (flags & 2u) != 0u || !(cur == cur)) {
      cur = target;
    } else {
      float d = target - cur;
      if (abs(d) > dead_band) {
        float tau = d > 0.0 ? tau_up : tau_down;
        float stp = d * (1.0 - exp(-max(dt, 0.0) / tau));
        cur += clamp(stp, -3.0 * dt, 3.0 * dt);
      }
    }
    expo.Store(0, asuint(cur));
    expo.Store(4, 1);
  }
  expo.Store(16, asuint(set || cnt > 0 ? exp2(cur) : 1.0));
  // The depth bands' sums (encode_main) start over each frame.
  expo.Store4(32, uint4(0, 0, 0, 0));
}

// The model's input at its working size: the scene (bilinear in linear light: 2x2 texels a texel
// at a scale of 1/2) over W, the soft knee, sRGB, alpha 1.
// Also how near the scene is in its top and bottom 30 % as the game drew them (one group in
// four, into the exposure buffer at 32: the top's sum x16 and count, the bottom's), for
// NeuralPass::NoteDepthBands: the ground near the camera is at the bottom of an upright picture.
groupshared float gs_near[64];
groupshared uint gs_band[64];
[numthreads(8, 8, 1)]
void encode_main(uint2 p : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
  float near = 0.0;
  uint band = 0u;
  if (all(p < work)) {
    // The scene's position under this upright texel.
    float2 uv = Orient((float2(p) + 0.5) / float2(work));
    float3 n = max(scene.SampleLevel(lin, uv, 0).rgb, 0.0) / White();
    dst[p] = float4(LinToSrgb(Knee(n)), 1.0);
    // The model's guides at its own size: the depth and motion texel under the texel's centre
    // (point samples: no depth or motion blended across edges), the motion turned upright too.
    int2 rp = int2(min(uv * float2(render), float2(render) - 1.0));
    float z = depth_in.Load(int3(rp, 0));
    depth_out[p] = z;
    motion_out[p] = motion_in.Load(int3(rp, 0)) * MotionSigns();
    near = saturate((flags & 8192u) != 0u ? z : 1.0 - z);
    float row = (float(rp.y) + 0.5) / float(render.y);
    band = row < 0.3 ? 1u : row >= 0.7 ? 2u : 0u;
  }
  gs_near[gi] = near;
  gs_band[gi] = band;
  GroupMemoryBarrierWithGroupSync();
  if (gi == 0u && ((gid.x + gid.y) & 3u) == 0u) {
    float s1 = 0.0, s2 = 0.0;
    uint n1 = 0u, n2 = 0u;
    for (uint i = 0u; i < 64u; ++i) {
      if (gs_band[i] == 1u) { s1 += gs_near[i]; ++n1; }
      else if (gs_band[i] == 2u) { s2 += gs_near[i]; ++n2; }
    }
    uint ignored;
    if (n1 > 0u) {
      expo.InterlockedAdd(32, uint(round(s1 * 16.0)), ignored);
      expo.InterlockedAdd(36, n1, ignored);
    }
    if (n2 > 0u) {
      expo.InterlockedAdd(40, uint(round(s2 * 16.0)), ignored);
      expo.InterlockedAdd(44, n2, ignored);
    }
  }
}

// With --rexnative_dlss5_mv_check: this frame's motion (t4, working size) against the picture
// (t2 the proxy, t1 the last frame's, 512 set) into u3: zero where the 3x3 neighbourhood did not
// change, or where no motion explains it at least twice as well as the vector.
[numthreads(8, 8, 1)]
void check_main(uint2 p : SV_DispatchThreadID) {
  if (any(p >= work)) return;
  float2 f = motion_in.Load(int3(p, 0));
  float2 o = f;
  if (any(isnan(f)) || any(isinf(f))) {
    o = 0.0;
  } else if ((flags & 512u) != 0u) {
    float2 texel = 1.0 / float2(work);
    float2 uv = (float2(p) + 0.5) * texel;
    float e0 = 0.0, em = 0.0;
    for (int y = -1; y <= 1; ++y)
      for (int x = -1; x <= 1; ++x) {
        int3 q = int3(clamp(int2(p) + int2(x, y), int2(0, 0), int2(work) - 1), 0);
        float c = Luma(proxy.Load(q).rgb);
        e0 += abs(c - Luma(model.Load(q).rgb));
        em += abs(c - Luma(model.SampleLevel(lin, uv + float2(x, y) * texel + f, 0).rgb));
      }
    e0 /= 9.0;
    em /= 9.0;
    if (e0 <= mv_still || e0 * 2.0 <= em) o = 0.0;
  }
  motion_out[p] = o;
}

// With --rexnative_dlss5_reuse: this frame's motion (t4, at the working size) chained back to the
// last frame that ran the model (t1: the chain the frame before wrote, 64 set) into u3, so the
// model's history is reprojected from the frame it was made in:
//   D(p) = f(p) + D_prev(p + f(p))
[numthreads(8, 8, 1)]
void chain_main(uint2 p : SV_DispatchThreadID) {
  if (any(p >= work)) return;
  float2 f = motion_in.Load(int3(p, 0));
  float2 o = f;
  if ((flags & 64u) != 0u) {
    float2 puv = (float2(p) + 0.5) / float2(work) + f;
    // The nearest texel, not a filtered one: across an edge (a car on a moving road) a filtered
    // read mixes two surfaces' vectors into one that matches neither, and the model's history
    // there ghosts.
    if (all(puv >= 0.0) && all(puv <= 1.0))
      o = f + model.Load(int3(clamp(int2(puv * float2(work)), int2(0, 0), int2(work) - 1), 0)).rg;
  }
  if (any(isnan(o)) || any(isinf(o))) o = f;
  motion_out[p] = o;
}

// The model's change (model - proxy, at the working size) stabilised: blended with the previous
// frame's at the reprojected position (t0 the history: rgb the change, a its depth; t3/t4 this
// frame's depth and motion at the working size), unless the depth there disagrees. A frame that
// did not run the model (128) takes the previous change as it is where it reprojects, and no
// change (the game's picture) where it does not.
[numthreads(8, 8, 1)]
void stabilize_main(uint2 p : SV_DispatchThreadID) {
  if (any(p >= work)) return;
  bool carry = (flags & 128u) != 0u;
  // This frame's change and its 3x3 range (TAA's neighbourhood clamp: the history may smooth
  // the model's flicker but never carry a change this neighbourhood does not have, which is what
  // trails would be).
  float3 d = 0.0, dmin = 1e9, dmax = -1e9, box = 0.0, pmin = 1e9, pmax = -1e9;
  float zmin = 1e9, zmax = -1e9;
  for (int y = -1; y <= 1; ++y)
    for (int x = -1; x <= 1; ++x) {
      int3 q = int3(clamp(int2(p) + int2(x, y), int2(0, 0), int2(work) - 1), 0);
      float3 pq = proxy.Load(q).rgb;
      box += pq;
      pmin = min(pmin, pq);
      pmax = max(pmax, pq);
      float3 v = carry ? float3(0.0, 0.0, 0.0) : model.Load(q).rgb - pq;
      dmin = min(dmin, v);
      dmax = max(dmax, v);
      if (x == 0 && y == 0) d = v;
      float zq = depth_in.Load(q);
      zmin = min(zmin, zq);
      zmax = max(zmax, zq);
    }
  float z = depth_in.Load(int3(p, 0));
  float3 o = d;
  // 32: no history (a reset); 4: the diagnostic view of the model's raw output.
  if ((flags & 32u) == 0u && (carry || ((flags & 4u) == 0u && stability > 0.0))) {
    float2 uv = (float2(p) + 0.5) / float2(work);
    float2 puv = uv + motion_in.Load(int3(p, 0));  // UV-space, current -> previous
    if (all(puv >= 0.0) && all(puv <= 1.0)) {
      // The history's depth at the nearest texel, unfiltered, against this frame's 3x3 depth
      // range (the DLAA jitter moves silhouettes by a texel from frame to frame) widened by
      // 25 % (far more than a surface moves between frames at racing speed): outside it, a
      // disocclusion.
      int2 hp = clamp(int2(puv * float2(work)), int2(0, 0), int2(work) - 1);
      float zh = scene.Load(int3(hp, 0)).a;
      if (zh >= zmin * 0.75 && zh <= zmax * 1.25 + 1e-5) {
        float3 h = carry ? HistoryCatmullRom(scene, puv, float2(work))
                         : scene.SampleLevel(lin, puv, 0).rgb;
        if (carry && (flags & 1024u) != 0u) {
          // A carried change has no model output to clamp it to, and the depth test lets
          // through a surface that touches another (a car on the road: its change, its lights,
          // smeared onto the road). The game's own picture tells them apart: the last frame's
          // input where the change comes from (t1) against this frame's 3x3 input range. Kept
          // within 0.02 of the range, gone 0.08 outside it (the game's picture shows there).
          float3 ph = model.SampleLevel(lin, puv, 0).rgb;
          float3 out3 = max(pmin - ph, ph - pmax);
          h *= saturate(1.0 - (max(out3.r, max(out3.g, out3.b)) - 0.02) / 0.06);
        }
        o = carry ? h : lerp(d, clamp(h, dmin, dmax), saturate(stability));
      }
    }
  }
  if (any(isnan(o)) || any(isinf(o))) o = 0.0;
  // The hold: the anchor is the input's 3x3 box when the texel last changed.
  float3 a = box / 9.0;
  if (hold > 0.0 && (flags & 36u) == 0u) {  // not on a reset or the raw view
    float3 b = anchor_in.Load(int3(p, 0)).rgb;
    float3 e = abs(a - b);
    // Relative to the brightness: the meter's drift moves dark texels by little, and must not
    // unlock the picture. A soft gate from the tolerance to twice it.
    float rel = max(e.r, max(e.g, e.b)) / max(max(Luma(a), Luma(b)), 0.02);
    float change = saturate((rel - hold_tolerance) / max(hold_tolerance, 1e-4));
    // The scene's motion: from a quarter of a texel a frame to three quarters, a change.
    float mv = length(motion_in.Load(int3(p, 0)) * float2(work));
    change = max(change, saturate(mv * 2.0 - 0.5));
    // Last frame's shown change at this texel (no reprojection: still texels did not move).
    float3 shown = scene.Load(int3(p, 0)).rgb;
    o = lerp(o, shown, saturate(hold) * (1.0 - change));
    a = lerp(b, a, change);
  }
  anchor_out[p] = float4(a, 1.0);
  dst[p] = float4(clamp(o, -1.0, 1.0), z);
}

// The model's change back into the scene's linear light, at the full size. The change at the
// working size goes onto the full-size proxy as a residual (the forks' matched residual: the
// same as the model's output at a working scale of 1), then the composition on the luminance.
[numthreads(8, 8, 1)]
void compose_main(uint2 p : SV_DispatchThreadID) {
  if (any(p >= size)) return;
  uint2 q = p;  // the scene texel shown at p
  bool raw = (flags & 1u) != 0u && p.x < size.x / 2;
  if ((flags & 16u) != 0u) {
    raw = p.x < size.x / 2;
    q.x = raw ? p.x + size.x / 4 : p.x - size.x / 4;
  }
  float4 c = scene.Load(int3(q, 0));
  if (raw) {
    dst[p] = c;
    return;
  }
  float W = White();
  float3 o = max(c.rgb, 0.0) / W;
  float2 uv = (float2(q) + 0.5) / float2(size);
  float3 pr = Knee(o);
  // t1: the stabilised change (stabilize_main) at the working size, upright.
  float3 delta = model.SampleLevel(lin, Orient(uv), 0).rgb;
  float3 m = SrgbToLin(LinToSrgb(pr) + delta);
  if ((flags & 12u) != 0u) {
    // Diagnostics: the model's output or its input as they are, back in the scene's light.
    dst[p] = float4(((flags & 4u) != 0u ? m : pr) * W, c.a);
    return;
  }
  float Lo = Luma(o), Lp = Luma(pr), Lm = Luma(m);
  float3 up = o;
  if (Lm > 1e-5) {
    float ratio = Lo < Lp ? Lo / max(Lp, 1e-6) : (Lm + max(0.0, Lo - Lp)) / Lm;
    up = lerp(o, m * ratio, saturate(transfer));
  }
  // The clamp on a target luminance Lt, reached by both ends of the colour lerp (scaling by
  // b / r with an offset in r let dark output through far past 1 / MaxRatio).
  float Lu = Luma(up);
  float r = (Lu + 1.0 / 512.0) / (Lo + 1.0 / 512.0);
  float g = pow(max(r, 1e-6), 1.0 + max(transfer - 1.0, 0.0));
  float b = g;
  if (max_ratio > 0.0) {
    float mr = max(max_ratio, 1.0);
    b = clamp(g, 1.0 / mr, mr);
  }
  float Lt = b * Lo;
  float3 keep = o;
  if (Lo > 1e-6) keep = o * (Lt / Lo);
  float3 took = keep;
  if (Lu > 1e-6) took = up * (Lt / Lu);
  float k = saturate(colour);
  float3 res = (flags & 256u) != 0u && k > 0.0 && k < 1.0 ? OklabMix(keep, took, k, Lt)
                                                          : lerp(keep, took, k);
  float3 outc = min(max(res, 0.0) * W, 31.875);
  if (any(isnan(outc)) || any(isinf(outc))) outc = c.rgb;
  dst[p] = float4(outc, c.a);
}
)";

// A table a pass: t0-t5, u0-u4.
constexpr uint32_t kSceneSrvs = 6, kSceneUavs = 5;
constexpr uint32_t kSceneViews = kSceneSrvs + kSceneUavs;
constexpr DXGI_FORMAT kSceneDepthFormat = DXGI_FORMAT_R32_FLOAT;
constexpr DXGI_FORMAT kSceneMotionFormat = DXGI_FORMAT_R16G16_FLOAT;
enum SceneTable : uint32_t {
  kMeterTable,
  kExposureTable,
  kEncodeTable,
  kStabilizeTable,
  kComposeTable,
  kChainTable,
  kCheckTable,
  kTables
};

struct SceneConstants {
  uint32_t size[2];
  float max_ratio, transfer, colour, white_fixed, dt;
  uint32_t flags;
  uint32_t work[2];
  uint32_t render[2];
  float tau_up, tau_down, dead_band, stability;
  float hold, hold_tolerance, mv_still, pad;
};
static_assert(sizeof(SceneConstants) == 80);

}  // namespace

NeuralPass::Stage NeuralPass::StageSetting() {
  const std::string s = REXCVAR_GET(rexnative_dlss5_stage);
  return s == "scene" ? Stage::kScene : s == "front" ? Stage::kFront : Stage::kAuto;
}

bool NeuralPass::CreateScenePasses() {
  if (scene_compose_pso_) return true;
  // The exposure buffer: zeros (W unset).
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = kExposureBytes;
  bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (!scene_exposure_ &&
      Failed(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, kUav, nullptr,
                                              IID_PPV_ARGS(&scene_exposure_)),
             "DLSS 5 exposure buffer"))
    return false;
  const D3D12_DESCRIPTOR_RANGE ranges[2] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSceneSrvs, 0, 0, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kSceneUavs, 0, 0, kSceneSrvs},
  };
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  params[0].DescriptorTable = {2, ranges};
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants = {0, 0, sizeof(SceneConstants) / 4};
  D3D12_STATIC_SAMPLER_DESC sampler = {};
  sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.MaxLOD = D3D12_FLOAT32_MAX;
  sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  const D3D12_ROOT_SIGNATURE_DESC rs = {2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
  ComPtr<ID3DBlob> blob, err;
  const D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                         kSceneViews * kTables * D3D12Device::kFramesInFlight,
                                         D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
  if (Failed(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err),
             "DLSS 5 scene root signature serialize") ||
      Failed(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(&scene_signature_)),
             "DLSS 5 scene root signature") ||
      Failed(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&scene_heap_)), "DLSS 5 scene heap"))
    return false;
  scene_stride_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const pD3DCompile compile = D3DCompiler();
  constexpr char kName[] = "rexnative_dlss5_scene.hlsl";
  // std::addressof: ComPtr's operator& is its own.
  ComPtr<ID3D12PipelineState>* psos[] = {std::addressof(scene_meter_pso_),
                                         std::addressof(scene_exposure_pso_),
                                         std::addressof(scene_encode_pso_),
                                         std::addressof(scene_stabilize_pso_),
                                         std::addressof(scene_compose_pso_),
                                         std::addressof(scene_chain_pso_),
                                         std::addressof(scene_check_pso_)};
  const char* entries[] = {"meter_main", "exposure_main", "encode_main", "stabilize_main",
                           "compose_main", "chain_main", "check_main"};
  static_assert(std::size(entries) == kTables);
  for (uint32_t i = 0; i < kTables; ++i) {
    ComPtr<ID3DBlob> code, error;
    if (!compile ||
        FAILED(compile(kSceneHlsl, sizeof(kSceneHlsl) - 1, kName, nullptr, nullptr, entries[i],
                       "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error))) {
      REXLOG_ERROR("ReXNative DLSS 5: {} {}: {}", kName, entries[i],
                   error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
      return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = scene_signature_.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (Failed(device_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&*psos[i])), kName))
      return false;
  }
  return true;
}

void NeuralPass::Retire(ComPtr<ID3D12Resource>& r, uint64_t frame) {
  if (r) retired_.push_back({frame, std::move(r)});
  r.Reset();
}

bool NeuralPass::CreateSceneTargets(uint64_t frame, uint32_t width, uint32_t height,
                                    uint32_t work_width, uint32_t work_height,
                                    uint32_t mask_width, uint32_t mask_height) {
  D3D12_HEAP_PROPERTIES hp = {};
  hp.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d = {};
  d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  d.DepthOrArraySize = 1;
  d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  if (!scene_proxy_ || width != scene_width_ || height != scene_height_ ||
      work_width != scene_work_width_ || work_height != scene_work_height_) {
    // The frames in flight may still read the old ones: they go when those are done.
    Retire(scene_proxy_, frame);
    Retire(scene_model_[0], frame);
    Retire(scene_model_[1], frame);
    Retire(scene_composed_, frame);
    Retire(scene_depth_w_, frame);
    Retire(scene_motion_w_, frame);
    Retire(scene_history_[0], frame);
    Retire(scene_history_[1], frame);
    Retire(scene_chain_[0], frame);
    Retire(scene_chain_[1], frame);
    Retire(scene_anchor_[0], frame);
    Retire(scene_anchor_[1], frame);
    Retire(scene_motion_checked_, frame);
    Retire(scene_proxy_prev_, frame);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    d.Width = work_width;
    d.Height = work_height;
    d.Format = kSceneDepthFormat;
    if (Failed(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kUav, nullptr,
                                                IID_PPV_ARGS(&scene_depth_w_)),
               "DLSS 5 depth at the working size"))
      return false;
    d.Format = kSceneMotionFormat;
    if (Failed(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kUav, nullptr,
                                                IID_PPV_ARGS(&scene_motion_w_)),
               "DLSS 5 motion at the working size"))
      return false;
    for (ComPtr<ID3D12Resource>* r :
         {std::addressof(scene_chain_[0]), std::addressof(scene_chain_[1]),
          std::addressof(scene_motion_checked_)})
      if (Failed(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kUav, nullptr,
                                                  IID_PPV_ARGS(&*r)),
                 "DLSS 5 chained motion"))
        return false;
    scene_chain_state_[0] = scene_chain_state_[1] = scene_motion_checked_state_ = kUav;
    scene_guides_state_ = kUav;
    d.Format = kSceneFormat;
    for (ComPtr<ID3D12Resource>* r :
         {std::addressof(scene_history_[0]), std::addressof(scene_history_[1]),
          std::addressof(scene_anchor_[0]), std::addressof(scene_anchor_[1]),
          std::addressof(scene_proxy_prev_)})
      if (Failed(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kUav, nullptr,
                                                  IID_PPV_ARGS(&*r)),
                 "DLSS 5 change history"))
        return false;
    scene_history_state_[0] = scene_history_state_[1] = kUav;
    scene_anchor_state_[0] = scene_anchor_state_[1] = scene_proxy_prev_state_ = kUav;
    scene_proxy_prev_valid_ = false;
    scene_history_valid_ = false;
    for (ComPtr<ID3D12Resource>* r :
         {std::addressof(scene_proxy_), std::addressof(scene_model_[0]),
          std::addressof(scene_model_[1])})
      if (Failed(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kUav, nullptr,
                                                  IID_PPV_ARGS(&*r)),
                 "DLSS 5 scene texture"))
        return false;
    d.Width = width;
    d.Height = height;
    if (Failed(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, kUav, nullptr,
                                                IID_PPV_ARGS(&scene_composed_)),
               "DLSS 5 scene composed frame"))
      return false;
    scene_proxy_state_ = scene_model_state_[0] = scene_model_state_[1] = scene_composed_state_ =
        kUav;
    scene_width_ = width;
    scene_height_ = height;
    scene_work_width_ = work_width;
    scene_work_height_ = work_height;
  }
  if (!scene_mask_ || mask_width != scene_mask_width_ || mask_height != scene_mask_height_) {
    Retire(scene_mask_, frame);
    // The control mask: R the intensity, G the local tone, B the local structure (the DLSS 5
    // header); white, the full effect everywhere.
    d.Width = mask_width;
    d.Height = mask_height;
    d.Format = kMaskFormat4;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE white = {};
    white.Format = kMaskFormat4;
    white.Color[0] = white.Color[1] = white.Color[2] = white.Color[3] = 1.0f;
    if (Failed(device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                D3D12_RESOURCE_STATE_RENDER_TARGET, &white,
                                                IID_PPV_ARGS(&scene_mask_)),
               "DLSS 5 scene control mask"))
      return false;
    if (!scene_mask_rtv_) {
      D3D12_DESCRIPTOR_HEAP_DESC hd = {};
      hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
      hd.NumDescriptors = 1;
      if (Failed(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&scene_mask_rtv_)),
                 "DLSS 5 scene RTV heap"))
        return false;
    }
    device_->CreateRenderTargetView(scene_mask_.Get(), nullptr,
                                    scene_mask_rtv_->GetCPUDescriptorHandleForHeapStart());
    scene_mask_cleared_ = false;
    scene_mask_width_ = mask_width;
    scene_mask_height_ = mask_height;
  }
  return true;
}

void NeuralPass::SceneDispatch(CommandStream* list, uint64_t frame, uint32_t table,
                               ID3D12PipelineState* pso, const SceneViews& v, uint32_t groups_x,
                               uint32_t groups_y, const void* constants) {
  const uint32_t first =
      (uint32_t(frame % D3D12Device::kFramesInFlight) * kTables + table) * kSceneViews;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu = scene_heap_->GetCPUDescriptorHandleForHeapStart();
  cpu.ptr += size_t(first) * scene_stride_;
  static constexpr DXGI_FORMAT kNullSrv[kSceneSrvs] = {kSceneFormat,      kSceneFormat,
                                                       kSceneFormat,      kSceneDepthFormat,
                                                       kSceneMotionFormat, kSceneFormat};
  for (uint32_t i = 0; i < kSceneSrvs; ++i) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = v.srv_format[i] != DXGI_FORMAT_UNKNOWN ? v.srv_format[i]
                : v.srv[i]                             ? v.srv[i]->GetDesc().Format
                                                       : kNullSrv[i];
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    device_->CreateShaderResourceView(v.srv[i], &sd, cpu);
    cpu.ptr += scene_stride_;
  }
  D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = kSceneFormat;
  ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  device_->CreateUnorderedAccessView(v.dst, nullptr, &ud, cpu);
  cpu.ptr += scene_stride_;
  D3D12_UNORDERED_ACCESS_VIEW_DESC bd = {};
  bd.Format = DXGI_FORMAT_R32_TYPELESS;
  bd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  bd.Buffer.NumElements = kExposureBytes / 4;
  bd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
  device_->CreateUnorderedAccessView(scene_exposure_.Get(), nullptr, &bd, cpu);
  cpu.ptr += scene_stride_;
  ud.Format = kSceneDepthFormat;
  device_->CreateUnorderedAccessView(v.depth_out, nullptr, &ud, cpu);
  cpu.ptr += scene_stride_;
  ud.Format = kSceneMotionFormat;
  device_->CreateUnorderedAccessView(v.motion_out, nullptr, &ud, cpu);
  cpu.ptr += scene_stride_;
  ud.Format = kSceneFormat;
  device_->CreateUnorderedAccessView(v.anchor_out, nullptr, &ud, cpu);
  D3D12_GPU_DESCRIPTOR_HANDLE gpu = scene_heap_->GetGPUDescriptorHandleForHeapStart();
  gpu.ptr += uint64_t(first) * scene_stride_;
  ID3D12DescriptorHeap* heaps[] = {scene_heap_.Get()};
  list->SetDescriptorHeaps(1, heaps);
  list->SetComputeRootSignature(scene_signature_.Get());
  list->SetPipelineState(pso);
  list->SetComputeRootDescriptorTable(0, gpu);
  list->SetComputeRoot32BitConstants(1, sizeof(SceneConstants) / 4, constants, 0);
  list->Dispatch(groups_x, groups_y, 1);
}

namespace {

float HalfToFloat(uint16_t h) {
  const uint32_t sign = uint32_t(h & 0x8000) << 16, exp = (h >> 10) & 0x1F, man = h & 0x3FF;
  if (exp == 0) {  // zero or subnormal
    const float f = std::ldexp(float(man), -24);
    return (h & 0x8000) ? -f : f;
  }
  const uint32_t bits = exp == 31 ? sign | 0x7F800000 | (man << 13)
                                  : sign | ((exp + 112) << 23) | (man << 13);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

}  // namespace

void NeuralPass::DumpRecord(CommandStream* list, uint64_t frame, ID3D12Resource* input,
                            D3D12_RESOURCE_STATES* input_state, ID3D12Resource* output,
                            D3D12_RESOURCE_STATES* output_state) {
  const D3D12_RESOURCE_DESC desc = input->GetDesc();
  UINT64 bytes = 0;
  device_->GetCopyableFootprints(&desc, 0, 1, 0, &dump_fp_, nullptr, nullptr, &bytes);
  D3D12_HEAP_PROPERTIES rp = {};
  rp.Type = D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC rd = {};
  rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
  rd.SampleDesc.Count = 1;
  rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  for (int i = 0; i < 3; ++i) {
    rd.Width = i < 2 ? bytes : kExposureBytes;
    if (Failed(device_->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rd,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&dump_[i])),
               "DLSS 5 dump readback"))
      return;
  }
  ID3D12Resource* src[2] = {input, output};
  D3D12_RESOURCE_STATES* state[2] = {input_state, output_state};
  for (int i = 0; i < 2; ++i) {
    const D3D12_RESOURCE_STATES before = *state[i];
    D3D12_RESOURCE_BARRIER b = TransitionBarrier(src[i], before, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION d = {}, s = {};
    d.pResource = dump_[i].Get();
    d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint = dump_fp_;
    s.pResource = src[i];
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
    b = TransitionBarrier(src[i], D3D12_RESOURCE_STATE_COPY_SOURCE, before);
    list->ResourceBarrier(1, &b);
  }
  D3D12_RESOURCE_BARRIER b =
      TransitionBarrier(scene_exposure_.Get(), kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->ResourceBarrier(1, &b);
  list->CopyBufferRegion(dump_[2].Get(), 0, scene_exposure_.Get(), 0, 32);
  b = TransitionBarrier(scene_exposure_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
  list->ResourceBarrier(1, &b);
  dump_frame_ = frame;
}

void NeuralPass::DumpWrite() {
  const uint32_t w = dump_fp_.Footprint.Width, h = dump_fp_.Footprint.Height;
  const uint32_t pitch = dump_fp_.Footprint.RowPitch;
  void* p[3] = {};
  for (int i = 0; i < 3; ++i)
    if (!dump_[i] || FAILED(dump_[i]->Map(0, nullptr, &p[i]))) return;
  std::vector<uint8_t> rgb[3];
  for (auto& v : rgb) v.resize(size_t(w) * h * 3);
  double sum_in = 0, sum_out = 0, sum_abs = 0, sum_signed = 0;
  uint64_t moved = 0;
  for (uint32_t y = 0; y < h; ++y) {
    const auto* a = reinterpret_cast<const uint16_t*>(static_cast<uint8_t*>(p[0]) + size_t(y) * pitch);
    const auto* m = reinterpret_cast<const uint16_t*>(static_cast<uint8_t*>(p[1]) + size_t(y) * pitch);
    for (uint32_t x = 0; x < w; ++x) {
      float dmax = 0.0f;
      for (int c = 0; c < 3; ++c) {
        const float vi = std::clamp(HalfToFloat(a[x * 4 + c]), 0.0f, 1.0f);
        const float vo = std::clamp(HalfToFloat(m[x * 4 + c]), 0.0f, 1.0f);
        const size_t o = (size_t(y) * w + x) * 3 + c;
        rgb[0][o] = uint8_t(std::lround(vi * 255.0f));
        rgb[1][o] = uint8_t(std::lround(vo * 255.0f));
        rgb[2][o] = uint8_t(std::lround(std::clamp(0.5f + (vo - vi) * 4.0f, 0.0f, 1.0f) * 255.0f));
        sum_in += vi;
        sum_out += vo;
        sum_abs += std::abs(vo - vi);
        sum_signed += vo - vi;
        dmax = std::max(dmax, std::abs(vo - vi));
      }
      if (dmax * 255.0f > 8.0f) ++moved;
    }
  }
  const float* expo = static_cast<const float*>(p[2]);
  const double n = double(w) * h * 3;
  const int32_t index = REXCVAR_GET(rexnative_dlss5_dump);
  REXLOG_INFO("ReXNative DLSS 5 dump {} (frame {}, {}x{}): input mean {:.1f}, output mean {:.1f}, "
              "mean |change| {:.2f}, mean change {:+.2f} (of 255), {:.1f} % of texels moved more "
              "than 8; white point {:.4f}; {} history resets in {} frames",
              index, dump_frame_, w, h, sum_in / n * 255.0, sum_out / n * 255.0,
              sum_abs / n * 255.0, sum_signed / n * 255.0, 100.0 * double(moved) / (double(w) * h),
              expo[4], scene_total_resets_, scene_runs_);
  if (const std::string dir = REXCVAR_GET(rexnative_capture_dir); !dir.empty()) {
    const char* names[3] = {"input", "output", "change"};
    for (int i = 0; i < 3; ++i) {
      const std::filesystem::path path = std::filesystem::path(dir) /
                                         ("dlss5-" + std::to_string(index) + "-" + names[i] + ".png");
      present_debug::WritePng(path.wstring().c_str(), rgb[i], w, h);
    }
  }
  for (auto& d : dump_) {
    d->Unmap(0, nullptr);
    d.Reset();
  }
  dump_frame_ = UINT64_MAX;
}

void NeuralPass::ReadScene(CommandStream* list, uint64_t frame) {
  if (scene_readback_frame_ != UINT64_MAX && frame < scene_readback_frame_ + 30) return;
  if (!scene_readback_) {
    D3D12_HEAP_PROPERTIES rp = {};
    rp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = kExposureBytes;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* p = nullptr;
    if (Failed(device_->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &rd,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&scene_readback_)),
               "DLSS 5 exposure readback") ||
        FAILED(scene_readback_->Map(0, nullptr, &p)))
      return;
    scene_readback_data_ = static_cast<const float*>(p);
  } else if (scene_readback_data_ && scene_readback_frame_ != UINT64_MAX) {
    // The copy made 30 frames ago, long done on the GPU.
    const auto* u = reinterpret_cast<const uint32_t*>(scene_readback_data_);
    NoteDepthBands(u[8], u[9], u[10], u[11]);
    if (REXCVAR_GET(rexnative_dlss5_log_white) && StageSetting() != Stage::kFront) {
      REXLOG_INFO("ReXNative DLSS 5 (scene): white point {:.4f} (log2 {:.2f}) at frame {}, {} "
                  "history resets since the last line", scene_readback_data_[4],
                  scene_readback_data_[0], scene_readback_frame_, scene_resets_);
      scene_resets_ = 0;
    }
  }
  D3D12_RESOURCE_BARRIER b =
      TransitionBarrier(scene_exposure_.Get(), kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->ResourceBarrier(1, &b);
  list->CopyBufferRegion(scene_readback_.Get(), 0, scene_exposure_.Get(), 0, 48);
  b = TransitionBarrier(scene_exposure_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
  list->ResourceBarrier(1, &b);
  scene_readback_frame_ = frame;
}

void NeuralPass::NoteDepthBands(uint32_t top_sum, uint32_t top_count, uint32_t bottom_sum,
                                uint32_t bottom_count) {
  if (top_count < 256 || bottom_count < 256) return;
  // How near each band is on average (0 the far plane): one at least four times as near as the
  // other and 0.01 nearer, so not both at the far plane (a sky, a flat 2D scene), is a reading.
  // The ground under a car is that near (Forza Horizon: 0.077 at the top as drawn, 0.001 at the
  // bottom); a ship's hull or a ceiling over a cutscene's camera, with space or a far room under
  // it, is not (Halo CEA: 0.0039 and 0.0006 as Keyes looks out of the bridge, 0.0206 and 0.0066
  // in the menu). At twice as near and 0.002 those turned Halo's picture upside down for seconds:
  // the finished image upright and the model's depth and motion turned under it.
  const float top = float(top_sum) / 16.0f / float(top_count);
  const float bottom = float(bottom_sum) / 16.0f / float(bottom_count);
  int reading = top > 4.0f * bottom + 0.01f ? 1 : bottom > 4.0f * top + 0.01f ? 0 : -1;
  if (reading < 0) return;
  const int now = depth_flip_y_ >= 0 ? depth_flip_y_ : int(viewport_flip_y_);
  if (reading == now) {
    depth_flip_votes_ = 0;
    if (depth_flip_y_ < 0) depth_flip_y_ = now;
    return;
  }
  // A game that turns its picture does so in all its scenes, while a camera looks up at a ceiling
  // or down a cliff for seconds: three readings in a row decide at first (90 frames), ten change
  // the way known (300 frames).
  if (++depth_flip_votes_ < (depth_flip_y_ < 0 ? 3 : 10)) return;
  depth_flip_votes_ = 0;
  depth_flip_y_ = reading;
  REXLOG_INFO("ReXNative DLSS 5: the scene's depth is nearest at the {} of the picture as drawn "
              "(mean nearness {:.4f} at the top, {:.4f} at the bottom): {}",
              reading ? "top" : "bottom", top, bottom,
              reading ? "drawn upside down" : "drawn upright");
}

void NeuralPass::ResolveOrientation(bool viewport_x, bool viewport_y, bool* flip_x,
                                    bool* flip_y) {
  viewport_flip_y_ = viewport_y;
  *flip_x = viewport_x;
  *flip_y = depth_flip_y_ >= 0 ? depth_flip_y_ != 0 : viewport_y;
  if (const std::string o = REXCVAR_GET(rexnative_dlss5_orientation); o != "auto") {
    *flip_x = o == "mirrored" || o == "turned";
    *flip_y = o == "upside_down" || o == "turned";
  }
  if (const int orientation = 1 + int(*flip_x) + 2 * int(*flip_y);
      orientation != scene_orientation_logged_) {
    scene_orientation_logged_ = orientation;
    static constexpr const char* kWays[] = {"upright", "mirrored left to right", "upside down",
                                            "turned 180 degrees"};
    REXLOG_INFO("ReXNative DLSS 5: the scene is drawn {}{}", kWays[orientation - 1],
                orientation == 1 ? "" : "; the model is given it upright");
  }
}

bool NeuralPass::OrientGuides(CommandStream* list, uint64_t frame, const SceneInputs& in,
                              uint32_t work_width, uint32_t work_height, bool flip_x,
                              bool flip_y) {
  if (!in.depth || !in.motion || !CreateScenePasses() ||
      !CreateSceneTargets(frame, work_width, work_height, work_width, work_height, work_width,
                          work_height))
    return false;
  SceneConstants c = {};
  c.size[0] = c.work[0] = work_width;
  c.size[1] = c.work[1] = work_height;
  c.render[0] = in.render_width;
  c.render[1] = in.render_height;
  c.white_fixed = 1.0f;
  c.flags = (flip_x ? 2048u : 0u) | (flip_y ? 4096u : 0u) | (in.depth_inverted ? 8192u : 0u);
  D3D12_RESOURCE_BARRIER bs[3];
  uint32_t nb = 0;
  if (scene_guides_state_ != kUav) {
    bs[nb++] = TransitionBarrier(scene_depth_w_.Get(), scene_guides_state_, kUav);
    bs[nb++] = TransitionBarrier(scene_motion_w_.Get(), scene_guides_state_, kUav);
  }
  if (scene_proxy_state_ != kUav)
    bs[nb++] = TransitionBarrier(scene_proxy_.Get(), scene_proxy_state_, kUav);
  if (nb) list->ResourceBarrier(nb, bs);
  scene_guides_state_ = scene_proxy_state_ = kUav;
  // The depth bands' sums cleared (the exposure pass, with no meter's sums: the white point as it
  // was), then the encode with no scene (its proxy black, unused): the guides and the bands.
  SceneDispatch(list, frame, kExposureTable, scene_exposure_pso_.Get(), SceneViews{}, 1, 1, &c);
  D3D12_RESOURCE_BARRIER ub = {};
  ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  ub.UAV.pResource = scene_exposure_.Get();
  list->ResourceBarrier(1, &ub);
  SceneViews encode;
  encode.srv[3] = in.depth;
  encode.srv_format[3] = in.depth_srv_format;
  encode.srv[4] = in.motion;
  encode.dst = scene_proxy_.Get();
  encode.depth_out = scene_depth_w_.Get();
  encode.motion_out = scene_motion_w_.Get();
  SceneDispatch(list, frame, kEncodeTable, scene_encode_pso_.Get(), encode, (work_width + 7) / 8,
                (work_height + 7) / 8, &c);
  bs[0] = TransitionBarrier(scene_depth_w_.Get(), kUav, kRead);
  bs[1] = TransitionBarrier(scene_motion_w_.Get(), kUav, kRead);
  list->ResourceBarrier(2, bs);
  scene_guides_state_ = kRead;
  list->ResourceBarrier(1, &ub);
  ReadScene(list, frame);
  return true;
}

void NeuralPass::AfterUpscale(CommandStream* list, uint64_t frame, const Dlss& dlss,
                              const SceneInputs& in, uint32_t output_width,
                              uint32_t output_height) {
  if (!Requested() || StageSetting() == Stage::kScene || front_unusable_ ||
      !dlss.neural_available() || REXCVAR_GET(rexnative_dlss5_paused) || !Dlss5Wanted())
    return;
  // The size the front stage last ran at, or the output's at the working scale.
  uint32_t w = width_, h = height_;
  if (!w || !h) {
    const double scale = CurrentDlss5Values().scale;
    w = std::max(8u, uint32_t(std::lround(output_width * scale)));
    h = std::max(8u, uint32_t(std::lround(output_height * scale)));
  }
  bool flip_x, flip_y;
  ResolveOrientation(in.flip_x, in.flip_y, &flip_x, &flip_y);
  if (!OrientGuides(list, frame, in, w, h, flip_x, flip_y)) return;
  guides_frame_ = frame;
  guides_width_ = w;
  guides_height_ = h;
  guides_flip_x_ = flip_x;
  guides_flip_y_ = flip_y;
}

bool NeuralPass::SceneWanted(const Dlss& dlss, uint64_t frame) {
  if (!Requested() || !dlss.neural_available() || REXCVAR_GET(rexnative_dlss5_paused))
    return false;
  const Stage stage = StageSetting();
  if (stage == Stage::kFront || (stage == Stage::kAuto && FrontActive(frame))) {
    if (scene_stage_logged_ != 2 && stage == Stage::kAuto) {
      scene_stage_logged_ = 2;
      REXLOG_INFO("ReXNative DLSS 5: on the finished image before the HUD (the game composites "
                  "one)");
    }
    return false;
  }
  if (stage == Stage::kAuto && scene_stage_logged_ != 1) {
    scene_stage_logged_ = 1;
    REXLOG_INFO("ReXNative DLSS 5: on the scene ({})",
                front_unusable_ ? "the finished image is in a format it does not take"
                                : "no finished image before a HUD seen");
  }
  const bool racing = Dlss5Wanted();
  if (racing != scene_racing_) {
    scene_racing_ = racing;
    REXLOG_INFO("ReXNative DLSS 5 (scene): {}", racing ? "on" : "the front end: off");
  }
  return racing;
}

bool NeuralPass::ProcessScene(CommandStream* list, uint64_t frame, Dlss& dlss, RenderTarget* scene,
                              uint32_t width, uint32_t height, const SceneInputs& in) {
  if (!scene || !in.depth || !in.motion || !width || !height ||
      scene->resource_format != kSceneFormat || scene_done_frame_ == frame)
    return false;
  scene_done_frame_ = frame;
  // A dump recorded kFramesInFlight + 2 frames ago is done on the GPU.
  if (dump_frame_ != UINT64_MAX && dump_frame_ + D3D12Device::kFramesInFlight + 2 < frame)
    DumpWrite();
  // Resources replaced kFramesInFlight + 2 frames ago are no longer in use.
  std::erase_if(retired_, [frame](const auto& r) {
    return r.first + D3D12Device::kFramesInFlight + 2 < frame;
  });
  // The model's working size (--rexnative_dlss5_scale, the forks' WorkingScale; its cost falls
  // with the square); the comparison split needs the full one.
  const int32_t split = REXCVAR_GET(rexnative_dlss5_split);
  double work_scale = CurrentDlss5Values().scale;
  if (split == 2) work_scale = 1.0;
  uint32_t work_width = width, work_height = height;
  if (work_scale < 0.999) {
    work_width = std::max(8u, uint32_t(std::lround(width * work_scale)));
    work_height = std::max(8u, uint32_t(std::lround(height * work_scale)));
  }
  if (!CreateScenePasses() || !CreateSceneTargets(frame, width, height, work_width, work_height,
                                                  work_width, work_height))
    return false;
  if (!scene_logged_) {
    scene_logged_ = true;
    REXLOG_INFO("ReXNative DLSS 5 (scene): on the HDR scene after DLAA, {}x{}, the model at "
                "{}x{} (depth and motion {}x{}), white point {}", width, height, work_width,
                work_height, in.render_width, in.render_height,
                REXCVAR_GET(rexnative_dlss5_white) > 0.0 ? "fixed" : "metered");
  }

  Dlss::NeuralFrame nf;
  uint32_t passes = 1;
  ReadSettings(nf.settings, passes);
  const bool gap = scene_last_frame_ + 1 != frame;
  scene_last_frame_ = frame;
  if (gap || in.reset) ++scene_resets_;
  bool flip_x, flip_y;
  ResolveOrientation(in.flip_x, in.flip_y, &flip_x, &flip_y);
  // The model's picture turned the other way up: its histories start over.
  const int orientation = int(flip_x) + 2 * int(flip_y);
  const bool turned = orientation != scene_orientation_;
  scene_orientation_ = orientation;
  const bool reset = in.reset || gap || turned;
  // --rexnative_dlss5_reuse: the frames between two that run the model (not with the diagnostic
  // views or the full-size comparison, which show the model's own output).
  const uint32_t reuse = REXCVAR_GET(rexnative_dlss5_view) != 0 || split == 2
                             ? 0u
                             : uint32_t(std::clamp(REXCVAR_GET(rexnative_dlss5_reuse), 0, 2));
  const bool infer = reuse == 0 || reset || !scene_history_valid_ || scene_carried_ >= reuse;
  if (reuse != scene_reuse_logged_) {
    scene_reuse_logged_ = reuse;
    REXLOG_INFO("ReXNative DLSS 5 (scene): the model on {}", reuse == 0   ? "every frame"
                                                             : reuse == 1 ? "one frame in two"
                                                                          : "one frame in three");
  }

  SceneConstants c = {};
  c.size[0] = width;
  c.size[1] = height;
  // 0 (or less): no clamp, the change as the model made it.
  const double max_ratio = REXCVAR_GET(rexnative_dlss5_max_ratio);
  c.max_ratio = max_ratio <= 0.0 ? 0.0f : float(std::clamp(max_ratio, 1.0, 16.0));
  const Dlss5Values look = CurrentDlss5Values();  // the look's, or the separate settings
  c.transfer = look.transfer;
  c.colour = look.colour;
  c.white_fixed = float(std::max(REXCVAR_GET(rexnative_dlss5_white), 0.0));
  c.dt = std::clamp(in.frame_ms * 0.001f, 0.0f, 0.25f);
  c.flags = (split == 1 ? 1u : 0u) | (gap ? 2u : 0u) |
            (REXCVAR_GET(rexnative_dlss5_view) == 1 ? 4u : 0u) |
            (REXCVAR_GET(rexnative_dlss5_view) == 2 ? 8u : 0u) | (split == 2 ? 16u : 0u) |
            (REXCVAR_GET(rexnative_dlss5_colour_space) == "oklab" ? 256u : 0u) |
            0u;
  c.flags |= (flip_x ? 2048u : 0u) | (flip_y ? 4096u : 0u) | (in.depth_inverted ? 8192u : 0u);
  c.work[0] = work_width;
  c.work[1] = work_height;
  c.render[0] = in.render_width;
  c.render[1] = in.render_height;
  c.tau_up = float(std::clamp(REXCVAR_GET(rexnative_dlss5_meter_up), 0.05, 60.0));
  c.tau_down = float(std::clamp(REXCVAR_GET(rexnative_dlss5_meter_down), 0.05, 60.0));
  c.dead_band = float(std::clamp(REXCVAR_GET(rexnative_dlss5_meter_band), 0.0, 4.0));
  c.stability = look.stability;
  c.hold = float(std::clamp(REXCVAR_GET(rexnative_dlss5_hold), 0.0, 1.0));
  c.hold_tolerance = float(std::clamp(REXCVAR_GET(rexnative_dlss5_hold_tolerance), 0.001, 1.0));
  c.mv_still = float(std::clamp(REXCVAR_GET(rexnative_dlss5_mv_still), 0.0, 1.0));

  D3D12_RESOURCE_BARRIER bs[8];
  uint32_t nb = 0;
  auto to = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES* state, D3D12_RESOURCE_STATES after) {
    if (*state == after) return;
    bs[nb++] = TransitionBarrier(r, *state, after);
    *state = after;
  };
  auto flush = [&] {
    if (nb) list->ResourceBarrier(nb, bs);
    nb = 0;
  };
  auto uav_barrier = [&](ID3D12Resource* r) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    list->ResourceBarrier(1, &b);
  };

  // The scene readable (DLSS SR's writes done), the mask white once.
  to(scene->resource.Get(), &scene->state, kRead);
  if (!scene_mask_cleared_) {
    const float one[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    flush();
    list->ClearRenderTargetView(scene_mask_rtv_->GetCPUDescriptorHandleForHeapStart(), one, 0,
                                nullptr);
    bs[nb++] = TransitionBarrier(scene_mask_.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kRead);
    scene_mask_cleared_ = true;
  }
  to(scene_proxy_.Get(), &scene_proxy_state_, kUav);
  flush();

  // Meter and white point (the DLAA output, before the model writes anything), then the proxy
  // and the model's guides at its working size.
  SceneViews meter;
  meter.srv[0] = scene->resource.Get();
  if (c.white_fixed <= 0.0f) {
    SceneDispatch(list, frame, kMeterTable, scene_meter_pso_.Get(), meter, (width + 63) / 64,
                  (height + 63) / 64, &c);
    uav_barrier(scene_exposure_.Get());
  }
  // The white point (with no meter's sums, as it was), and the depth bands' sums cleared.
  SceneDispatch(list, frame, kExposureTable, scene_exposure_pso_.Get(), SceneViews{}, 1, 1, &c);
  uav_barrier(scene_exposure_.Get());
  if (scene_guides_state_ != kUav) {
    bs[nb++] = TransitionBarrier(scene_depth_w_.Get(), scene_guides_state_, kUav);
    bs[nb++] = TransitionBarrier(scene_motion_w_.Get(), scene_guides_state_, kUav);
    scene_guides_state_ = kUav;
    flush();
  }
  SceneViews encode;
  encode.srv[0] = scene->resource.Get();
  encode.srv[3] = in.depth;
  encode.srv_format[3] = in.depth_srv_format;
  encode.srv[4] = in.motion;
  encode.dst = scene_proxy_.Get();
  encode.depth_out = scene_depth_w_.Get();
  encode.motion_out = scene_motion_w_.Get();
  SceneDispatch(list, frame, kEncodeTable, scene_encode_pso_.Get(), encode,
                (work_width + 7) / 8, (work_height + 7) / 8, &c);
  to(scene_proxy_.Get(), &scene_proxy_state_, kRead);
  bs[nb++] = TransitionBarrier(scene_depth_w_.Get(), kUav, kRead);
  bs[nb++] = TransitionBarrier(scene_motion_w_.Get(), kUav, kRead);
  scene_guides_state_ = kRead;
  flush();

  // The motion checked against the picture (--rexnative_dlss5_mv_check), against the last
  // frame's proxy (copied after the stabilisation, which also tests carried changes with it).
  ID3D12Resource* scene_motion = scene_motion_w_.Get();
  if (REXCVAR_GET(rexnative_dlss5_mv_check)) {
    SceneConstants kc = c;
    if (scene_proxy_prev_valid_ && !reset) kc.flags |= 512u;
    to(scene_proxy_prev_.Get(), &scene_proxy_prev_state_, kRead);
    to(scene_motion_checked_.Get(), &scene_motion_checked_state_, kUav);
    flush();
    SceneViews mc;
    mc.srv[1] = scene_proxy_prev_.Get();
    mc.srv[2] = scene_proxy_.Get();
    mc.srv[4] = scene_motion_w_.Get();
    mc.motion_out = scene_motion_checked_.Get();
    SceneDispatch(list, frame, kCheckTable, scene_check_pso_.Get(), mc, (work_width + 7) / 8,
                  (work_height + 7) / 8, &kc);
    to(scene_motion_checked_.Get(), &scene_motion_checked_state_, kRead);
    flush();
    scene_motion = scene_motion_checked_.Get();
    if (!scene_mv_check_logged_) {
      scene_mv_check_logged_ = true;
      REXLOG_INFO("ReXNative DLSS 5 (scene): the motion checked against the picture");
    }
  }

  // With reuse: this frame's motion chained back to the last frame that ran the model (every
  // frame, so the chain is there for the next inference).
  ID3D12Resource* model_motion = scene_motion;
  if (reuse > 0) {
    const uint32_t cur = scene_chain_index_ ^= 1, prev = cur ^ 1;
    SceneConstants cc = c;
    // The chain so far, unless the frame before ran the model or the textures are new.
    if (!reset && !scene_prev_inferred_ && scene_history_valid_) cc.flags |= 64u;
    to(scene_chain_[prev].Get(), &scene_chain_state_[prev], kRead);
    to(scene_chain_[cur].Get(), &scene_chain_state_[cur], kUav);
    flush();
    SceneViews ch;
    ch.srv[1] = scene_chain_[prev].Get();
    ch.srv[4] = scene_motion;
    ch.motion_out = scene_chain_[cur].Get();
    SceneDispatch(list, frame, kChainTable, scene_chain_pso_.Get(), ch, (work_width + 7) / 8,
                  (work_height + 7) / 8, &cc);
    to(scene_chain_[cur].Get(), &scene_chain_state_[cur], kRead);
    flush();
    model_motion = scene_chain_[cur].Get();
  }

  // The model: pass 1 the proxy into model 0, pass 2 model 0 into model 1, pass 3 model 1 into 0.
  // Every input at the working size: the motion's UV-space vectors scaled to its pixels.
  nf.depth = scene_depth_w_.Get();
  nf.motion = model_motion;
  nf.mask = scene_mask_.Get();
  nf.width = work_width;
  nf.height = work_height;
  nf.render_width = work_width;
  nf.render_height = work_height;
  nf.motion_scale_x = float(work_width);
  nf.motion_scale_y = float(work_height);
  nf.depth_inverted = in.depth_inverted;
  nf.reset = reset;
  ID3D12Resource* result = scene_proxy_.Get();
  uint32_t result_index = 0;
  for (uint32_t pass = 0; infer && pass < passes; ++pass) {
    const uint32_t w = pass == 1 ? 1u : 0u;
    ID3D12Resource* read = result;
    to(scene_model_[w].Get(), &scene_model_state_[w], kUav);
    flush();
    Dlss::NeuralFrame pf = nf;
    pf.color = read;
    pf.output = scene_model_[w].Get();
    // Each pass its own history: one that rejoins (more passes again) starts over. Its history
    // is the last frame that ran the model (the frames between, with reuse, did not; a gap in
    // the frames resets nf).
    pf.reset = nf.reset || scene_pass_frame_[pass] != scene_infer_frame_;
    scene_pass_frame_[pass] = frame;
    list->Call([&dlss, pf, pass](CommandStream::List* l) { dlss.EvaluateNeural(l, pf, pass); });
    to(scene_model_[w].Get(), &scene_model_state_[w], kRead);
    flush();
    result = scene_model_[w].Get();
    result_index = w;
  }
  ++scene_runs_;
  if (reset) ++scene_total_resets_;
  if (infer && REXCVAR_GET(rexnative_dlss5_dump) == int32_t(scene_runs_) &&
      dump_frame_ == UINT64_MAX && result != scene_proxy_.Get())
    DumpRecord(list, frame, scene_proxy_.Get(), &scene_proxy_state_, result,
               &scene_model_state_[result_index]);
  if (infer) scene_infer_frame_ = frame;
  scene_carried_ = infer ? 0 : scene_carried_ + 1;
  scene_prev_inferred_ = infer;

  ReadScene(list, frame);

  // The change stabilised over time (history flip-flops between two textures).
  {
    const uint32_t cur = scene_history_index_ ^= 1, prev = cur ^ 1;
    SceneConstants sc = c;
    if (!scene_history_valid_ || nf.reset) sc.flags |= 32u;
    if (!infer) sc.flags |= 128u;  // no model this frame: the last change carried
    to(scene_history_[prev].Get(), &scene_history_state_[prev], kRead);
    to(scene_history_[cur].Get(), &scene_history_state_[cur], kUav);
    to(scene_anchor_[prev].Get(), &scene_anchor_state_[prev], kRead);
    to(scene_anchor_[cur].Get(), &scene_anchor_state_[cur], kUav);
    flush();
    SceneViews st;
    st.srv[5] = scene_anchor_[prev].Get();
    st.anchor_out = scene_anchor_[cur].Get();
    st.srv[0] = scene_history_[prev].Get();
    st.srv[1] = result;
    // A carried change (no model output to read) is tested against the last frame's input.
    if (!infer && scene_proxy_prev_valid_ && !nf.reset) {
      to(scene_proxy_prev_.Get(), &scene_proxy_prev_state_, kRead);
      flush();
      st.srv[1] = scene_proxy_prev_.Get();
      sc.flags |= 1024u;
    }
    st.srv[2] = scene_proxy_.Get();
    st.srv[3] = scene_depth_w_.Get();
    st.srv[4] = scene_motion;
    st.dst = scene_history_[cur].Get();
    SceneDispatch(list, frame, kStabilizeTable, scene_stabilize_pso_.Get(), st,
                  (work_width + 7) / 8, (work_height + 7) / 8, &sc);
    to(scene_history_[cur].Get(), &scene_history_state_[cur], kRead);
    to(scene_anchor_[cur].Get(), &scene_anchor_state_[cur], kRead);
    flush();
    scene_history_valid_ = true;
    result = scene_history_[cur].Get();
  }

  // This frame's proxy kept for the next frame: the motion check and the carry test read it.
  if (REXCVAR_GET(rexnative_dlss5_mv_check) || reuse > 0) {
    to(scene_proxy_.Get(), &scene_proxy_state_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    to(scene_proxy_prev_.Get(), &scene_proxy_prev_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    flush();
    list->CopyResource(scene_proxy_prev_.Get(), scene_proxy_.Get());
    to(scene_proxy_.Get(), &scene_proxy_state_, kRead);
    to(scene_proxy_prev_.Get(), &scene_proxy_prev_state_, kRead);
    flush();
    scene_proxy_prev_valid_ = true;
  } else {
    scene_proxy_prev_valid_ = false;
  }

  // Compare mode: the frames not shown keep the scene as DLAA made it (the model still ran, for
  // its history).
  if (REXCVAR_GET(rexnative_dlss5_compare) && !((frame >> 1) & 1)) return true;

  to(scene_composed_.Get(), &scene_composed_state_, kUav);
  flush();
  SceneViews compose;
  compose.srv[0] = scene->resource.Get();
  compose.srv[1] = result;
  compose.srv[2] = scene_proxy_.Get();
  compose.dst = scene_composed_.Get();
  SceneDispatch(list, frame, kComposeTable, scene_compose_pso_.Get(), compose, (width + 7) / 8,
                (height + 7) / 8, &c);
  to(scene_composed_.Get(), &scene_composed_state_, D3D12_RESOURCE_STATE_COPY_SOURCE);
  to(scene->resource.Get(), &scene->state, D3D12_RESOURCE_STATE_COPY_DEST);
  flush();
  D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
  dst.pResource = scene->resource.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.pResource = scene_composed_.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  const D3D12_BOX box = {0, 0, 0, width, height, 1};
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
  return true;
}

}  // namespace rexnative
