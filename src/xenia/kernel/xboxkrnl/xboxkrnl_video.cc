/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xboxkrnl/xboxkrnl_video.h"

#include <chrono>
#include <thread>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_boot_anim.h"
#include "xenia/kernel/xam/b360_title_update.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_rtl.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

DECLARE_uint32(kernel_build_version);

DEFINE_bool(interlaced, false, "Toggles interlaced mode.", "Video");
DEFINE_bool(b360_xam_fetch0, true,
            "Basically360: the console's xam (its system windows) gets the "
            "title's frontbuffer in texture fetch constant 0 when its commands "
            "run in VdSwap, so it draws the title dimmed behind its windows.",
            "Video");
DEFINE_bool(b360_xam_clear, true,
            "Basically360: xam's last copy of its windows into its surface "
            "each frame also clears them (to transparent) - as nothing clears "
            "them here before it draws the next, its see-through backdrop "
            "and fades built up to solid black over the frames; cleared, its "
            "surface keeps real transparency, and the console's own dim.",
            "Video");
DEFINE_string(b360_xam_clear_color, "",
              "Basically360 (diagnostics): RB_COLOR_CLEAR (hex ARGB) for "
              "b360_xam_clear, in place of xam's own.",
              "Video");
DEFINE_bool(b360_xam_skip_backdrop, false,
            "Basically360 (diagnostics): xam's first draw of a frame (its "
            "backdrop) left out.",
            "Video");
DEFINE_path(b360_xam_dump_commands, "",
            "Basically360 (diagnostics): a folder xam's command buffers (the "
            "system windows' drawing, run in VdSwap) are written into - every "
            "60th one, 40 at most, with the buffers they call, raw.",
            "Video");
DEFINE_uint32(b360_tv_width_cm, 89,
              "Basically360: the TV's width in cm, as the dashboards read it "
              "(Kinect's Display > TV Size). 89 x 50 is a 40\" 16:9 TV.",
              "Video");
DEFINE_string(b360_tv_connection, "hdmi",
              "Basically360: the cable the dashboards think the TV is on, "
              "which picks their Screen Resolution list. hdmi: 480p, 720p, "
              "1080i, 1080p (a TV). dvi: 640x480 up to 1920x1080 (a PC "
              "monitor). component: 480p, 720p, 1080i, 1080p. vga: the "
              "VGA list.",
              "Video");
DEFINE_uint32(b360_tv_height_cm, 50,
              "Basically360: the TV's height in cm (see b360_tv_width_cm).",
              "Video");
// BT.709 on modern monitors and TVs looks the closest to the Xbox 360 connected
// to an HDTV.
DEFINE_uint32(kernel_display_gamma_type, 2,
              "Display gamma type: 0 - linear, 1 - sRGB (CRT), 2 - BT.709 "
              "(HDTV), 3 - power specified via kernel_display_gamma_power.",
              "Kernel");
UPDATE_from_uint32(kernel_display_gamma_type, 2020, 12, 31, 13, 1);
DEFINE_double(kernel_display_gamma_power, 2.22222233,
              "Display gamma to use with kernel_display_gamma_type 3.",
              "Kernel");

static std::pair<uint32_t, uint32_t> CalculateScaledAspectRatio(
    uint32_t fb_x, uint32_t fb_y, bool forced_widescreen) {
  // Calculate the game's final aspect ratio as it would appear on a physical
  // TV.
  const auto res = xe::kernel::Resolution(fb_x, fb_y);

  uint32_t display_x = res.aspect_ratio().first;
  uint32_t display_y = res.aspect_ratio().second;

  if (forced_widescreen) {
    display_x = 16;
    display_y = 9;
  }

  uint32_t res_x = res.width_.get();
  uint32_t res_y = res.height_.get();

  uint32_t x_factor = std::gcd(fb_x, res_x);
  res_x /= x_factor;
  fb_x /= x_factor;
  uint32_t y_factor = std::gcd(fb_y, res_y);
  res_y /= y_factor;
  fb_y /= y_factor;

  display_x = display_x * res_x - display_x * (res_x - fb_x);
  display_y *= res_x;

  display_y = display_y * res_y - display_y * (res_y - fb_y);
  display_x *= res_y;

  uint32_t aspect_factor = std::gcd(display_x, display_y);
  display_x /= aspect_factor;
  display_y /= aspect_factor;

  XELOGI(
      "Hardware scaler: width ratio {}:{}, height ratio {}:{}, final aspect "
      "ratio {}:{}",
      fb_x, res_x, fb_y, res_y, display_x, display_y);

  return {display_x, display_y};
}

namespace xe {
namespace kernel {
namespace xboxkrnl {

bool IsWidescreen(KernelState* kernel_state, Resolution res) {
  if (res.is_widescreen()) {
    return true;
  }

  return kernel_state->xconfig()->ReadSetting<uint32_t>(
             XCONFIG_USER_CATEGORY, XCONFIG_USER_VIDEO_FLAGS) &
         X_VIDEO_FLAGS::Widescreen;
}

// Video standard only supports value from 1 to 3. PAL50 is not included here
// and PAL50 is converted to PAL with 50Hz in GetVideoRefreshRate.
X_AV_VIDEO_STANDARD GetVideoStandard(KernelState* kernel_state) {
  auto av_region = static_cast<X_AV_VIDEO_STANDARD>(
      (kernel_state->xconfig()->ReadSetting<uint32_t>(
           XCONFIG_SECURED_CATEGORY, XCONFIG_SECURED_AV_REGION) &
       0xFF00) >>
      8);

  if (av_region == X_AV_VIDEO_STANDARD::PAL_50) {
    av_region = X_AV_VIDEO_STANDARD::PAL;
  }

  if (av_region < X_AV_VIDEO_STANDARD::NTSCM ||
      av_region > X_AV_VIDEO_STANDARD::PAL_50) {
    return X_AV_VIDEO_STANDARD::NTSCM;
  }

  return av_region;
}

float GetVideoRefreshRate(KernelState* kernel_state) {
  const bool is_50Hz =
      (kernel_state->xconfig()->ReadSetting<uint32_t>(
           XCONFIG_SECURED_CATEGORY, XCONFIG_SECURED_AV_REGION) >>
       23) &
      0x1;

  return !is_50Hz ? 60.0f : 50.0f;
}

// https://web.archive.org/web/20150805074003/https://www.tweakoz.com/orkid/
// http://www.tweakoz.com/orkid/dox/d3/d52/xb360init_8cpp_source.html
// https://github.com/Free60Project/xenosfb/
// https://github.com/Free60Project/xenosfb/blob/master/src/xe.h
// https://github.com/gligli/libxemit
// https://web.archive.org/web/20090428095215/https://msdn.microsoft.com/en-us/library/bb313877.aspx
// https://web.archive.org/web/20100423054747/https://msdn.microsoft.com/en-us/library/bb313961.aspx
// https://web.archive.org/web/20100423054747/https://msdn.microsoft.com/en-us/library/bb313878.aspx
// https://web.archive.org/web/20090510235238/https://msdn.microsoft.com/en-us/library/bb313942.aspx
// https://svn.dd-wrt.com/browser/src/linux/universal/linux-3.8/drivers/gpu/drm/radeon/radeon_ring.c?rev=21595
// https://www.microsoft.com/en-za/download/details.aspx?id=5313 -- "Stripped
// Down Direct3D: Xbox 360 Command Buffer and Resource Management"

void VdGetCurrentDisplayGamma_entry(lpdword_t type_ptr, lpfloat_t power_ptr) {
  // 1 - sRGB.
  // 2 - TV (BT.709).
  // 3 - use the power written to *power_ptr.
  // Anything else - linear.
  // Used in D3D SetGammaRamp/SetPWLGamma to adjust the ramp for the display.
  *type_ptr = cvars::kernel_display_gamma_type;
  *power_ptr = float(cvars::kernel_display_gamma_power);
}
DECLARE_XBOXKRNL_EXPORT1(VdGetCurrentDisplayGamma, kVideo, kStub);

struct X_D3DPRIVATE_RECT {
  xe::be<uint32_t> x1;  // 0x0
  xe::be<uint32_t> y1;  // 0x4
  xe::be<uint32_t> x2;  // 0x8
  xe::be<uint32_t> y2;  // 0xC
};
static_assert_size(X_D3DPRIVATE_RECT, 0x10);

struct X_D3DFILTER_PARAMETERS {
  xe::be<float> nyquist;         // 0x0
  xe::be<float> flicker_filter;  // 0x4
  xe::be<float> beta;            // 0x8
};
static_assert_size(X_D3DFILTER_PARAMETERS, 0xC);

struct X_D3DPRIVATE_SCALER_PARAMETERS {
  X_D3DPRIVATE_RECT scaler_source_rect;                 // 0x0
  xe::be<uint32_t> scaled_output_width;                 // 0x10
  xe::be<uint32_t> scaled_output_height;                // 0x14
  xe::be<uint32_t> vertical_filter_type;                // 0x18
  X_D3DFILTER_PARAMETERS vertical_filter_parameters;    // 0x1C
  xe::be<uint32_t> horizontal_filter_type;              // 0x28
  X_D3DFILTER_PARAMETERS horizontal_filter_parameters;  // 0x2C
};
static_assert_size(X_D3DPRIVATE_SCALER_PARAMETERS, 0x38);

struct X_DISPLAY_INFO {
  xe::be<uint16_t> front_buffer_width;               // 0x0
  xe::be<uint16_t> front_buffer_height;              // 0x2
  uint8_t front_buffer_color_format;                 // 0x4
  uint8_t front_buffer_pixel_format;                 // 0x5
  X_D3DPRIVATE_SCALER_PARAMETERS scaler_parameters;  // 0x8
  xe::be<uint16_t> display_window_overscan_left;     // 0x40
  xe::be<uint16_t> display_window_overscan_top;      // 0x42
  xe::be<uint16_t> display_window_overscan_right;    // 0x44
  xe::be<uint16_t> display_window_overscan_bottom;   // 0x46
  xe::be<uint16_t> display_width;                    // 0x48
  xe::be<uint16_t> display_height;                   // 0x4A
  xe::be<float> display_refresh_rate;                // 0x4C
  xe::be<uint32_t> display_interlaced;               // 0x50
  uint8_t display_color_format;                      // 0x54
  xe::be<uint16_t> actual_display_width;             // 0x56
};
static_assert_size(X_DISPLAY_INFO, 0x58);

void VdGetCurrentDisplayInformation_entry(
    pointer_t<X_DISPLAY_INFO> display_info) {
  X_VIDEO_MODE mode;
  VdQueryVideoMode(&mode, false);

  display_info.Zero();
  display_info->front_buffer_width = (uint16_t)mode.display_width;
  display_info->front_buffer_height = (uint16_t)mode.display_height;

  display_info->scaler_parameters.scaler_source_rect.x2 = mode.display_width;
  display_info->scaler_parameters.scaler_source_rect.y2 = mode.display_height;
  display_info->scaler_parameters.scaled_output_width = mode.display_width;
  display_info->scaler_parameters.scaled_output_height = mode.display_height;
  display_info->scaler_parameters.horizontal_filter_type = 1;
  display_info->scaler_parameters.vertical_filter_type = 1;

  display_info->display_window_overscan_left = 320;
  display_info->display_window_overscan_top = 180;
  display_info->display_window_overscan_right = 320;
  display_info->display_window_overscan_bottom = 180;
  display_info->display_width = (uint16_t)mode.display_width;
  display_info->display_height = (uint16_t)mode.display_height;
  display_info->display_refresh_rate = mode.refresh_rate;
  display_info->display_interlaced = mode.is_interlaced;
  display_info->actual_display_width = (uint16_t)mode.display_width;
}
DECLARE_XBOXKRNL_EXPORT1(VdGetCurrentDisplayInformation, kVideo, kStub);

void VdQueryVideoMode(X_VIDEO_MODE* video_mode,
                      [[maybe_unused]] bool is_internal_resolution) {
  // TODO(benvanik): get info from actual display.
  std::memset(video_mode, 0, sizeof(X_VIDEO_MODE));

  // Later calculate if resolution is widescreen or not and apply flag
  // accordingly. Technically possible resolutions should depend on av_pack, but
  // we can ignore it.
  const auto resolution =
      Resolution(kernel_state()->xconfig()->ReadSetting<uint32_t>(
          XCONFIG_USER_CATEGORY, XCONFIG_USER_AV_COMPOSITE_SCREENSZ));

  const auto is_widescreen = IsWidescreen(kernel_state(), resolution);

  video_mode->display_width = resolution.width_.get();
  video_mode->display_height = resolution.height_.get();
  video_mode->is_interlaced = cvars::interlaced;
  video_mode->is_widescreen = is_widescreen;
  video_mode->is_hi_def = video_mode->display_width >= 0x500;
  video_mode->refresh_rate = GetVideoRefreshRate(kernel_state());
  video_mode->video_standard =
      static_cast<uint32_t>(GetVideoStandard(kernel_state()));
  video_mode->pixel_rate = 0x8A;
  video_mode->widescreen_flag = is_widescreen ? 0x01 : 0x03;
}

// Basically360: a mode the dashboard's Screen Resolution page is trying out
// (VdSetDisplayModeOverride), until it's confirmed or taken back.
struct DisplayModeOverride {
  uint32_t width = 0;
  uint32_t height = 0;
  float refresh_rate = 0.0f;
  bool interlaced = false;
};
static std::mutex display_override_mutex_;
static DisplayModeOverride display_override_;

void VdQueryRealVideoMode_entry(pointer_t<X_VIDEO_MODE> video_mode) {
  VdQueryVideoMode(video_mode, true);
  // While a mode is being tried, the output is in that mode: the dashboard
  // checks this before it asks "can you see a picture?".
  std::lock_guard<std::mutex> lock(display_override_mutex_);
  if (display_override_.width && display_override_.height) {
    video_mode->display_width = display_override_.width;
    video_mode->display_height = display_override_.height;
    video_mode->is_interlaced = display_override_.interlaced;
    video_mode->is_hi_def = display_override_.width >= 0x500;
    video_mode->is_widescreen =
        Resolution(static_cast<uint16_t>(display_override_.width),
                   static_cast<uint16_t>(display_override_.height))
            .is_widescreen();
    video_mode->widescreen_flag = video_mode->is_widescreen ? 0x01 : 0x03;
    if (display_override_.refresh_rate > 0.0f) {
      video_mode->refresh_rate = display_override_.refresh_rate;
    }
  }
}
DECLARE_XBOXKRNL_EXPORT1(VdQueryRealVideoMode, kVideo, kStub);

void VdQueryVideoMode_entry(pointer_t<X_VIDEO_MODE> video_mode) {
  VdQueryVideoMode(video_mode, false);
}
DECLARE_XBOXKRNL_EXPORT1(VdQueryVideoMode, kVideo, kStub);

dword_result_t VdQueryVideoFlags_entry() {
  X_VIDEO_MODE mode;
  VdQueryVideoMode(&mode, false);

  uint32_t flags = 0;
  flags |= mode.is_widescreen ? 1 : 0;
  flags |= mode.display_width >= 1280 ? 2 : 0;
  flags |= mode.display_width >= 1920 ? 4 : 0;

  return flags;
}
DECLARE_XBOXKRNL_EXPORT1(VdQueryVideoFlags, kVideo, kStub);

dword_result_t VdSetDisplayMode_entry(dword_t flags) {
  xam::b360::WaitForBootAnimation("VdSetDisplayMode");
  // Often 0x40000000.

  // 0?ccf000 00000000 00000000 000000r0

  // r: 0x00000002 |     1
  // f: 0x08000000 |    27
  // c: 0x30000000 | 28-29
  // ?: 0x40000000 |    30

  // r: 1 = Resolution is 720x480 or 720x576
  // f: 1 = Texture format is k_2_10_10_10 or k_2_10_10_10_AS_16_16_16_16
  // c: Color space (0 = RGB, 1 = ?, 2 = ?)
  // ?: (always set?)

  return 0;
}
DECLARE_XBOXKRNL_EXPORT1(VdSetDisplayMode, kVideo, kStub);

// Basically360: the dashboards' Screen Resolution page tries a mode with
// this (width, height, refresh rate, 1 = interlaced / 2 = progressive), reads
// it back with VdQueryRealVideoMode, asks "can you see a picture?" and, if
// kept, saves it to the console settings (XCONFIG_USER_AV_*_SCREENSZ), which
// Xenia's output resolution follows. 0 x 0 takes the tried mode back. It
// returns TRUE when the mode was set: 0 (the old answer) made every dashboard
// give up and keep its old mode.
dword_result_t VdSetDisplayModeOverride_entry(dword_t width, dword_t height,
                                              double_t refresh_rate,
                                              dword_t scan, lpvoid_t unk4) {
  xam::b360::WaitForBootAnimation("VdSetDisplayModeOverride");
  std::lock_guard<std::mutex> lock(display_override_mutex_);
  if (!width || !height) {
    display_override_ = DisplayModeOverride();
  } else {
    display_override_.width = width;
    display_override_.height = height;
    display_override_.refresh_rate = static_cast<float>(refresh_rate);
    display_override_.interlaced = scan == 1;
  }
  return 1;
}
DECLARE_XBOXKRNL_EXPORT1(VdSetDisplayModeOverride, kVideo, kSketchy);

// Basically360: the 360's dashboard reads the TV's EDID (which modes the TV
// takes) and sets the studio RGB range. There is no TV behind Xenia: no EDID
// block (the dashboard then offers the standard modes), and the range is the
// host's to decide.
dword_result_t VdReadEEDIDBlock_entry(dword_t block, lpvoid_t buffer) {
  return X_STATUS_UNSUCCESSFUL;
}
DECLARE_XBOXKRNL_EXPORT1(VdReadEEDIDBlock, kVideo, kStub);

// Basically360: what the console found out about the TV on its video cable.
// Every dashboard (Blades 6770, NXE 9199, Kinect 13604, Metro 17502) calls it
// before building Display > Screen Resolution, and its answer picks the list:
//   +0x00 dword  size of the block (0x23), set by the caller
//   +0x04 dword  flags; 0x80 (0x100 from the Kinect dashboards on) = the
//                TV takes sound over its digital cable: "HDMI", with the
//                fixed 480p/720p/1080i/1080p list (VdEnumerateVideoModes
//                then only says which of those the TV takes); clear = "DVI",
//                a PC monitor, with the PC modes VdEnumerateVideoModes lists
//   +0x15 byte   screen width in cm  (as in EDID; Kinect's Display > TV Size)
//   +0x16 byte   screen height in cm
//   +0x1D dword  (unaligned) connection: 1 = VGA, 2 = component, 3 = HDMI
// Missing, Xenia left the dashboard's own pointer in r3 ("success") and the
// block unfilled, so no list was picked and Screen Resolution stayed empty.
// Reported here: the b360_tv_connection cable to a TV of b360_tv_width_cm x
// b360_tv_height_cm. Where the HDMI bit moved isn't known exactly: NXE 9199
// and older read 0x80, Kinect 13604 and Metro 17502 read 0x100, so the
// kernel_build_version picks it (below 12000 = 0x80).
dword_result_t VdGetDisplayDiscoveryData_entry(lpvoid_t data) {
  if (!data) {
    return 0;
  }
  auto p = data.as<uint8_t*>();
  // Leave the caller's size at +0; clear the rest of the 0x23 bytes.
  std::memset(p + 4, 0, 0x23 - 4);
  p[0x15] =
      static_cast<uint8_t>(std::min<uint32_t>(cvars::b360_tv_width_cm, 255));
  p[0x16] =
      static_cast<uint8_t>(std::min<uint32_t>(cvars::b360_tv_height_cm, 255));
  const std::string& connection = cvars::b360_tv_connection;
  uint8_t type = 3;  // HDMI / DVI
  bool digital_sound = true;
  if (connection == "dvi") {
    digital_sound = false;
  } else if (connection == "component") {
    type = 2;
  } else if (connection == "vga") {
    type = 1;
  }
  if (digital_sound) {
    const uint32_t bit = cvars::kernel_build_version < 12000 ? 0x80 : 0x100;
    xe::store_and_swap<uint32_t>(p + 4, bit);
  }
  // Connection type, big-endian at an odd offset.
  p[0x1D] = 0;
  p[0x1E] = 0;
  p[0x1F] = 0;
  p[0x20] = type;
  return 1;
}
DECLARE_XBOXKRNL_EXPORT1(VdGetDisplayDiscoveryData, kVideo, kImplemented);

// Basically360: the modes the TV takes, handed one at a time to the caller's
// callback(mode, context); the callback returns 0 to stop. The dashboards
// read the mode block as:
//   +0x02 word   width
//   +0x04 word   height
//   +0x07 byte   3 = the TV's own (native) mode, put first in the list
//   +0x08 float  refresh rate (only ~60 Hz is kept)
//   +0x0C dword  flags: 2 = 4:3 picture, 4 = interlaced
// Over DVI they keep only the modes in their own list (640x480 up to
// 1920x1080, progressive); over HDMI and component they mark which of their
// fixed 480p/720p/1080i/1080p the TV takes. All at 60 Hz.
struct X_VD_ENUM_MODE {
  xe::be<uint16_t> unknown_0;  // 0x00
  xe::be<uint16_t> width;      // 0x02
  xe::be<uint16_t> height;     // 0x04
  uint8_t unknown_6;           // 0x06
  uint8_t type;                // 0x07
  xe::be<float> refresh_rate;  // 0x08
  xe::be<uint32_t> flags;      // 0x0C
  xe::be<uint32_t> unknown_10[4];
};
static_assert_size(X_VD_ENUM_MODE, 0x20);

dword_result_t VdEnumerateVideoModes_entry(lpvoid_t callback,
                                           lpvoid_t context) {
  if (!callback) {
    return X_STATUS_INVALID_PARAMETER;
  }
  struct Mode {
    uint16_t width, height;
    bool four_three;
    bool interlaced;
  };
  static const Mode kModes[] = {
      {640, 480, true},    {848, 480, false},  {1024, 768, true},
      {1280, 720, false},  {1280, 768, false}, {1280, 1024, true},
      {1360, 768, false},  {1440, 900, false}, {1680, 1050, false},
      {1920, 1080, false},
  };
  auto thread = XThread::GetCurrentThread();
  if (!thread) {
    return X_STATUS_UNSUCCESSFUL;
  }
  auto memory = kernel_state()->memory();
  const uint32_t mode_ptr = memory->SystemHeapAlloc(sizeof(X_VD_ENUM_MODE));
  if (!mode_ptr) {
    return X_STATUS_NO_MEMORY;
  }
  auto mode = memory->TranslateVirtual<X_VD_ENUM_MODE*>(mode_ptr);
  for (const Mode& m : kModes) {
    std::memset(mode, 0, sizeof(X_VD_ENUM_MODE));
    mode->width = m.width;
    mode->height = m.height;
    mode->refresh_rate = 60.0f;
    mode->flags = (m.four_three ? 2u : 0u) | (m.interlaced ? 4u : 0u);
    uint64_t args[] = {mode_ptr, context.guest_address()};
    const uint64_t keep_going = kernel_state()->processor()->Execute(
        thread->thread_state(), callback.guest_address(), args,
        xe::countof(args));
    if (!static_cast<uint32_t>(keep_going)) {
      break;
    }
  }
  memory->SystemHeapFree(mode_ptr);
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(VdEnumerateVideoModes, kVideo, kImplemented);

void VdSetStudioRGBMode_entry(dword_t mode) {}
DECLARE_XBOXKRNL_EXPORT1(VdSetStudioRGBMode, kVideo, kStub);

dword_result_t VdInitializeEngines_entry(unknown_t unk0, function_t callback,
                                         lpvoid_t arg, lpdword_t pfp_ptr,
                                         lpdword_t me_ptr) {
  xam::b360::WaitForBootAnimation("VdInitializeEngines");
  // r3 = 0x4F810000
  // r4 = function ptr (cleanup callback?)
  // r5 = function arg
  // r6 = PFP Microcode
  // r7 = ME Microcode
  return 1;
}
DECLARE_XBOXKRNL_EXPORT1(VdInitializeEngines, kVideo, kStub);

void VdShutdownEngines_entry() {
  xam::b360::WaitForBootAnimation("VdShutdownEngines");
  // Ignored for now.
  // Games seem to call an Initialize/Shutdown pair to query info, then
  // re-initialize.
}
DECLARE_XBOXKRNL_EXPORT1(VdShutdownEngines, kVideo, kStub);

dword_result_t VdGetGraphicsAsicID_entry() {
  // Games compare for < 0x10 and do VdInitializeEDRAM, else other
  // (retrain/etc).
  return 0x11;
}
DECLARE_XBOXKRNL_EXPORT1(VdGetGraphicsAsicID, kVideo, kStub);

dword_result_t VdEnableDisableClockGating_entry(dword_t enabled) {
  // Ignored, as it really doesn't matter.
  return 0;
}
DECLARE_XBOXKRNL_EXPORT1(VdEnableDisableClockGating, kVideo, kStub);

void VdSetGraphicsInterruptCallback_entry(function_t callback,
                                          lpvoid_t user_data) {
  xam::b360::WaitForBootAnimation("VdSetGraphicsInterruptCallback");
  // callback takes 2 params
  // r3 = bool 0/1 - 0 is normal interrupt, 1 is some acquire/lock mumble
  // r4 = user_data (r4 of VdSetGraphicsInterruptCallback)
  auto graphics_system = kernel_state()->emulator()->graphics_system();
  graphics_system->SetInterruptCallback(callback, user_data);
}
DECLARE_XBOXKRNL_EXPORT1(VdSetGraphicsInterruptCallback, kVideo, kImplemented);

void VdInitializeRingBuffer_entry(lpvoid_t ptr, int_t size_log2) {
  xam::b360::WaitForBootAnimation("VdInitializeRingBuffer");
  // r3 = result of MmGetPhysicalAddress
  // r4 = log2(size)
  // Buffer pointers are from MmAllocatePhysicalMemory with WRITE_COMBINE.
  auto graphics_system = kernel_state()->emulator()->graphics_system();
  graphics_system->InitializeRingBuffer(ptr, size_log2);
}
DECLARE_XBOXKRNL_EXPORT1(VdInitializeRingBuffer, kVideo, kImplemented);

void VdEnableRingBufferRPtrWriteBack_entry(lpvoid_t ptr,
                                           int_t block_size_log2) {
  xam::b360::WaitForBootAnimation("VdEnableRingBufferRPtrWriteBack");
  // r4 = log2(block size), 6, usually --- <=19
  auto graphics_system = kernel_state()->emulator()->graphics_system();
  graphics_system->EnableReadPointerWriteBack(ptr, block_size_log2);
}
DECLARE_XBOXKRNL_EXPORT1(VdEnableRingBufferRPtrWriteBack, kVideo, kImplemented);

// Basically360: the system command buffer - how the console's xam.xex (run for
// its system screens) draws over the title. xam hands its frame over with
// VdSetSystemCommandBuffer (0x94 bytes: +0x00 its command buffer, +0x04 its
// length in dwords, +0x08 its surface (base, format, ..., width, height) and
// two 0x38-byte blocks); the title's Direct3D fetches it every frame with
// VdGetSystemCommandBuffer and passes it to VdSwap, which runs xam's commands
// in the title's frame; VdQuerySystemCommandBuffer tells xam when that's been
// done and it can draw its next frame.
namespace {
std::mutex system_cb_mutex_;
uint8_t system_cb_[0x94] = {};
bool system_cb_set_ = false;
std::atomic<bool> system_cb_pending_{false};
std::atomic<uint32_t> system_cb_count_{0};
std::atomic<uint32_t> system_cb_run_{0};
// Physical address of a word the GPU writes each of xam's frames' number
// (system_cb_run_) to, once it's drawn.
std::atomic<uint32_t> system_cb_drawn_address_{0};
std::atomic<int64_t> system_cb_set_ms_{0};
std::atomic<uint32_t> title_color_space_{0};
int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}  // namespace

bool GetXamOverlaySurface(XamOverlaySurface& out) {
  uint32_t surface, format, width, height;
  {
    std::lock_guard<std::mutex> lock(system_cb_mutex_);
    if (!system_cb_set_) {
      return false;
    }
    surface = xe::load_and_swap<uint32_t>(system_cb_ + 0x08);
    format = xe::load_and_swap<uint32_t>(system_cb_ + 0x0C);
    width = xe::load_and_swap<uint32_t>(system_cb_ + 0x14);
    height = xe::load_and_swap<uint32_t>(system_cb_ + 0x18);
  }
  if (!surface || !width || !height || width > 4096 || height > 4096) {
    return false;
  }
  uint32_t physical = kernel_memory()->GetPhysicalAddress(surface);
  if (physical == UINT32_MAX) {
    return false;
  }
  out.physical_address = physical;
  out.format = format;
  out.width = width;
  out.height = height;
  out.frames_run = system_cb_run_.load();
  out.frames_drawn = 0;
  if (const uint32_t drawn = system_cb_drawn_address_.load()) {
    out.frames_drawn = xe::load_and_swap<uint32_t>(
        kernel_memory()->TranslatePhysical<const uint8_t*>(drawn));
  }
  out.ms_since_set = NowMs() - system_cb_set_ms_.load();
  out.title_color_space = title_color_space_.load(std::memory_order_relaxed);
  return true;
}

void VdGetSystemCommandBuffer_entry(lpunknown_t p0_ptr, lpunknown_t p1_ptr) {
  {
    std::lock_guard<std::mutex> lock(system_cb_mutex_);
    if (system_cb_set_) {
      std::memcpy(p0_ptr.as<uint8_t*>(), system_cb_, sizeof(system_cb_));
      xe::store_and_swap<uint32_t>(p1_ptr, 0xBEEF0001);
      return;
    }
  }
  p0_ptr.Zero(0x94);
  xe::store_and_swap<uint32_t>(p0_ptr, 0xBEEF0000);
  xe::store_and_swap<uint32_t>(p1_ptr, 0xBEEF0001);
}
DECLARE_XBOXKRNL_EXPORT2(VdGetSystemCommandBuffer, kVideo, kStub,
                         kHighFrequency);

void VdSetSystemCommandBuffer_entry(lpvoid_t block_ptr) {
  if (!block_ptr) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(system_cb_mutex_);
    std::memcpy(system_cb_, block_ptr.as<uint8_t*>(), sizeof(system_cb_));
    system_cb_set_ = true;
  }
  system_cb_pending_.store(true);
  system_cb_set_ms_.store(NowMs());
  const uint32_t n = system_cb_count_.fetch_add(1);
  if (n < 8 || (n % 600) == 0) {
    auto w = [&](uint32_t o) {
      return xe::load_and_swap<uint32_t>(block_ptr.as<uint8_t*>() + o);
    };
    XELOGI(
        "VdSetSystemCommandBuffer #{}: commands {:08X} ({} dwords), surface "
        "{:08X} format {:X} param {:08X} size {}x{}, blocks {} {}",
        n, w(0x00), w(0x04), w(0x08), w(0x0C), w(0x10), w(0x14), w(0x18),
        w(0x1C), w(0x90));
    // The whole block, and (for a few frames) xam's commands, to work out how
    // the console puts xam's picture on screen.
    std::string block;
    for (uint32_t o = 0; o < 0x94; o += 4) {
      block += fmt::format("{}{:08X}", o ? " " : "", w(o));
    }
    XELOGI("VdSetSystemCommandBuffer #{} block: {}", n, block);
    if (n == 1 || n == 4) {
      const uint32_t length = w(0x04) & 0xFFFFF;
      auto commands = kernel_memory()->TranslatePhysical<uint8_t*>(w(0x00));
      for (uint32_t i = 0; i < length && i < 4096; i += 8) {
        std::string line;
        for (uint32_t j = i; j < i + 8 && j < length; ++j) {
          line += fmt::format(" {:08X}",
                              xe::load_and_swap<uint32_t>(commands + j * 4));
        }
        XELOGI("VdSystemCommands #{} +{:04X}:{}", n, i, line);
      }
    }
  }
}
DECLARE_XBOXKRNL_EXPORT1(VdSetSystemCommandBuffer, kVideo, kImplemented);

dword_result_t VdQuerySystemCommandBuffer_entry(dword_t unk) {
  // TRUE when xam's last frame has gone into a title frame (or there was none).
  // xam's UI thread asks in a loop until then - a short sleep while it waits
  // keeps that from taking a whole core from the title's threads.
  if (system_cb_pending_.load()) {
    std::this_thread::sleep_for(std::chrono::microseconds(500));
    return 0;
  }
  return 1;
}
DECLARE_XBOXKRNL_EXPORT2(VdQuerySystemCommandBuffer, kVideo, kImplemented,
                         kHighFrequency);

void VdSetSystemCommandBufferGpuIdentifierAddress_entry(lpunknown_t unk) {
  xam::b360::WaitForBootAnimation(
      "VdSetSystemCommandBufferGpuIdentifierAddress");
  // r3 = 0x2B10(d3d?) + 8
}
DECLARE_XBOXKRNL_EXPORT1(VdSetSystemCommandBufferGpuIdentifierAddress, kVideo,
                         kStub);

// VdVerifyMEInitCommand
// r3
// r4 = 19
// no op?

// Basically360: the hardware scaler's set-up (VdInitializeScalerCommandBuffer).
static std::atomic<uint32_t> scaler_source_xy_{0};
static std::atomic<uint32_t> scaler_source_wh_{0};
static std::atomic<uint32_t> scaler_output_wh_{0};
static std::atomic<uint32_t> scaler_front_buffer_wh_{0};
// The source area is xam's surface, not a part of the title's front buffer.
static std::atomic<bool> scaler_source_is_xam_{false};

// The Direct3D of the old dashboards (Blades 1888 to 5787 seen) sets the scaler
// to the size of xam's surface (852x480) while one of xam's screens is open,
// and back once it's closed: on the console the display then shows that
// surface, with the title drawn small behind xam's windows. Here xam's surface
// is laid over the title's whole picture (XamOverlayDrawer), so that source
// area says nothing about the title's front buffer.
static bool IsXamSurfaceScalerSource(uint32_t source_wh) {
  XamOverlaySurface surface;
  if (!GetXamOverlaySurface(surface) ||
      source_wh != ((surface.width << 16) | surface.height)) {
    return false;
  }
  // (The surface is kept after xam's screens close: only while one is open, or
  // was just now, as the overlay does.)
  return surface.ms_since_set <= 500 || xam::b360::XamLleUiActive();
}

dword_result_t VdInitializeScalerCommandBuffer_entry(
    dword_t scaler_source_xy,      // ((uint16_t)y << 16) | (uint16_t)x
    dword_t scaler_source_wh,      // ((uint16_t)h << 16) | (uint16_t)w
    dword_t scaled_output_xy,      // ((uint16_t)y << 16) | (uint16_t)x
    dword_t scaled_output_wh,      // ((uint16_t)h << 16) | (uint16_t)w
    dword_t front_buffer_wh,       // ((uint16_t)h << 16) | (uint16_t)w
    dword_t vertical_filter_type,  // 7?
    pointer_t<X_D3DFILTER_PARAMETERS> vertical_filter_params,    //
    dword_t horizontal_filter_type,                              // 7?
    pointer_t<X_D3DFILTER_PARAMETERS> horizontal_filter_params,  //
    lpvoid_t unk9,                                               //
    lpvoid_t dest_ptr,  // Points to the first 80000000h where the memcpy
                        // sources from.
    dword_t dest_count  // Count in words.
) {
  // We could fake the commands here, but I'm not sure the game checks for
  // anything but success (non-zero ret).
  // For now, we just fill it with NOPs.
  // Basically360: the source area, output size and front buffer size kept for
  // VdSwap (each word is (w << 16) | h, as the dashboards pass them).
  scaler_source_xy_.store(scaler_source_xy);
  scaler_source_wh_.store(scaler_source_wh);
  scaler_output_wh_.store(scaled_output_wh);
  scaler_front_buffer_wh_.store(front_buffer_wh);
  scaler_source_is_xam_.store(IsXamSurfaceScalerSource(scaler_source_wh));
  auto dest = dest_ptr.as_array<uint32_t>();
  for (size_t i = 0; i < dest_count; ++i) {
    dest[i] = 0x80000000;
  }

  uint32_t fb_x = (scaled_output_wh >> 16) & 0xFFFF;
  uint32_t fb_y = scaled_output_wh & 0xFFFF;
  const bool forced_widescreen =
      kernel_state()->xconfig()->ReadSetting<uint32_t>(
          XCONFIG_USER_CATEGORY, XCONFIG_USER_VIDEO_FLAGS) &
      X_VIDEO_FLAGS::Widescreen;

  auto aspect = CalculateScaledAspectRatio(fb_x, fb_y, forced_widescreen);

  auto graphics_system = kernel_state()->emulator()->graphics_system();
  graphics_system->SetScaledAspectRatio(aspect.first, aspect.second);

  return (uint32_t)dest_count;
}
DECLARE_XBOXKRNL_EXPORT2(VdInitializeScalerCommandBuffer, kVideo, kImplemented,
                         kSketchy);

struct BufferScaling {
  xe::be<uint16_t> fb_width;
  xe::be<uint16_t> fb_height;
  xe::be<uint16_t> bb_width;
  xe::be<uint16_t> bb_height;
};
void AppendParam(StringBuffer* string_buffer, pointer_t<BufferScaling> param) {
  string_buffer->AppendFormat(
      "{:08X}(scale {}x{} -> {}x{}))", param.guest_address(),
      uint16_t(param->bb_width), uint16_t(param->bb_height),
      uint16_t(param->fb_width), uint16_t(param->fb_height));
}

// Basically360: xam's graphics notification routine (the console's own
// xam.xex, run for its system screens, registers one) - told about the title's
// display as the console's kernel tells it.
static std::atomic<uint32_t> xam_graphics_notification_{0};

void VdRegisterXamGraphicsNotification_entry(lpvoid_t routine) {
  xam_graphics_notification_.store(routine.guest_address());
  XELOGI("VdRegisterXamGraphicsNotification: xam's routine {:08X}",
         routine.guest_address());
}
DECLARE_XBOXKRNL_EXPORT1(VdRegisterXamGraphicsNotification, kVideo,
                         kImplemented);

dword_result_t VdCallGraphicsNotificationRoutines_entry(
    unknown_t unk0, pointer_t<BufferScaling> args_ptr) {
  assert_true(unk0 == 1);

  // TODO(benvanik): what does this mean, I forget:
  // callbacks get 0, r3, r4
  if (const uint32_t routine = xam_graphics_notification_.load()) {
    auto thread = XThread::GetCurrentThread();
    if (thread) {
      uint64_t args[] = {0, uint32_t(unk0), args_ptr.guest_address()};
      kernel_state()->processor()->Execute(thread->thread_state(), routine,
                                           args, xe::countof(args));
    }
  }
  return 0;
}
DECLARE_XBOXKRNL_EXPORT2(VdCallGraphicsNotificationRoutines, kVideo,
                         kImplemented, kSketchy);

dword_result_t VdIsHSIOTrainingSucceeded_entry() {
  // BOOL return value
  return 1;
}
DECLARE_XBOXKRNL_EXPORT1(VdIsHSIOTrainingSucceeded, kVideo, kStub);

dword_result_t VdPersistDisplay_entry(unknown_t unk0, lpdword_t unk1_ptr) {
  xam::b360::WaitForBootAnimation("VdPersistDisplay");
  // unk1_ptr needs to be populated with a pointer passed to
  // MmFreePhysicalMemory(1, *unk1_ptr).
  if (unk1_ptr) {
    auto heap = kernel_memory()->LookupHeapByType(true, 16 * 1024);
    uint32_t unk1_value;
    heap->Alloc(64, 32, kMemoryAllocationReserve | kMemoryAllocationCommit,
                kMemoryProtectNoAccess, false, &unk1_value);
    *unk1_ptr = unk1_value;
  }

  return 1;
}
DECLARE_XBOXKRNL_EXPORT2(VdPersistDisplay, kVideo, kImplemented, kSketchy);

dword_result_t VdRetrainEDRAMWorker_entry(unknown_t unk0) { return 0; }
DECLARE_XBOXKRNL_EXPORT1(VdRetrainEDRAMWorker, kVideo, kStub);

dword_result_t VdRetrainEDRAM_entry(unknown_t unk0, unknown_t unk1,
                                    unknown_t unk2, unknown_t unk3,
                                    unknown_t unk4, unknown_t unk5) {
  return 0;
}
DECLARE_XBOXKRNL_EXPORT1(VdRetrainEDRAM, kVideo, kStub);

void VdSwap_entry(
    lpvoid_t buffer_ptr,        // ptr into primary ringbuffer
    lpvoid_t fetch_ptr,         // frontbuffer Direct3D 9 texture header fetch
    lpunknown_t unk2,           // system writeback ptr
    lpunknown_t unk3,           // buffer from VdGetSystemCommandBuffer
    lpunknown_t unk4,           // from VdGetSystemCommandBuffer (0xBEEF0001)
    lpdword_t frontbuffer_ptr,  // ptr to frontbuffer address
    lpdword_t texture_format_ptr, lpdword_t color_space_ptr, lpdword_t width,
    lpdword_t height) {
  xam::b360::WaitForBootAnimation("VdSwap");
  xam::b360::StartPendingGame();
  gpu::GraphicsSystem::swap_count.fetch_add(1, std::memory_order_relaxed);
  // All of these parameters are REQUIRED.
  assert(buffer_ptr);
  assert(fetch_ptr);
  assert(frontbuffer_ptr);
  assert(texture_format_ptr);
  assert(width);
  assert(height);

  namespace xenos = xe::gpu::xenos;

  xenos::xe_gpu_texture_fetch_t gpu_fetch;
  xe::copy_and_swap_32_unaligned(
      &gpu_fetch, reinterpret_cast<uint32_t*>(fetch_ptr.host_address()), 6);

  // The fetch constant passed is not a true GPU fetch constant, but rather, the
  // fetch constant stored in the Direct3D 9 texture header, which contains the
  // address in one of the virtual mappings of the physical memory rather than
  // the physical address itself. We're emulating swapping in the GPU subsystem,
  // which works with GPU memory addresses (physical addresses directly) from
  // proper fetch constants like ones used to bind textures to shaders, not CPU
  // MMU addresses, so translation from virtual to physical is needed.
  uint32_t frontbuffer_virtual_address = gpu_fetch.base_address << 12;
  assert_true(*frontbuffer_ptr == frontbuffer_virtual_address);
  uint32_t frontbuffer_physical_address =
      kernel_memory()->GetPhysicalAddress(frontbuffer_virtual_address);
  assert_true(frontbuffer_physical_address != UINT32_MAX);
  if (frontbuffer_physical_address == UINT32_MAX) {
    // Xenia-specific safety check.
    XELOGE("VdSwap: Invalid front buffer virtual address 0x{:08X}",
           frontbuffer_virtual_address);
    return;
  }
  gpu_fetch.base_address = frontbuffer_physical_address >> 12;
  XE_MAYBE_UNUSED
  auto texture_format = gpu::xenos::TextureFormat(texture_format_ptr.value());
  auto color_space = *color_space_ptr;
  assert_true(texture_format == gpu::xenos::TextureFormat::k_8_8_8_8 ||
              texture_format ==
                  gpu::xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16);
  // 0 RGB; 1 YCbCr (the Kinect dashboard's video player) - passed on to the
  // swap, whose output converts it as the console's display does.
  assert_true(*width == 1 + gpu_fetch.size_2d.width);
  assert_true(*height == 1 + gpu_fetch.size_2d.height);

  // The caller seems to reserve 64 words (256b) in the primary ringbuffer
  // for this method to do what it needs. We just zero them out and send a
  // token value. It'd be nice to figure out what this is really doing so
  // that we could simulate it, though due to TCR I bet all games need to
  // use this method.
  buffer_ptr.Zero(64 * 4);

  uint32_t offset = 0;
  auto dwords = buffer_ptr.as_array<uint32_t>();

  auto write_fetch = [&]() {
    dwords[offset++] =
        xenos::MakePacketType0(gpu::XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0, 6);
    dwords[offset++] = gpu_fetch.dword_0;
    dwords[offset++] = gpu_fetch.dword_1;
    dwords[offset++] = gpu_fetch.dword_2;
    dwords[offset++] = gpu_fetch.dword_3;
    dwords[offset++] = gpu_fetch.dword_4;
    dwords[offset++] = gpu_fetch.dword_5;
  };

  // Basically360: the hardware scaler shows only its source area of the front
  // buffer, scaled to the output. The Kinect dashboard's video player uses
  // that: opening, it presents 1920x1080 buffers with only an 852x480
  // "loading" area drawn (scaled to 1280x720); at a 1080p output it plays in
  // the top-left 1280x720 of 1920x1080 buffers (scaled to 1920x1080). The
  // whole buffer here showed the rest - untouched memory - beside it. (Where
  // the source is the whole front buffer, the usual set-up, nothing changes;
  // nor where it's xam's surface, see IsXamSurfaceScalerSource.)
  if (!scaler_source_is_xam_.load()) {
    const uint32_t fb_wh = scaler_front_buffer_wh_.load();
    const uint32_t src_wh = scaler_source_wh_.load();
    const uint32_t src_w = src_wh >> 16, src_h = src_wh & 0xFFFF;
    if (fb_wh && !scaler_source_xy_.load() && (fb_wh >> 16) == *width &&
        (fb_wh & 0xFFFF) == *height && src_w && src_h && src_w <= *width &&
        src_h <= *height && (src_w < *width || src_h < *height)) {
      gpu_fetch.size_2d.width = src_w - 1;
      gpu_fetch.size_2d.height = src_h - 1;
      static std::atomic<uint32_t> logged_crop{0};
      if (logged_crop.fetch_add(1) < 2) {
        XELOGI(
            "VdSwap: showing the scaler's source area {}x{} of the {}x{} front "
            "buffer",
            src_w, src_h, uint32_t(*width), uint32_t(*height));
      }
    }
  }

  // Basically360: the title's frontbuffer as xam's commands get it (below).
  // A YCbCr one (the Kinect dashboard's video player) would come out of xam's
  // dimmed copy of it unconverted - purple and green - as only the swap's
  // output converts it: xam gets it with every channel read as 0 and alpha as
  // 1 instead (the texture fetch swizzle), so its backdrop is plain black,
  // which the overlay leaves see-through and dims the converted title behind
  // itself (b360_xam_overlay_backdrop).
  title_color_space_.store(color_space, std::memory_order_relaxed);
  xenos::xe_gpu_texture_fetch_t xam_fetch = gpu_fetch;
  if (color_space) {
    xam_fetch.swizzle = XE_GPU_MAKE_TEXTURE_SWIZZLE(0, 0, 0, 1);
  }

  // Basically360: xam's system screens (the system command buffer it handed
  // over, as the title's Direct3D passes it here) - its commands run in this
  // frame, with the title's frontbuffer in fetch constant 0 (b360_xam_fetch0:
  // as the console's VdSwap leaves it, so xam can draw the title, dimmed,
  // behind its windows), and the frontbuffer's fetch constant written again
  // after them for the swap.
  if (unk3 && system_cb_pending_.load() && cvars::b360_xam_fetch0) {
    dwords[offset++] =
        xenos::MakePacketType0(gpu::XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0, 6);
    dwords[offset++] = xam_fetch.dword_0;
    dwords[offset++] = xam_fetch.dword_1;
    dwords[offset++] = xam_fetch.dword_2;
    dwords[offset++] = xam_fetch.dword_3;
    dwords[offset++] = xam_fetch.dword_4;
    dwords[offset++] = xam_fetch.dword_5;
    // ...and in fetch constant 15, the one xam's commands leave alone (they
    // set 0-14 and 16-31) and its first draw - the title behind its windows,
    // dimmed - samples (its pixel shader's texture fetch, const_index 15):
    // without it that draw was solid black, and the windows had nothing see-
    // through to go by.
    dwords[offset++] = xenos::MakePacketType0(
        gpu::XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + 15 * 6, 6);
    dwords[offset++] = xam_fetch.dword_0;
    dwords[offset++] = xam_fetch.dword_1;
    dwords[offset++] = xam_fetch.dword_2;
    dwords[offset++] = xam_fetch.dword_3;
    dwords[offset++] = xam_fetch.dword_4;
    dwords[offset++] = xam_fetch.dword_5;
  }
  if (unk3 && system_cb_pending_.load()) {
    const uint32_t commands = xe::load_and_swap<uint32_t>(unk3.as<uint8_t*>());
    const uint32_t length =
        xe::load_and_swap<uint32_t>(unk3.as<uint8_t*>() + 4) & 0xFFFFF;
    if (commands && commands != 0xBEEF0000 && length) {
      if (cvars::b360_xam_clear) {
        // Its copy of the frame into its 852x480 surface (RB_COPY_CONTROL
        // "convert", the surface's pitch and height in RB_COPY_DEST_PITCH):
        // made to clear the render target too, to transparent black (its
        // RB_COLOR_CLEAR, 0), so its next frame starts from nothing, as it
        // does on the console.
        auto memory = kernel_state()->memory();
        if (auto p =
                memory->TranslatePhysical<uint8_t*>(commands & 0x1FFFFFFF)) {
          static std::atomic<uint32_t> patched{0};
          bool skipped_backdrop = false;
          for (uint32_t i = 0; i < length;) {
            const uint32_t h = xe::load_and_swap<uint32_t>(p + i * 4);
            const uint32_t type = h >> 30;
            if (type == 0) {
              const uint32_t base = h & 0x7FFF;
              const uint32_t n = ((h >> 16) & 0x3FFF) + 1;
              const bool one = (h >> 15) & 1;
              if (!one && base <= 0x2318 && base + n > 0x231A &&
                  i + n < length) {
                uint8_t* control = p + (i + 1 + (0x2318 - base)) * 4;
                const uint32_t pitch = xe::load_and_swap<uint32_t>(
                    p + (i + 1 + (0x231A - base)) * 4);
                const uint32_t value = xe::load_and_swap<uint32_t>(control);
                if (((value >> 20) & 3) == 1 && (pitch & 0x3FFF) == 0x360 &&
                    ((pitch >> 16) & 0x3FFF) == 0x1E0 && !(value & 0x100)) {
                  xe::store_and_swap<uint32_t>(control, value | 0x100);
                  if (patched.fetch_add(1) < 2) {
                    XELOGI(
                        "VdSwap: xam's copy into its surface clears its "
                        "windows too (b360_xam_clear)");
                  }
                }
              }
              if (!cvars::b360_xam_clear_color.empty() && !one &&
                  base <= 0x231E && base + n > 0x231E && i + n < length) {
                xe::store_and_swap<uint32_t>(
                    p + (i + 1 + (0x231E - base)) * 4,
                    uint32_t(std::strtoul(cvars::b360_xam_clear_color.c_str(),
                                          nullptr, 16)));
              }
              i += 1 + n;
            } else if (type == 3) {
              const uint32_t n3 = ((h >> 16) & 0x3FFF) + 1;
              if (cvars::b360_xam_skip_backdrop && ((h >> 8) & 0x7F) == 0x22 &&
                  !skipped_backdrop && i + 2 < length) {
                // the first DRAW_INDX: its index count to 0
                uint8_t* init = p + (i + 2) * 4;
                xe::store_and_swap<uint32_t>(
                    init, xe::load_and_swap<uint32_t>(init) & 0xFFFF);
                skipped_backdrop = true;
              }
              i += 1 + n3;
            } else if (type == 2) {
              i += 1;
            } else {
              i += 3;
            }
          }
        }
      }
      // Its draws wait for their pipelines: with async_shader_compilation the
      // ones not made yet are left out, and as the first of xam's windows
      // opened that was all of them - its copy into its surface then took what
      // the title had left in the EDRAM, a 1280-wide picture read as an
      // 852-wide one: stripes.
      dwords[offset++] =
          xenos::MakePacketType3(xenos::PM4_XE_AWAIT_PIPELINES, 1);
      dwords[offset++] = 1;
      dwords[offset++] = xenos::MakePacketType3(xenos::PM4_INDIRECT_BUFFER, 2);
      dwords[offset++] = commands;
      dwords[offset++] = length;
      dwords[offset++] =
          xenos::MakePacketType3(xenos::PM4_XE_AWAIT_PIPELINES, 1);
      dwords[offset++] = 0;
      // Its number, for the overlay to know that it's there: these commands
      // run later, on the GPU's own thread.
      uint32_t drawn_address = system_cb_drawn_address_.load();
      if (!drawn_address) {
        const uint32_t word =
            kernel_memory()->SystemHeapAlloc(4, 4, kSystemHeapPhysical);
        if (word) {
          kernel_memory()->Zero(word, 4);
          drawn_address = kernel_memory()->GetPhysicalAddress(word);
          system_cb_drawn_address_.store(drawn_address);
        }
      }
      if (drawn_address) {
        dwords[offset++] = xenos::MakePacketType3(xenos::PM4_MEM_WRITE, 2);
        dwords[offset++] = drawn_address | uint32_t(xenos::Endian::k8in32);
        dwords[offset++] = system_cb_run_.load() + 1;
      }
      if (!cvars::b360_xam_dump_commands.empty()) {
        // (diagnostics) xam's commands and the buffers they call, raw: a
        // record per buffer - its address, its length in dwords, the dwords.
        static std::atomic<uint32_t> runs{0}, dumped{0};
        const uint32_t run = runs.fetch_add(1);
        if (run % 60 == 59 && dumped.load() < 40) {
          auto path = cvars::b360_xam_dump_commands /
                      fmt::format("xam_cb_{:04}.bin", dumped.fetch_add(1));
          if (FILE* f = xe::filesystem::OpenFile(path, "wb")) {
            auto memory = kernel_state()->memory();
            auto write_buffer = [&](uint32_t address, uint32_t count) {
              const uint32_t head[3] = {address, count,
                                        frontbuffer_physical_address};
              std::fwrite(head, 4, 3, f);
              if (auto p = memory->TranslatePhysical<const uint8_t*>(
                      address & 0x1FFFFFFF)) {
                std::fwrite(p, 4, count, f);
              }
            };
            write_buffer(commands, length);
            // the buffers it calls (one level)
            if (auto p = memory->TranslatePhysical<const uint8_t*>(
                    commands & 0x1FFFFFFF)) {
              for (uint32_t i = 0; i < length;) {
                const uint32_t h = xe::load_and_swap<uint32_t>(p + i * 4);
                const uint32_t type = h >> 30;
                if (type == 3) {
                  const uint32_t op = (h >> 8) & 0x7F;
                  const uint32_t n = ((h >> 16) & 0x3FFF) + 1;
                  if (op == 0x27 && i + 2 < length) {  // IM_LOAD: the shader
                    const uint32_t a =
                        xe::load_and_swap<uint32_t>(p + i * 4 + 4);
                    const uint32_t c =
                        xe::load_and_swap<uint32_t>(p + i * 4 + 8) & 0xFFFF;
                    if (c && c < 0x10000) {
                      write_buffer(a & ~3u, c);
                    }
                  }
                  if ((op == 0x3F || op == 0x37) && i + 2 < length) {
                    const uint32_t a =
                        xe::load_and_swap<uint32_t>(p + i * 4 + 4);
                    const uint32_t c =
                        xe::load_and_swap<uint32_t>(p + i * 4 + 8) & 0xFFFFF;
                    if (c && c < 0x100000) {
                      write_buffer(a, c);
                    }
                  }
                  i += 1 + n;
                } else if (type == 0) {
                  i += 1 + (((h >> 16) & 0x3FFF) + 1);
                } else if (type == 2) {
                  i += 1;
                } else {
                  i += 3;
                }
              }
            }
            std::fclose(f);
          }
        }
      }
      static std::atomic<uint32_t> logged{0};
      if (logged.fetch_add(1) < 4) {
        // (unk4 is the word VdGetSystemCommandBuffer gave out, 0xBEEF0001, not
        // a pointer: where nothing is mapped at that address, reading it
        // crashed Xenia the first time one of xam's screens opened.)
        XELOGI(
            "VdSwap: xam's commands {:08X} ({} dwords) run in the frame for "
            "frontbuffer {:08X} ({}x{}, format {}), unk4 {:08X}",
            commands, length, frontbuffer_physical_address, uint32_t(*width),
            uint32_t(*height), uint32_t(texture_format_ptr.value()),
            unk4.guest_address());
      }
    }
    system_cb_pending_.store(false);
    system_cb_run_.fetch_add(1);
  }

  // Write in the GPU texture fetch.
  write_fetch();

  dwords[offset++] = xenos::MakePacketType3(xenos::PM4_XE_SWAP, 5);
  dwords[offset++] = xe::gpu::xenos::kSwapSignature;
  dwords[offset++] = frontbuffer_physical_address;

  dwords[offset++] = *width;
  dwords[offset++] = *height;
  dwords[offset++] = color_space;

  // Fill the rest of the buffer with NOP packets.
  for (uint32_t i = offset; i < 64; i++) {
    dwords[i] = xenos::MakePacketType2();
  }
}
DECLARE_XBOXKRNL_EXPORT3(VdSwap, kVideo, kImplemented, kHighFrequency,
                         kImportant);

void RegisterVideoExports(xe::cpu::ExportResolver* export_resolver,
                          KernelState* kernel_state) {
  auto memory = kernel_state->memory();

  // Allocate single page that stores all pointers instead of separate pages.
  const uint32_t baseAllocation =
      memory->SystemHeapAlloc(40, 32, kSystemHeapPhysical);  // 40 bytes

  // VdGlobalDevice (4b)
  // Pointer to a global D3D device. Games only seem to set this, so we don't
  // have to do anything. We may want to read it back later, though.
  const uint32_t pVdGlobalDevice = 0x801E6FC4;
  export_resolver->SetVariableMapping("xboxkrnl.exe", ordinals::VdGlobalDevice,
                                      pVdGlobalDevice);
  xe::store_and_swap<uint32_t>(memory->TranslateVirtual(pVdGlobalDevice),
                               baseAllocation);

  // VdGlobalXamDevice (4b)
  // Pointer to the XAM D3D device, which we don't have.
  const uint32_t pVdGlobalXamDevice = 0x801E6FC8;
  export_resolver->SetVariableMapping(
      "xboxkrnl.exe", ordinals::VdGlobalXamDevice, pVdGlobalXamDevice);
  xe::store_and_swap<uint32_t>(memory->TranslateVirtual(pVdGlobalXamDevice), 0);

  // VdGpuClockInMHz (4b)
  // GPU clock. Xenos is 500MHz. Hope nothing is relying on this timing...
  const uint32_t pVdGpuClockInMHz = 0x801D0E94;
  export_resolver->SetVariableMapping("xboxkrnl.exe", ordinals::VdGpuClockInMHz,
                                      pVdGpuClockInMHz);
  xe::store_and_swap<uint32_t>(memory->TranslateVirtual(pVdGpuClockInMHz), 500);

  // VdHSIOCalibrationLock (28b)
  // CriticalSection.
  const uint32_t pVdHSIOCalibrationLock = 0x801D1210;
  export_resolver->SetVariableMapping(
      "xboxkrnl.exe", ordinals::VdHSIOCalibrationLock, pVdHSIOCalibrationLock);
  auto hsio_lock =
      memory->TranslateVirtual<X_RTL_CRITICAL_SECTION*>(pVdHSIOCalibrationLock);
  xeRtlInitializeCriticalSectionAndSpinCount(hsio_lock, pVdHSIOCalibrationLock,
                                             10000);
}

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe
