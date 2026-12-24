/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own system screens laid over the title.       *
 ******************************************************************************
 */

#ifndef XENIA_APP_B360_XAM_OVERLAY_H_
#define XENIA_APP_B360_XAM_OVERLAY_H_

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

#include "xenia/ui/immediate_drawer.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/ui_drawer.h"

namespace xe {
class Emulator;
namespace app {

// With --b360_xam_lle, the console's xam.xex draws its system screens (Sign In,
// the keyboard, message boxes, the Guide...) into a surface of its own and
// hands it to the kernel with VdSetSystemCommandBuffer; on the console the
// display hardware lays that surface over the title's picture. This drawer does
// the same over Xenia's guest output: it reads the surface from guest memory
// (resolves reach it with readback_resolve), untiles it, and draws it with the
// immediate drawer, fitted to the 16:9 guest output.
class XamOverlayDrawer final : public ui::UIDrawer {
 public:
  explicit XamOverlayDrawer(Emulator* emulator) : emulator_(emulator) {}

  void SetImmediateDrawer(ui::ImmediateDrawer* immediate_drawer);

  void Draw(ui::UIDrawContext& context) override;

 private:
  // Reads xam's surface into pixels_ (R8G8B8A8). Returns whether anything in
  // it is visible. With a black backdrop, that comes out see-through.
  bool ReadSurface(uint32_t physical_address, uint32_t width, uint32_t height,
                   bool black_backdrop);
  // Leaves in backdrop_ only the black that is xam's backdrop, not the black
  // its windows draw themselves.
  void KeepWindowBlack(uint32_t width, uint32_t height);

  Emulator* emulator_;
  ui::ImmediateDrawer* immediate_drawer_ = nullptr;
  std::unique_ptr<ui::ImmediateTexture> texture_;
  std::vector<uint8_t> pixels_;
  // The surface as last read (to skip unchanged frames), where each pixel is
  // in it, and the backdrop masks.
  std::vector<uint8_t> raw_;
  uint32_t raw_width_ = 0;
  uint32_t raw_height_ = 0;
  bool raw_black_backdrop_ = false;
  bool raw_visible_ = false;
  bool pixels_changed_ = false;
  std::vector<uint32_t> offsets_;
  bool offsets_tiled_ = false;
  uint32_t offsets_pitch_ = 0;
  std::vector<uint8_t> backdrop_;
  std::vector<uint8_t> near_;
  // Dark pixels joined to the backdrop through dark pixels (fading bars).
  std::vector<uint8_t> dark_;
  std::vector<uint32_t> dark_queue_;
  // The black pixels, in runs along each row, each joined to its part's first
  // run (which has the part's size, and whether it's the backdrop or right by
  // it) - for KeepWindowBlack.
  struct BlackRun {
    uint32_t y, x0, x1;
    uint32_t part;
    uint32_t area;
    bool backdrop;
    bool beside;
  };
  std::vector<BlackRun> black_runs_;
  std::vector<uint8_t> near_across_;
  // Each pixel's colour in the last frame, and what it was before it started
  // going darker (a fade-out), for b360_xam_overlay_fades.
  std::vector<uint8_t> previous_;
  std::vector<uint8_t> before_fade_;
  uint32_t texture_width_ = 0;
  uint32_t texture_height_ = 0;
  uint32_t dumped_nonzero_ = 0;
  uint32_t dumped_frames_ = 0;
  bool logged_ = false;
  // How many of xam's frames had run when the overlay was last off: the
  // surface is laid again from the first one drawn after those.
  uint32_t frames_before_ = 0;
  // The dim behind xam's windows, drawn on its own under the surface: whether
  // the surface has its backdrop now, and since when (it comes in over 200 ms
  // as a window opens, as on the console).
  bool backdrop_present_ = false;
  std::chrono::steady_clock::time_point backdrop_since_;
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_B360_XAM_OVERLAY_H_
