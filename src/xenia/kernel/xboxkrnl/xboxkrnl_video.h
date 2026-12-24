/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XBOXKRNL_XBOXKRNL_VIDEO_H_
#define XENIA_KERNEL_XBOXKRNL_XBOXKRNL_VIDEO_H_

#include "xenia/kernel/kernel.h"

namespace xe {
namespace kernel {
namespace xboxkrnl {

void VdQueryVideoMode(X_VIDEO_MODE* video_mode, bool is_internal_resolution);

// Basically360: the surface the console's own xam.xex draws its system screens
// into (from the last VdSetSystemCommandBuffer), for laying over the title's
// picture when it's presented - the console's display hardware does that.
struct XamOverlaySurface {
  // Physical (GPU) address of the surface.
  uint32_t physical_address;
  // Its texture format (6 = 8_8_8_8) and size in pixels.
  uint32_t format;
  uint32_t width;
  uint32_t height;
  // How many of xam's frames have run in a title frame so far.
  uint32_t frames_run;
  // The number (as frames_run counts them) of the last one the GPU has drawn
  // into the surface. Until then it holds something else: the frame before, or
  // whatever used that memory before xam did.
  uint32_t frames_drawn;
  // Milliseconds since xam last handed over a frame.
  int64_t ms_since_set;
  // The color space of the title's last front buffer (VdSwap): 0 RGB, 1 or 2
  // YCbCr - which xam's copy of the title can't show (it's given it black).
  uint32_t title_color_space;
};
// False when xam hasn't handed over a surface.
bool GetXamOverlaySurface(XamOverlaySurface& out);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XBOXKRNL_XBOXKRNL_VIDEO_H_
