/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the real xam.xex's resources (shrdres, gamercrd, xam, skin, *
 * ...) from the user's own copy, read at run time, so a title asking for    *
 * xam's sections (the 360's dashboard's loading ring, gamer card frames,    *
 * default pictures) gets the console's own files.                           *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_XAMRES_H_
#define XENIA_KERNEL_XAM_B360_XAMRES_H_

#include <cstdint>
#include <string_view>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// One of xam.xex's resource sections, copied into guest memory the first time
// it's asked for. False if there's no xam.xex to read (--b360_xam_xex, or
// xam.xex beside the running title's own xex) or it has no such section.
bool XamSection(std::string_view name, uint32_t* data_ptr, uint32_t* size);

// One file in one of those sections (an XUIZ package: "shrdres",
// "loadingRing.png"), in guest memory - a pointer into the section's copy.
bool XamFile(std::string_view section, std::string_view name,
             uint32_t* data_ptr, uint32_t* size);

// Bytes of xam.xex's own image (its data, not a resource section) at a
// virtual address of xam's (xam loads at 0x815F0000). False if there's no
// xam.xex or they aren't all in its image.
bool XamImageBytes(uint32_t address, uint32_t size, std::vector<uint8_t>* out);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_XAMRES_H_
