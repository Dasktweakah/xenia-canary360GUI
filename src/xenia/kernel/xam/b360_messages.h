/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own Messages and Friends pages, given the     *
 * dashboard's messages and friends.                                         *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_MESSAGES_H_
#define XENIA_KERNEL_XAM_B360_MESSAGES_H_

#include <cstdint>
#include <optional>

#include "xenia/xbox.h"

namespace xe {
namespace kernel {

class UserModule;

namespace xam {
namespace b360msg {

// Whether an XLiveBase (0xFC) message a system app (the Guide, its Friends
// app) sends to its own xam is one Xenia answers (b360_local_live): the logon
// state, friends and presence, and messages. xam's own code would ask Xbox
// LIVE for them.
bool AnswersSystemApps(uint32_t message);

// The same for xam.xex's own gamer card: the friends list and presence.
bool AnswersGamerCard(uint32_t message);

// XMsgInProcessCall messages about the inbox (0x58024 enumerate, 0x58026-28
// writing one, 0x5802A-2E reading, marking and deleting one...): their result,
// or nothing for any other message. block: the marshalled arguments
// (LogMarshalledArguments in xlivebase_app.cc has the layout).
std::optional<X_HRESULT> Call(uint32_t message, uint32_t buffer_ptr,
                              uint32_t block);

// XMsgStartIORequest messages (sending a message, adding, removing and
// answering friends): their result, or nothing for any other message. buffer:
// the 0x28-byte request, whose first word is the packed call.
std::optional<uint32_t> StartRequest(uint32_t message, uint32_t buffer_ptr,
                                     uint32_t buffer_length,
                                     uint32_t overlapped_ptr);

// The Guide's Friends app takes a gamertag for Add Friend and new messages:
// letters and digits, a letter first. The friends are Discord's here, whose
// names can have a digit first, '_' and '.', so it takes those too.
void PatchGuideFriends(UserModule* module);

}  // namespace b360msg
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_MESSAGES_H_
