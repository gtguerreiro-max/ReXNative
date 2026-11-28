// ReXNative renderer: the picture side of the frame journal (journal.h), on the presenter's
// thread. Each frame shown, one compute pass reads the front buffer as the game wrote it (before
// the display ramp) and writes into two rings on the GPU:
//   - its signature: kTilesX x kTilesY tiles, each tile's mean colour (8.8 fixed point a
//     channel) and its darkest and brightest pixel (8-bit luma), 8 bytes a tile, for the last
//     kTileSlots frames: a glitch of a few pixels for one frame moves its tile's extremes, a
//     bigger one its mean, with the frames before and after as they were;
//   - a thumbnail of kThumbW x kThumbH (a box filter), for the last --rexnative_journal_thumbs
//     frames: what the player saw before pressing the snapshot buttons.
// Nothing is read back while the game runs. A dump (journal::TakeImageDump) copies both rings
// into a readback buffer, and once that frame has completed a thread writes tiles.bin and
// thumbs.bin (the thumbnails through the display ramp, as the snapshot's PNG) into the folder;
// scripts/triage.py reads them. While the settings menu is up nothing is written into the rings,
// so a snapshot taken from it keeps the seconds before the menu.
#pragma once

#include "d3d12_device.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace rexnative {
class CommandStream;
}

namespace rexnative::present_debug {

class FrameSignature {
 public:
  static constexpr uint32_t kTilesX = 32, kTilesY = 18, kTiles = kTilesX * kTilesY;
  static constexpr uint32_t kThumbW = 256, kThumbH = 144;
  static constexpr uint32_t kTileSlots = 1024;
  // What the thumbnails need to look as shown (the presenter's ramp): the front buffer's kind.
  enum Kind : uint8_t { kNative8888 = 0, kNative2101010 = 1, kClassic = 2 };

  FrameSignature();
  ~FrameSignature();
  FrameSignature(const FrameSignature&) = delete;
  FrameSignature& operator=(const FrameSignature&) = delete;

  // With --rexnative_journal; false when it is off or its pass could not be made (logged).
  bool Initialize(ID3D12Device* device);
  bool on() const { return state_ != nullptr; }

  // The front buffer `texture` (COPY_SOURCE | ALL_SHADER_RESOURCE, read as `format` with the
  // component `mapping`), `width` x `height` at its top left, into the rings.
  void Record(ID3D12Device* device, CommandStream* list, ID3D12Resource* texture,
              DXGI_FORMAT format, uint32_t mapping, uint32_t width, uint32_t height,
              uint64_t frame, Kind kind);
  // Copies the rings into a readback buffer in this frame (`fence`); Poll writes them into `dir`
  // once it completed, `shade` taking each thumbnail (RGB) to the colours shown.
  using Shade = std::function<void(Kind kind, std::vector<uint8_t>* rgb)>;
  void Dump(ID3D12Device* device, CommandStream* list, uint64_t fence,
            const std::filesystem::path& dir, Shade shade);
  // Each frame: a dump whose frame completed is written (on a thread of its own).
  void Poll(uint64_t completed_fence);
  // Once the list with the dump's copy was submitted: waits for the GPU and the writing.
  void Finish(D3D12Device& device);

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace rexnative::present_debug
