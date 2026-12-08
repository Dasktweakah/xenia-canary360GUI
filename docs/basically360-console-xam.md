# Basically360: the console's own system screens (xam.xex run for real)

Goal: the dashboard (dash.xex 17559) opens the console's own system windows (Sign In,
keyboard, device selector, message boxes, the Guide) instead of Basically360's, by running the
real xam.xex 17559 and its system apps inside Xenia, as the console does. Everything here is
behind `--b360_xam_lle` (off by default). The console files come from the user's own copy, read
at run time.

## How the console does it (from xam.xex 17559)

- The system screens are separate modules in the system update / flash: `signin.xex`, `vk.xex`
  (keyboard), `deviceselector.xex`, `hud.xex` (Guide), `gamerprofile.xex`, `createprofile.xex`,
  `huduiskin.xex` (the system XUI skin, resource-only). The update package names them
  `$flash_<name>`. Fixed bases: signin/gamerprofile/createprofile 0x90100000, huduiskin
  0x90F90000, hud 0x913E0000, deviceselector 0x916D0000, vk 0x917D0000. xam keeps a name table
  of them (0x815F9314.., 0x815F9B44..) and loads them on demand.
- They import XUI (`Xui*`, 194 exports) and xam's app/message API from xam.xex. Each starts its
  own XUI context (XuiInit, XuiRenderCreateDC, XuiRenderBegin/Present).
- xam's Direct3D picks its device by process type: `KeGetCurrentProcessType() == 2` (system) ->
  `*VdGlobalXamDevice`, else `*VdGlobalDevice` (0x81835AA8 and ~40 more places).
- xam's graphics setup 0x816C9EA0 (needs XboxHardwareInfo flag 0x200 - "video") allocates three
  256 KB buffers (0x81AA1B04..0C) and a mode-2 device (0x8183EA40(0, 2, ...) -> 0x8184B368: a
  recording device, NOT registered in VdGlobalXamDevice) stored at 0x81AA1B14, and an object at
  0x81AA1B00 (0x81842118).
- xam hands its drawing to the kernel with `VdSetSystemCommandBuffer` (0x81842B08..0x81842BF8):
  a 0x94-byte block - +0x00 command buffer address, +0x04 size, +0x08 surface base
  (& ~0xFFF), +0x0C format (& 0x3F), +0x10 param, +0x14 width, +0x18 height, +0x1C flag + 0x38
  bytes, +0x90 flag + 0x38 bytes. The title's D3D (dash 0x921A5D2C) calls
  `VdGetSystemCommandBuffer(&block, &id)` each frame and passes `&block` to `VdSwap` (its 3rd
  pointer argument), which on the console runs xam's commands and lays xam's surface over the
  frame. Xenia stubs both (`VdGetSystemCommandBuffer` zeroes 0x94 bytes, `VdSwap` ignores it).
- xam's UI thread (started by 0x816CEBD8, thread routine 0x816CE8B0): registers its graphics
  notification routine (0x816CBFD8) with `VdRegisterXamGraphicsNotification`, sets up XUI
  drawing (0x816C8328: XuiRenderInitShared, XuiRenderCreateDC), loads
  `\SystemRoot\huduiskin.xex`, the font `media:\XenonJKLatin.xtt`, its skin, then waits.
- `XamShowSigninUIp` (0x816C19C8 -> 0x816C1868) = `XamAppRequestLoadEx` then
  `XMsgInProcessCall(0xFE, 0x21001, ...)` to the HUD app; 0x65B when that app isn't there.
- xam's DllMain 0x81696AF0 -> 0x816968A8: synchronous inits, then tasks 0x816964A8 (DVD tray),
  0x81696558 (system/UI: power, SMC, ... and 0x816CEBD8), 0x81682914 (files), 0x81696988.

## What's in the fork

- `src/xenia/kernel/xam/b360_xamlle.cc`: the harness. `--b360_xam_lle` loads xam.xex (named
  "xam", so Xenia's special case applies: no DLL_PROCESS_ATTACH, threads get
  DLL_THREAD_ATTACH, which records xam's module handle) before the title starts, sets
  XboxHardwareInfo flag 0x200, links `\SystemRoot`, applies `--b360_xam_lle_patches`
  ("addr=word" or "addr=ret:value"), then runs `--b360_xam_lle_calls` on a system-process thread:
  "addr[:arg...][!]" (arg h = xam's module handle; ! = go on after a negative result),
  "@addr" logs a word, "~ms" waits.
- Kernel: `VdRegisterXamGraphicsNotification` (recorded; called from
  `VdCallGraphicsNotificationRoutines` with 0, r3, r4).
- Loader: resource-only xex modules load (huduiskin.xex); for the dashboard, a module that isn't
  found is looked for as `$flash_<name>` in the same folder.
- Loader: the console's system apps (bound to `\Device\Flash\`, loaded between 0x90000000 and
  the dashboard - hud.xex, signin.xex, vk.xex...) get the real xam.xex's exports for their xam
  imports (`--b360_xam_lle_sysapps`, on by default; `--b360_xam_lle_hle_imports` keeps chosen
  ordinals on Xenia's xam).
- Kernel: the system command buffer. `VdSetSystemCommandBuffer` keeps xam's 0x94-byte block,
  `VdGetSystemCommandBuffer` hands it to the title's Direct3D, `VdSwap` runs xam's commands
  (INDIRECT_BUFFER) in the title's frame, `VdQuerySystemCommandBuffer` is TRUE once that's done
  (xam's UI loop waits on it before drawing its next frame).
- The overlay: `XamOverlayDrawer` (src/xenia/app/b360_xam_overlay.cc) reads xam's surface from
  guest memory (resolves reach it through `readback_resolve`), untiles it and draws it over the
  16:9 guest output with the immediate drawer - D3D12 and Vulkan alike. Cvars
  `b360_xam_overlay(_tiled/_order/_premultiplied/_dump)`.
- `--b360_xam_lle_forward`: the title's XamShowSigninUI(Ex/p), XamShowKeyboardUI,
  XamShowMessageBoxUI(Ex), XamShowDeviceSelectorUI, XamShowCreateProfileUI,
  XamShowGamerCardUIForXUID and XamShowFriendsUI call the real xam's export with the title's own
  registers and stack.

## Tested (cloud copy, Wine + lavapipe)

Copy `$flash_huduiskin.xex`, `$flash_signin.xex`, `$flash_hud.xex`, `$flash_vk.xex`,
`$flash_deviceselector.xex`, `$flash_gamerprofile.xex`, `$flash_createprofile.xex` and the
`$flash_*.xtt/.xttp` fonts beside dash.xex.

Selected inits (UI thread up, skin and font loaded, then idle; the dashboard boots normally):

    --b360_xam_lle=true --b360_xam_lle_calls=816e6618!,8168b920!,816fed30!,816ff008!,81699df0:816fee80!,816ba650!,816c9ea0!,816a17b8!,816a95a0!,8167ed90!,816c0698!,816a45f8!,816db788!,816f44d0!,81696808!,81696280!,81710d18!,81778f68!,816bb468!,816e0400:815f4c04:815f4c18!,816cebd8!

Full DllMain (returns 1 in ~80 ms; quiet with the two patches; the UI task doesn't run yet - a
worker is left waiting after the file task, see next steps):

    --b360_xam_lle_calls=81696af0:h:1:0! --b360_xam_lle_patches=816964a8=ret:0,816ad76c=48000178

(816964A8: the DVD tray task returns at once; 816AD76C: no disc drive, as STATUS_NO_SUCH_DEVICE.)

### The system layer (from xam 17559, 0x81842B08)

The block xam passes to `VdSetSystemCommandBuffer`: +0x00 its command buffer (physical), +0x04
its length in dwords, +0x08 its surface - a Direct3D texture: base (virtual, from the fetch
constant), +0x0C format (6 = 8_8_8_8), +0x10 a parameter, +0x14/+0x18 width/height (852x480 at
720p), +0x1C a flag and a 0x38-byte block, +0x90 a flag and another 0x38-byte block. On the
console the display hardware lays the surface over the title's picture.

App system init `0x816BDE90(1)` (before the UI thread `0x816CEBD8`) loads hud.xex (app 0xFE); with
hud's imports on Xenia's xam it fails at `XamRegisterSysApp` (E_OUTOFMEMORY) - hence the import
routing above. With it in place, `XamShowSigninUIp` (0x816C19C8) loads signin.xex and xam starts
handing over frames (surface 0xFFA50000, 852x480, ~2900-3500 dwords of commands).

### First window (cloud copy, 38460f2)

With the selected inits, `816bde90:1`, `816cebd8`, then `816c19c8:1:0:0` (XamShowSigninUIp), the
console's own Sign In opens over the dashboard: "Sign In", Create Profile, Download Profile,
A Select / B Back and xam's clock, drawn by signin.xex through the real xam and laid over the
frame by the overlay drawer (run with `--gpu=vulkan`). The surface is tiled, premultiplied, alpha
in the fourth byte. `0x816BDE90` still returns 8007000E - from app 1 (`0x816BD270(1, ...)`), not
hud.xex, which now loads once and stays.

Missing: the profiles (real xam looks for STFS profile packages on the hard drive; Xenia keeps
profiles its own way) and controller input to xam (it reads the controllers through the kernel).

## Working (cloud copy, 8 Dec - builds 2c8dd9c ... cde86d8)

One switch: `--b360_console_windows=true` turns on `b360_xam_lle`, `b360_xam_lle_forward`, the
tested start-up calls (below) and the patch `816b7fb0=ret:0`. Put the console's system apps beside
dash.xex as `$flash_<name>.xex` (hud, huduiskin, signin, vk, deviceselector, createprofile,
gamerprofile) with the `$flash_*.xtt/.xttp` fonts.

    816e6618!,8168b920!,816fed30!,816ff008!,81699df0:816fee80!,816ba650!,816c9ea0!,816a17b8!,
    816a95a0!,8167ed90!,816c0698!,816a45f8!,816db788!,816f44d0!,81696808!,81696280!,81710d18!,
    81778f68!,816bb468!,816bde90:1!,816e0400:815f4c04:815f4c18!,816cebd8!,~3000

The console's own windows, each opened through the real xam.xex and drawn by its own app:

- Sign In (signin.xex): lists Xenia's profiles ("DasTweaker - HDD"), A signs the profile in
  (XamUserLogonEx stays on Xenia's xam, so the title sees it).
- The Guide (hud.xex): the Guide button calls xam's own `XamShowGuideUI`; blades with LB/RB,
  items with the D-pad.
- The keyboard (vk.xex), message boxes, Create/Download Profile (createprofile.xex), the gamer
  profile (gamerprofile.xex). The device selector picks the only device without a window, as the
  console does.
- The title's own requests (XamShowSigninUI, XamShowKeyboardUI, XamShowMessageBoxUI...) go
  straight to these (`b360_xam_lle_forward`; checked in the dashboard's import thunks).

What it took (each was a Xenia gap the real xam ran into):

1. 0x80000000 and 0x90000000 shared one backing - vk.xex (0x917D0000) overwrote xam's code
   (0x817D0000). With xam LLE the 4 KB xex range has its own memory (`b360_separate_xex4k`).
2. A guest timer first used without KeInitializeTimerEx wasn't tied to its structure: every later
   wait on xam's task timer failed at once and its periodic-task thread spun. Timers in module
   data are now bound (`b360_bind_guest_timers`; pool timers aren't - xam's network timer's DPC
   stalled the GPU).
3. `DrvGetContentStorageNotification` was missing: xam's device task read an empty answer as an
   arrival with no path and crashed. It now reports the hard drive once
   (`\Device\Harddisk0\Partition1`, type 2), then "no more entries" (`b360_storage_arrival`).
4. `ObInsertObject` was missing: every object xam made itself (its notification listeners) had
   handle 0, so Sign In never heard XN_SYS_STORAGEDEVICESCHANGED and never looked for profiles.
   It now gives them a handle; Ob(De)ReferenceObject leave them alone.
5. xam code run outside one of its tasks asks "should this task stop?" (0x816B7FB0, a TLS read)
   - patched to answer no.

Testing tools: `--b360_test_input=ms:BUTTON,...` (scripted presses for player 1),
`--b360_xam_lle_later` (calls after start, with `w=text`, `b=size`, `a=one|two` and 64-bit
arguments), `--b360_xam_lle_hooks=app@address` (log entries to system-app or xam routines),
`--b360_dump_threads=ms` (every guest thread's stack), `--b360_log_xam_waits`.

Still missing: profile data inside xam's windows (gamerpics, the gamer profile's numbers - xam
reads them from STFS profile packages, Xenia keeps profiles as folders); the backdrop is still
opaque black from xam, drawn at 60% (`b360_xam_overlay_backdrop`); `0x816BDE90` returns
8007000E because app 1 (xlivebase, Xbox Live) doesn't start - left that way on purpose.

## Next steps

1. Full DllMain: find what the worker that ran the file task (secexp.xex, xstudio.xex,
   `\Device\Harddisk0\SystemExtPartition`) waits for, so task 0x81696558 (UI thread, HUD) runs.
2. The HUD app (0xFE): where hud.xex is loaded/registered (XamRegisterSysApp), so
   `XamShowSigninUIp` reaches it and signin.xex loads.
3. The system layer: real `VdGetSystemCommandBuffer`/`VdSetSystemCommandBuffer`; in `VdSwap`
   an INDIRECT_BUFFER to xam's commands and xam's surface composited over the frame (passed with
   PM4_XE_SWAP to the command processor's IssueSwap; D3D12 and Vulkan).
4. Route the dashboard's `XamShowSigninUIp`/`XamShowKeyboardUI`/... (HLE) to the real ones when
   `--b360_xam_lle` is on, instead of Basically360's windows.
