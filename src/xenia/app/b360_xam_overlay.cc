/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own system screens laid over the title.       *
 ******************************************************************************
 */

#include "xenia/app/b360_xam_overlay.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/emulator.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/texture_address.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_video.h"
#include "xenia/memory.h"

DECLARE_bool(b360_xam_fetch0);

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
DEFINE_double(b360_xam_overlay_backdrop, 0.62,
              "Basically360: how dark xam's full-screen backdrop behind its "
              "screens is (0 = the title fully visible, 1 = black, as xam "
              "draws it here) - the console shows the title dimmed behind "
              "them (0.62 of the way to near-black, measured from recordings), "
              "coming in over 200 ms as a window opens.",
              "Kernel");
DEFINE_uint32(b360_xam_overlay_backdrop_ms, 200,
              "Basically360: how long the dim behind xam's windows takes to "
              "come in as one opens (ms).",
              "Kernel");
DEFINE_path(b360_xam_overlay_dump, "",
            "Basically360: a file xam's overlay surface is written to, raw (as "
            "in guest memory), for checking - the fullest frame so far.",
            "Kernel");
DEFINE_bool(b360_xam_overlay_fades, false,
            "Basically360: parts of xam's screens fading out (going darker, "
            "frame by frame, keeping their colour - drawn over its black "
            "backdrop) fade to see-through instead, as on the console, where "
            "they fade over the dimmed title (Chris, 9 Dec: the message box's "
            "header left a black trail as it turned into the Guide's). Off by "
            "default: it took text drawn as a highlight moved for fades, and "
            "the frame stayed once xam stopped drawing (Chris, 9 Dec).",
            "Kernel");
DEFINE_uint32(b360_xam_overlay_dark, 48,
              "Basically360: how bright (0-255) a dark part of xam's screens "
              "joined to its black backdrop can be and still be drawn partly "
              "see-through, as bright as it is - a bar fading in or out over "
              "the backdrop (here black; on the console the dimmed title): "
              "Chris's recording, 9 Dec, the message box's header turning into "
              "the Guide's. 0: off.",
              "Kernel");
DEFINE_path(b360_xam_overlay_dump_frames, "",
            "Basically360 (diagnostics): a folder each new frame of xam's "
            "overlay surface is written into, raw, as frame_NNNN.bin (the "
            "first b360_xam_overlay_dump_count of them, from when one of its "
            "screens is first drawn).",
            "Kernel");
DEFINE_uint32(b360_xam_overlay_dump_count, 600,
              "Basically360 (diagnostics): how many frames "
              "b360_xam_overlay_dump_frames writes.",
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

void XamOverlayDrawer::KeepWindowBlack(uint32_t width, uint32_t height) {
  // The backdrop reaches the screen's edge, or is big; other black is the
  // window's own, unless it's right by the backdrop (inside an "o" of a label
  // written over it).
  constexpr uint32_t kBesideBackdrop = 8;
  const uint32_t big = width * height / 50;
  std::vector<BlackRun>& runs = black_runs_;
  runs.clear();
  // The part a run is in, by the first run of it.
  auto part = [&runs](uint32_t i) {
    while (runs[i].part != i) {
      runs[i].part = runs[runs[i].part].part;
      i = runs[i].part;
    }
    return i;
  };
  uint32_t above = 0;  // the first run of the row above
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* row = backdrop_.data() + size_t(y) * width;
    const uint32_t first = uint32_t(runs.size());
    uint32_t over = above;
    for (uint32_t x = 0; x < width;) {
      const void* from = std::memchr(row + x, 1, width - x);
      if (!from) {
        break;
      }
      const uint32_t x0 = uint32_t(static_cast<const uint8_t*>(from) - row);
      const void* to = std::memchr(row + x0, 0, width - x0);
      const uint32_t x1 =
          to ? uint32_t(static_cast<const uint8_t*>(to) - row) : width;
      const uint32_t i = uint32_t(runs.size());
      const bool at_edge = !y || y + 1 == height || !x0 || x1 == width;
      runs.push_back({y, x0, x1, i, x1 - x0, at_edge, false});
      // Joined to the runs over it.
      while (over < first && runs[over].x1 <= x0) {
        ++over;
      }
      for (uint32_t k = over; k < first && runs[k].x0 < x1; ++k) {
        const uint32_t a = part(k), b = part(i);
        if (a != b) {
          runs[b].part = a;
          runs[a].area += runs[b].area;
          runs[a].backdrop |= runs[b].backdrop;
        }
      }
      x = x1;
    }
    above = first;
  }
  // The small parts out of it...
  const uint32_t count = uint32_t(runs.size());
  auto is_small = [&](uint32_t i) {
    const BlackRun& of = runs[part(i)];
    return !of.backdrop && of.area < big;
  };
  bool any = false;
  for (uint32_t i = 0; i < count; ++i) {
    if (is_small(i)) {
      const BlackRun& run = runs[i];
      std::memset(backdrop_.data() + size_t(run.y) * width + run.x0, 0,
                  run.x1 - run.x0);
      any = true;
    }
  }
  if (!any) {
    return;
  }
  // ...but for those beside it.
  for (uint32_t i = 0; i < count; ++i) {
    BlackRun& of = runs[part(i)];
    if (of.beside || !is_small(i)) {
      continue;
    }
    const BlackRun& run = runs[i];
    const uint32_t x0 = run.x0 - std::min(run.x0, kBesideBackdrop);
    const uint32_t x1 = std::min(width, run.x1 + kBesideBackdrop);
    const uint32_t y1 = std::min(height - 1, run.y + kBesideBackdrop);
    for (uint32_t y = run.y - std::min(run.y, kBesideBackdrop);
         y <= y1 && !of.beside; ++y) {
      of.beside = std::memchr(backdrop_.data() + size_t(y) * width + x0, 1,
                              x1 - x0) != nullptr;
    }
  }
  for (uint32_t i = 0; i < count; ++i) {
    if (is_small(i) && runs[part(i)].beside) {
      const BlackRun& run = runs[i];
      std::memset(backdrop_.data() + size_t(run.y) * width + run.x0, 1,
                  run.x1 - run.x0);
    }
  }
}

bool XamOverlayDrawer::ReadSurface(uint32_t physical_address, uint32_t width,
                                   uint32_t height, bool black_backdrop) {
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

  // Nothing new from xam since the last read: keep the texture as it is (this
  // runs on every present, often far more often than xam draws).
  if (raw_.size() == surface_bytes &&
      std::memcmp(raw_.data(), source, surface_bytes) == 0 &&
      raw_width_ == width && raw_height_ == height &&
      raw_black_backdrop_ == black_backdrop) {
    return raw_visible_;
  }
  if (!cvars::b360_xam_overlay_dump_frames.empty() &&
      dumped_frames_ < cvars::b360_xam_overlay_dump_count) {
    bool any = dumped_frames_ != 0;
    for (uint32_t i = 0; !any && i < surface_bytes; i += 4) {
      any = *reinterpret_cast<const uint32_t*>(source + i) != 0;
    }
    if (any) {
      auto path = cvars::b360_xam_overlay_dump_frames /
                  fmt::format("frame_{:04}.bin", dumped_frames_++);
      if (FILE* f = xe::filesystem::OpenFile(path, "wb")) {
        std::fwrite(source, 1, surface_bytes, f);
        std::fclose(f);
      }
    }
  }
  raw_.assign(source, source + surface_bytes);
  raw_width_ = width;
  raw_height_ = height;
  raw_black_backdrop_ = black_backdrop;
  pixels_changed_ = true;

  // Where each pixel is in the (tiled) surface - worked out once per size.
  const bool tiled = cvars::b360_xam_overlay_tiled;
  if (offsets_.size() != size_t(width) * height || offsets_tiled_ != tiled ||
      offsets_pitch_ != pitch) {
    offsets_.resize(size_t(width) * height);
    for (uint32_t y = 0; y < height; ++y) {
      for (uint32_t x = 0; x < width; ++x) {
        offsets_[size_t(y) * width + x] =
            tiled ? uint32_t(gpu::texture_address::Tiled2D(
                        int32_t(x), int32_t(y), pitch, 2))
                  : (y * pitch + x) * 4;
      }
    }
    offsets_tiled_ = tiled;
    offsets_pitch_ = pitch;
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

  // Without the title's picture xam draws its screens over an opaque black
  // backdrop (where the console shows the title dimmed). Its pixels, and
  // anything drawn into it (text, shadows and frame lines blended with the
  // black), are found first. (With the title's picture the surface is whole,
  // dimmed title and all, and its black is only that: dark parts of a window
  // or of the title.)
  const size_t count = size_t(width) * height;
  backdrop_.assign(count, 0);
  for (size_t i = 0; black_backdrop && i < count; ++i) {
    const uint8_t* p = source + offsets_[i];
    if (p[a] == 255 && p[r] <= 6 && p[g] <= 6 && p[b] <= 6) {
      backdrop_[i] = 1;
    }
  }
  // ...without the black a window itself draws (black text, the dark parts of a
  // picture on its panel)...
  KeepWindowBlack(width, height);
  // ...then the pixels within 2 of it (antialiased edges, thin lines) -
  // across, then down.
  const int kReach = 2;
  std::vector<uint8_t>& across = near_across_;
  across.assign(count, 0);
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* row = backdrop_.data() + size_t(y) * width;
    uint8_t* out_row = across.data() + size_t(y) * width;
    for (int x = 0; x < int(width); ++x) {
      const int x0 = std::max(0, x - kReach);
      const int x1 = std::min(int(width) - 1, x + kReach);
      for (int k = x0; k <= x1; ++k) {
        if (row[k]) {
          out_row[x] = 1;
          break;
        }
      }
    }
  }
  near_.assign(count, 0);
  for (int y = 0; y < int(height); ++y) {
    const int y0 = std::max(0, y - kReach);
    const int y1 = std::min(int(height) - 1, y + kReach);
    uint8_t* out_row = near_.data() + size_t(y) * width;
    for (int k = y0; k <= y1; ++k) {
      const uint8_t* row = across.data() + size_t(k) * width;
      for (uint32_t x = 0; x < width; ++x) {
        out_row[x] |= row[x];
      }
    }
  }

  // Dark parts joined to the backdrop through dark parts (no brighter than
  // b360_xam_overlay_dark): a bar fading in or out over the black, a shadow -
  // drawn partly see-through below (a dark band, kept opaque, was the "black
  // trail" behind the message box's header, frames from Chris's PC, 9 Dec).
  // (Measured on those frames: a fading bar is dark grey up to about 48; the
  // console's bars are about twice that when fully in, so a dark pixel is
  // taken as that colour, as see-through as it's dark; between 48 and 72 it
  // comes in to opaque, and anything brighter - the bars when steady - is
  // left as it is.)
  const uint32_t dark_limit =
      black_backdrop ? std::min<uint32_t>(cvars::b360_xam_overlay_dark, 160)
                     : 0;
  const uint32_t dark_top = dark_limit * 3 / 2;
  const uint32_t dark_full = dark_limit * 2;
  dark_.assign(count, 0);
  if (dark_limit) {
    auto bright = [&](size_t j) {
      const uint8_t* q = source + offsets_[j];
      return std::max({q[r], q[g], q[b]});
    };
    dark_queue_.clear();
    for (size_t i = 0; i < count; ++i) {
      if (backdrop_[i]) {
        dark_queue_.push_back(uint32_t(i));
      }
    }
    for (size_t k = 0; k < dark_queue_.size(); ++k) {
      const uint32_t i = dark_queue_[k];
      const uint32_t x = i % width, y = i / width;
      const uint32_t next[4] = {x > 0 ? i - 1 : UINT32_MAX,
                                x + 1 < width ? i + 1 : UINT32_MAX,
                                y > 0 ? i - width : UINT32_MAX,
                                y + 1 < height ? i + width : UINT32_MAX};
      for (uint32_t j : next) {
        if (j == UINT32_MAX || backdrop_[j] || dark_[j]) {
          continue;
        }
        if (bright(j) <= dark_top) {
          dark_[j] = 1;
          dark_queue_.push_back(j);
        }
      }
    }
    // (not the dark edges of something bright - text, a panel's rim: those
    // are measured against it below)
    for (size_t i = 0; i < count; ++i) {
      if (!dark_[i]) {
        continue;
      }
      const int x = int(i % width), y = int(i / width);
      for (int dy = -2; dy <= 2 && dark_[i]; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
          const int xx = x + dx, yy = y + dy;
          if (xx < 0 || yy < 0 || xx >= int(width) || yy >= int(height)) {
            continue;
          }
          const size_t j = size_t(yy) * width + size_t(xx);
          if (!backdrop_[j] && bright(j) > dark_top) {
            dark_[i] = 2;  // (marked: not a dark part after all)
            break;
          }
        }
      }
    }
  }

  pixels_.resize(count * 4);
  const bool fades = cvars::b360_xam_overlay_fades;
  if (previous_.size() != count * 3) {
    previous_.assign(count * 3, 0);
    before_fade_.assign(count * 3, 0);
  }
  bool visible = false;
  size_t backdrop_count = 0;
  for (size_t i = 0; i < count; ++i) {
    const uint8_t* p = source + offsets_[i];
    uint8_t* out = pixels_.data() + i * 4;
    uint32_t alpha = p[a];
    uint32_t red = p[r], green = p[g], blue = p[b];
    // Fading out? Changed since the last frame, darker than before it began
    // to change, the same colour: as see-through as it's dark, in the colour
    // it had (the console fades it over the dimmed title; here xam fades it
    // into its black backdrop).
    uint32_t fade = 255;
    if (fades) {
      uint8_t* last = previous_.data() + i * 3;
      uint8_t* before = before_fade_.data() + i * 3;
      const bool changed =
          last[0] != red || last[1] != green || last[2] != blue;
      last[0] = uint8_t(red);
      last[1] = uint8_t(green);
      last[2] = uint8_t(blue);
      const uint32_t m = std::max({red, green, blue});
      const uint32_t mb = std::max({before[0], before[1], before[2]});
      bool fading = false;
      if (changed && !backdrop_[i] && mb >= 24 && m * 100 < mb * 94) {
        // (the same colour, scaled: each channel within 8% of where it
        // would be)
        const uint32_t tolerance = mb * 255 * 8 / 100;
        fading = uint32_t(std::abs(int(red * mb) - int(before[0] * m))) <=
                     tolerance &&
                 uint32_t(std::abs(int(green * mb) - int(before[1] * m))) <=
                     tolerance &&
                 uint32_t(std::abs(int(blue * mb) - int(before[2] * m))) <=
                     tolerance;
      }
      if (fading) {
        fade = m * 255 / mb;
        red = before[0];
        green = before[1];
        blue = before[2];
      } else if (backdrop_[i]) {
        before[0] = before[1] = before[2] = 0;
      } else {
        before[0] = uint8_t(red);
        before[1] = uint8_t(green);
        before[2] = uint8_t(blue);
      }
    }
    if (backdrop_[i]) {
      // the backdrop itself: see-through here - the dim is drawn on its own,
      // under the surface (Draw), so it can come in as the console's does
      red = green = blue = 0;
      alpha = 0;
      ++backdrop_count;
    } else if (dark_[i] && alpha == 255) {
      // A dark part over the backdrop: as see-through as it's dark (by the
      // console's usual bar brightness, dark_full) - beside something bright
      // (text, a picture, a panel), by that instead, so it doesn't outline it.
      const uint32_t m = std::max({red, green, blue});
      if (dark_[i] == 2) {
        uint32_t edge_of = m;
        const int x = int(i % width), y = int(i / width);
        for (int dy = -2; dy <= 2; ++dy) {
          for (int dx = -2; dx <= 2; ++dx) {
            const int xx = x + dx, yy = y + dy;
            if (xx < 0 || yy < 0 || xx >= int(width) || yy >= int(height)) {
              continue;
            }
            const size_t j = size_t(yy) * width + size_t(xx);
            if (!backdrop_[j]) {
              const uint8_t* q = source + offsets_[j];
              edge_of =
                  std::max<uint32_t>(edge_of, std::max({q[r], q[g], q[b]}));
            }
          }
        }
        alpha = edge_of ? std::min(255u, m * 255u / edge_of) : 0;
      } else if (m <= dark_limit) {
        alpha = std::min(255u, m * 255u / dark_full);
      } else {
        // (dark_limit..dark_top: from half see-through to opaque)
        const uint32_t from = dark_limit * 255u / dark_full;
        alpha =
            from + (255u - from) * (m - dark_limit) / (dark_top - dark_limit);
      }
      if (alpha) {
        red = std::min(255u, red * 255u / alpha);
        green = std::min(255u, green * 255u / alpha);
        blue = std::min(255u, blue * 255u / alpha);
      }
    } else if (near_[i] && alpha == 255) {
      // Drawn over the black: as much of it shows as the pixel is bright next
      // to what it's the edge of (the brightest of the drawn pixels round
      // it), the rest is backdrop (the dim under it). (Kept opaque, these
      // were the black outlines round text and the dark lines beside the
      // Guide; measured against full white instead, the edges of grey blades
      // and the green button came out as white rings - Chris, 9 Dec.)
      const uint32_t m = std::max({red, green, blue});
      uint32_t edge_of = m;
      const int x = int(i % width), y = int(i / width);
      // (Which way the backdrop is, from the backdrop pixels round it.)
      int toward_x = 0, toward_y = 0;
      for (int dy = -kReach; dy <= kReach; ++dy) {
        const int yy = y + dy;
        if (yy < 0 || yy >= int(height)) {
          continue;
        }
        for (int dx = -kReach; dx <= kReach; ++dx) {
          const int xx = x + dx;
          if (xx < 0 || xx >= int(width)) {
            continue;
          }
          const size_t j = size_t(yy) * width + size_t(xx);
          if (backdrop_[j]) {
            toward_x += dx;
            toward_y += dy;
            continue;
          }
          const uint8_t* q = source + offsets_[j];
          edge_of = std::max<uint32_t>(edge_of, std::max({q[r], q[g], q[b]}));
        }
      }
      // What it's the edge of: the drawn pixel just inside, the other way
      // from the backdrop (so a button's ring is measured against the ring,
      // not the white letter in it - Chris, 9 Dec) - else the brightest one
      // round it (thin lines and text, nothing inside them).
      bool from_inside = false;
      if (toward_x || toward_y) {
        const float length =
            std::sqrt(float(toward_x * toward_x) + float(toward_y * toward_y));
        const int xx =
            x - int(std::lround(toward_x / length * float(kReach + 1)));
        const int yy =
            y - int(std::lround(toward_y / length * float(kReach + 1)));
        if (xx >= 0 && xx < int(width) && yy >= 0 && yy < int(height)) {
          const size_t j = size_t(yy) * width + size_t(xx);
          // (Only a pixel well inside the shape, no brighter than it: across
          // a thin stroke - text, the B's ring - the pixel there is the other
          // edge, and measured against it the strokes came out speckled
          // with dark grey - Chris, 9 Dec.)
          if (!backdrop_[j] && !near_[j]) {
            const uint8_t* q = source + offsets_[j];
            const uint32_t cr = q[r], cg = q[g], cb = q[b];
            const uint32_t cc = cr * cr + cg * cg + cb * cb;
            if (std::max({cr, cg, cb}) > 24 && std::max({cr, cg, cb}) >= m &&
                cc) {
              // As much of it as matches that colour (over black).
              const uint32_t pc = red * cr + green * cg + blue * cb;
              alpha = std::min(255u, uint32_t(uint64_t(pc) * 255u / cc));
              from_inside = true;
            }
          }
        }
      }
      if (!from_inside) {
        alpha = edge_of ? std::min(255u, m * 255u / edge_of) : 0;
      }
      if (alpha) {
        red = std::min(255u, red * 255u / alpha);
        green = std::min(255u, green * 255u / alpha);
        blue = std::min(255u, blue * 255u / alpha);
      }
    } else if (premultiplied && alpha && alpha != 255) {
      // The immediate drawer blends straight alpha.
      red = std::min(255u, red * 255u / alpha);
      green = std::min(255u, green * 255u / alpha);
      blue = std::min(255u, blue * 255u / alpha);
    }
    if (fade != 255) {
      alpha = alpha * fade / 255;
    }
    if (alpha) {
      visible = true;
    }
    out[0] = uint8_t(red);
    out[1] = uint8_t(green);
    out[2] = uint8_t(blue);
    out[3] = uint8_t(alpha);
  }
  // A window's open (the backdrop covers a good part of the surface): the dim
  // comes in from when it first did.
  const bool present = backdrop_count > count / 8;
  if (present && !backdrop_present_) {
    backdrop_since_ = std::chrono::steady_clock::now();
  }
  backdrop_present_ = present;
  raw_visible_ = visible || present;
  return raw_visible_;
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
  // (With the title drawn behind its windows - fetch constant 15 - xam's
  // surface is a whole picture: once it's stopped drawing - its windows
  // closed - it isn't laid over the title any more, or a still of the title
  // would stay on top.)
  if (surface.ms_since_set > 500 && !kernel::xam::b360::XamLleUiActive()) {
    frames_before_ = surface.frames_run;
    return;
  }
  // As a window opens, the surface still holds what was there before (the
  // first time, an old frame of the title in another width: stripes; then, the
  // last window closing) until the GPU has drawn xam's first frame - or its
  // second, with the resolves read back a frame late.
  const uint32_t frames_late =
      gpu::GetReadbackResolveMode() == gpu::ReadbackResolveMode::kFast ? 1 : 0;
  if (surface.frames_drawn <= frames_before_ + frames_late) {
    return;
  }
  // A YCbCr title (the Kinect dashboard's video player) is given to xam
  // black (VdSwap), so with none of its screens open its surface - otherwise
  // a plain copy of the title - would black it out (as its backdrop, dimmed):
  // laid only while one is open, over the title dimmed here.
  if (surface.title_color_space && !kernel::xam::b360::XamLleUiActive()) {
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
  // (Black only where xam doesn't get the title's picture to dim: VdSwap.)
  if (!ReadSurface(surface.physical_address, surface.width, surface.height,
                   surface.title_color_space || !cvars::b360_xam_fetch0)) {
    return;
  }

  // A new texture only when the picture changed.
  if (!texture_ || texture_width_ != surface.width ||
      texture_height_ != surface.height || pixels_changed_) {
    pixels_changed_ = false;
    texture_ = immediate_drawer_->CreateTexture(
        surface.width, surface.height, ui::ImmediateTextureFilter::kLinear,
        false, pixels_.data());
    if (!texture_) {
      return;
    }
    texture_width_ = surface.width;
    texture_height_ = surface.height;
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
  // The dim behind xam's windows (the console's: near-black, 0.62, coming in
  // over 200 ms as a window opens; gone at once when the last one has
  // closed), then xam's surface over it.
  if (backdrop_present_) {
    double dim = std::clamp(cvars::b360_xam_overlay_backdrop, 0.0, 1.0);
    if (dim == 0.6) {
      dim = 0.62;  // (the old default, kept in configs)
    }
    const double ms =
        double(std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - backdrop_since_)
                   .count());
    if (cvars::b360_xam_overlay_backdrop_ms) {
      const double t = std::clamp(
          ms / double(cvars::b360_xam_overlay_backdrop_ms), 0.0, 1.0);
      dim *= 1.0 - (1.0 - t) * (1.0 - t);  // eased, quick then settling
    }
    const uint32_t color = (uint32_t(dim * 255.0 + 0.5) << 24) | 0x00101010u;
    ui::ImmediateVertex dim_vertices[4] = {
        {left, top, 0.0f, 0.0f, color},
        {left + width, top, 1.0f, 0.0f, color},
        {left, top + height, 0.0f, 1.0f, color},
        {left + width, top + height, 1.0f, 1.0f, color},
    };
    const uint16_t dim_indices[6] = {0, 1, 2, 1, 3, 2};
    ui::ImmediateDrawBatch dim_batch;
    dim_batch.vertices = dim_vertices;
    dim_batch.vertex_count = 4;
    dim_batch.indices = dim_indices;
    dim_batch.index_count = 6;
    immediate_drawer_->BeginDrawBatch(dim_batch);
    ui::ImmediateDraw dim_draw;
    dim_draw.primitive_type = ui::ImmediatePrimitiveType::kTriangles;
    dim_draw.count = 6;
    dim_draw.texture = nullptr;
    immediate_drawer_->Draw(dim_draw);
    immediate_drawer_->EndDrawBatch();
  }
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
