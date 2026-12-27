/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360 bridge: the console's own screens (message boxes, the        *
 * achievements list) shown by the Basically360 dashboard when it's running. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_BRIDGE_H_
#define XENIA_KERNEL_XAM_B360_BRIDGE_H_

#include <cstdint>
#include <string>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// Whether the Basically360 dashboard is running and listening (its pipe,
// \\.\pipe\Basically360-guide, is there).
bool Available();

// Sends one request (fields joined by tabs) and waits for the dashboard's
// answer - as long as the screen it shows is up. False if the dashboard isn't
// there or the pipe broke: the caller falls back to Xenia's own screen or a
// default answer.
bool Ask(const std::vector<std::string>& fields, std::string* reply);

// One of the dashboard's friends (its Discord friends and the people on
// Basically360), as the 360 dashboard's friends list shows them.
struct Friend {
  uint64_t xuid = 0;
  std::string gamertag;
  uint32_t state = 0;  // XONLINE_FRIENDSTATE flags
  uint32_t title_id = 0;
  std::string presence;  // UTF-8
};

// The dashboard's friends list (FRIENDLIST, answered at once); empty if the
// dashboard isn't running or has no friends to give.
std::vector<Friend> Friends();

// The name of a game one of those friends plays, as their line has it
// ("Playing <name>"); empty if none does. Kept from the last Friends().
std::string FriendGameName(uint32_t title_id);

// A friend's picture (their Discord one) by the XUID their line has: a square
// PNG, `size` pixels a side. Empty if there's none, or the dashboard isn't
// running or is too old to know the request (FRIENDPICTURE).
std::vector<uint8_t> FriendPicture(uint64_t xuid, uint32_t size);

// One message in the dashboard's inbox (its Discord direct messages, and the
// friend requests waiting for an answer), as the console's Messages page
// lists it.
struct Message {
  uint32_t id = 0;  // the dashboard's own number for it, the same every time
  uint64_t xuid = 0;
  std::string gamertag;
  uint32_t type = 0;  // XMESSAGE_TYPE: 2 friend request, 8 personal message
  bool read = false;
  uint64_t time = 0;    // when it was sent, in seconds since 1970 (UTC)
  std::string text;     // UTF-8
  std::string subject;  // UTF-8; empty: the start of the text
};

// The dashboard's inbox (MESSAGELIST, answered at once), newest first; empty
// if the dashboard isn't running or has nothing.
std::vector<Message> Messages();

// Whether the dashboard's Guide is up over the game (the dashboard sets the
// named event Basically360-guide-open while it is). The game keeps running
// behind it, as on the console, but doesn't get the controller meanwhile.
bool GuideOpen();

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_BRIDGE_H_
