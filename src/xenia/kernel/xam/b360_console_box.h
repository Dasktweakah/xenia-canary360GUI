/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own message boxes, shown by Xenia.             *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_CONSOLE_BOX_H_
#define XENIA_KERNEL_XAM_B360_CONSOLE_BOX_H_

#include <cstdint>
#include <string>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// A message box of the real xam.xex's, over whatever is on the screen. It's
// made, waited for and taken down on a thread of Xenia's own (XamLleRunAsync),
// so the dashboard goes on behind it.
class ConsoleBox {
 public:
  ConsoleBox(const std::string& title, const std::string& text,
             const std::vector<std::string>& buttons);
  ~ConsoleBox();
  ConsoleBox(const ConsoleBox&) = delete;
  ConsoleBox& operator=(const ConsoleBox&) = delete;

  // Whether the real xam.xex is there to show one.
  static bool Available();
  // Whether it came up.
  bool open() const { return open_; }
  // Waits for a button: its number, or -1 (B).
  int Wait();

 private:
  bool Done() const;

  uint32_t block_ = 0;
  bool open_ = false;
};

// A message box with only OK, on a thread of its own. One at a time: nothing
// happens while another one is up.
void ShowNote(const std::string& title, const std::string& text);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_CONSOLE_BOX_H_
