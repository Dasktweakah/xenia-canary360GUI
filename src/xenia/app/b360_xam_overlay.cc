/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own system screens laid over the title.       *
 ******************************************************************************
 */

#include "xenia/app/b360_xam_overlay.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/emulator.h"
#include "xenia/gpu/texture_address.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_video.h"
#include "xenia/memory.h"

DEFINE_bool(b360_xam_overlay, true,
            "Basically360: with b360_xam_lle, lay the console's own system "
            "screens (the surface xam.xex draws them into) over the title's "
            "picture, as the console's display hardware does.",
            "Kernel");
DEFINE_bool(b360_xam_overlay_tiled, true,
            "Basically360: xam's overlay surface is stored tiled (as resolves "
            "write it).",
            "Kernel");
DEFINE_string(b360_xam_overlay_order, "bgra",
              "Basically360: byte order of a pixel of xam's overlay surface in "
              "memory (\"argb\", \"bgra\", \"rgba\" or \"abgr\").",
              "Kernel");
DEFINE_bool(b360_xam_overlay_premultiplied, true,
            "Basically360: xam's overlay surface has premultiplied alpha.",
            "Kernel");
DEFINE_double(b360_xam_overlay_backdrop, 0.6,
              "Basically360: how dark xam's full-screen backdrop behind its "
              "screens is (0 = the title fully visible, 1 = black, as xam "
              "draws it here) - the console shows the title dimmed behind "
              "them.",
              "Kernel");
DEFINE_path(b360_xam_overlay_dump, "",
            "Basically360: a file xam's overlay surface is written to, raw (as "
            "in guest memory), for checking - the fullest frame so far.",
            "Kernel");

namespace xe {
namespace app {

void XamOverlayDrawer::SetImmediateDrawer(
    ui::ImmediateDrawer* immediate_drawer) {
  if (immediate_drawer_ == immediate_drawer) {
    return;
  }
  texture_.reset();
  texture_width_ = 0;
  texture_height_ = 0;
  immediate_drawer_ = immediate_drawer;
}

bool XamOverlayDrawer::ReadSurface(uint32_t physical_address, uint32_t width,
                                   uint32_t height) {
  Memory* memory = emulator_->memory();
  if (!memory) {
    return false;
  }
  const uint32_t pitch = xe::align(width, uint32_t(32));
  const uint32_t height_aligned = xe::align(height, uint32_t(32));
  const uint32_t surface_bytes = pitch * height_aligned * 4;
  if (uint64_t(physical_address) + surface_bytes > 0x20000000u) {
    return false;
  }
  const uint8_t* source =
      memory->TranslatePhysical<const uint8_t*>(physical_address);
  if (!source) {
    return false;
  }

  if (!cvars::b360_xam_overlay_dump.empty()) {
    // Written again each time more of it is non-zero than in any frame
    // written before - so the file ends up with the fullest frame.
    uint32_t nonzero = 0;
    for (uint32_t i = 0; i < surface_bytes; i += 4) {
      if (*reinterpret_cast<const uint32_t*>(source + i)) {
        ++nonzero;
      }
    }
    if (nonzero > dumped_nonzero_) {
      dumped_nonzero_ = nonzero;
      if (FILE* f =
              xe::filesystem::OpenFile(cvars::b360_xam_overlay_dump, "wb")) {
        std::fwrite(source, 1, surface_bytes, f);
        std::fclose(f);
        XELOGI(
            "Basically360: xam's overlay surface {:08X} ({}x{}) dumped, {} "
            "pixels set",
            physical_address, width, height, nonzero);
      }
    }
  }

  // Byte positions of red, green, blue and alpha within a pixel in memory.
  unsigned int r = 1, g = 2, b = 3, a = 0;
  const std::string& order = cvars::b360_xam_overlay_order;
  if (order == "bgra") {
    b = 0, g = 1, r = 2, a = 3;
  } else if (order == "rgba") {
    r = 0, g = 1, b = 2, a = 3;
  } else if (order == "abgr") {
    a = 0, b = 1, g = 2, r = 3;
  }
  const bool premultiplied = cvars::b360_xam_overlay_premultiplied;
  const uint8_t backdrop_alpha = uint8_t(
      std::clamp(cvars::b360_xam_overlay_backdrop, 0.0, 1.0) * 255.0 + 0.5);

  pixels_.resize(size_t(width) * height * 4);
  bool visible = false;
  for (uint32_t y = 0; y < height; ++y) {
    uint8_t* out = pixels_.data() + size_t(y) * width * 4;
    for (uint32_t x = 0; x < width; ++x, out += 4) {
      uint32_t offset;
      if (cvars::b360_xam_overlay_tiled) {
        offset = uint32_t(
            gpu::texture_address::Tiled2D(int32_t(x), int32_t(y), pitch, 2));
      } else {
        offset = (y * pitch + x) * 4;
      }
      const uint8_t* p = source + offset;
      uint8_t alpha = p[a];
      uint8_t red = p[r], green = p[g], blue = p[b];
      if (alpha == 255 && !red && !green && !blue) {
        // xam's full-screen backdrop behind its screens (opaque black here,
        // where the console shows the title dimmed behind them).
        alpha = backdrop_alpha;
      }
      if (alpha) {
        visible = true;
        if (premultiplied && alpha != 255) {
          // The immediate drawer blends straight alpha.
          red = uint8_t(std::min(255u, red * 255u / alpha));
          green = uint8_t(std::min(255u, green * 255u / alpha));
          blue = uint8_t(std::min(255u, blue * 255u / alpha));
        }
      }
      out[0] = red;
      out[1] = green;
      out[2] = blue;
      out[3] = alpha;
    }
  }
  return visible;
}

void XamOverlayDrawer::Draw(ui::UIDrawContext& context) {
  if (!cvars::b360_xam_overlay || !immediate_drawer_ ||
      !kernel::xam::b360::XamLleLoaded()) {
    return;
  }
  kernel::xboxkrnl::XamOverlaySurface surface;
  if (!kernel::xboxkrnl::GetXamOverlaySurface(surface) || !surface.frames_run) {
    return;
  }
  if (!logged_) {
    logged_ = true;
    XELOGI(
        "Basically360: laying xam's overlay surface {:08X} (format {}, "
        "{}x{}) over the title",
        surface.physical_address, surface.format, surface.width,
        surface.height);
  }
  if (!ReadSurface(surface.physical_address, surface.width, surface.height)) {
    return;
  }

  // A new texture only when the picture changed.
  if (!texture_ || texture_width_ != surface.width ||
      texture_height_ != surface.height || texture_pixels_ != pixels_) {
    texture_ = immediate_drawer_->CreateTexture(
        surface.width, surface.height, ui::ImmediateTextureFilter::kLinear,
        false, pixels_.data());
    if (!texture_) {
      return;
    }
    texture_width_ = surface.width;
    texture_height_ = surface.height;
    texture_pixels_ = pixels_;
  }

  // Fitted to the 16:9 guest output, centred like the presenter's letterbox.
  const float target_width = float(context.render_target_width());
  const float target_height = float(context.render_target_height());
  if (target_width <= 0.0f || target_height <= 0.0f) {
    return;
  }
  float width = target_width, height = target_width * 9.0f / 16.0f;
  if (height > target_height) {
    height = target_height;
    width = target_height * 16.0f / 9.0f;
  }
  const float left = (target_width - width) * 0.5f;
  const float top = (target_height - height) * 0.5f;

  ui::ImmediateVertex vertices[4] = {
      {left, top, 0.0f, 0.0f, 0xFFFFFFFFu},
      {left + width, top, 1.0f, 0.0f, 0xFFFFFFFFu},
      {left, top + height, 0.0f, 1.0f, 0xFFFFFFFFu},
      {left + width, top + height, 1.0f, 1.0f, 0xFFFFFFFFu},
  };
  const uint16_t indices[6] = {0, 1, 2, 1, 3, 2};

  immediate_drawer_->Begin(context, target_width, target_height);
  ui::ImmediateDrawBatch batch;
  batch.vertices = vertices;
  batch.vertex_count = 4;
  batch.indices = indices;
  batch.index_count = 6;
  immediate_drawer_->BeginDrawBatch(batch);
  ui::ImmediateDraw draw;
  draw.primitive_type = ui::ImmediatePrimitiveType::kTriangles;
  draw.count = 6;
  draw.texture = texture_.get();
  immediate_drawer_->Draw(draw);
  immediate_drawer_->EndDrawBatch();
  immediate_drawer_->End();
}

}  // namespace app
}  // namespace xe
