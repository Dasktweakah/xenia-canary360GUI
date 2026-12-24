/**
 ******************************************************************************
 * Basically360: Xbox LIVE title storage for the old (Blades) dashboards.     *
 ******************************************************************************
 * Blades 6683-6770 carry their own copy of the XDK's Xbox LIVE client. Its   *
 * XStorageEnumerate / XStorageDownloadToMemory calls reach XLiveBase as an   *
 * I/O request 0x50000 + service index (0x5000A on 6770) holding a block      *
 * with the call already packed. The dashboard downloads livepack.xex (the    *
 * code behind its Xbox LIVE and Marketplace blades) and mediasite.xzp that   *
 * way. Here those calls are answered from files in the pretend web host's    *
 * folder: //title/t:<title id>/<name> is                                     *
 * <web root>\storage\title\<title id>\<name>.                                *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_TITLE_STORAGE_H_
#define XENIA_KERNEL_XAM_B360_TITLE_STORAGE_H_

#include <cstdint>
#include <optional>

namespace xe {
namespace kernel {
namespace xam {
namespace b360storage {

// An XLiveBase I/O request (message 0x5xxxx, a 0x28-byte request whose first
// word is the packed call's block). Returns its HRESULT when it was a title
// storage call this answers, or nothing to let XLiveBase go on as before.
std::optional<uint32_t> HandleRequest(uint32_t message, uint32_t buffer_ptr,
                                      uint32_t buffer_length);

}  // namespace b360storage
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_TITLE_STORAGE_H_
