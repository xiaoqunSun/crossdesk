/*
 * CH9329 UART-to-HID protocol framing, keycode mapping, and state machines.
 * Pure C++17 header with no Win32 I/O calls so it can be unit-tested cleanly.
 */

#ifndef _CH9329_HID_PROTOCOL_H_
#define _CH9329_HID_PROTOCOL_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include <remote_action.h>

namespace crossdesk::ch9329 {

inline constexpr uint8_t kFrameHeader0 = 0x57;
inline constexpr uint8_t kFrameHeader1 = 0xAB;
inline constexpr uint8_t kDefaultAddr = 0x00;

inline constexpr uint8_t kCmdGetInfo = 0x01;
inline constexpr uint8_t kCmdSendKbGeneralData = 0x02;
inline constexpr uint8_t kCmdSendMsAbsData = 0x04;
inline constexpr uint8_t kCmdSendMsRelData = 0x05;
inline constexpr uint8_t kCmdGetParaCfg = 0x08;
inline constexpr uint8_t kCmdSetParaCfg = 0x09;
inline constexpr uint8_t kCmdReset = 0x0F;

inline constexpr uint8_t kReplyGetInfo = 0x81;
inline constexpr uint8_t kReplyGetParaCfg = 0x88;

inline constexpr uint8_t kModLeftCtrl = 0x01;
inline constexpr uint8_t kModLeftShift = 0x02;
inline constexpr uint8_t kModLeftAlt = 0x04;
inline constexpr uint8_t kModLeftGui = 0x08;
inline constexpr uint8_t kModRightCtrl = 0x10;
inline constexpr uint8_t kModRightShift = 0x20;
inline constexpr uint8_t kModRightAlt = 0x40;
inline constexpr uint8_t kModRightGui = 0x80;

inline constexpr uint8_t kMouseLeftBit = 0x01;
inline constexpr uint8_t kMouseRightBit = 0x02;
inline constexpr uint8_t kMouseMiddleBit = 0x04;

inline constexpr uint8_t Checksum(const uint8_t* data, std::size_t length) {
  uint32_t sum = 0;
  for (std::size_t i = 0; i < length; ++i) {
    sum += data[i];
  }
  return static_cast<uint8_t>(sum & 0xFFu);
}

inline constexpr std::array<uint8_t, 6> BuildGetInfoFrame() {
  return {kFrameHeader0, kFrameHeader1, kDefaultAddr, kCmdGetInfo, 0x00, 0x03};
}

inline bool IsValidGetInfoReply(const uint8_t* data, std::size_t length) {
  if (!data || length < 14) return false;
  if (data[0] != kFrameHeader0 || data[1] != kFrameHeader1 ||
      data[3] != kReplyGetInfo || data[4] != 0x08) {
    return false;
  }
  return Checksum(data, 13) == data[13];
}

inline std::array<uint8_t, 14> BuildKeyboardFrame(
    uint8_t modifiers, const std::array<uint8_t, 6>& keys) {
  std::array<uint8_t, 14> frame{};
  frame[0] = kFrameHeader0;
  frame[1] = kFrameHeader1;
  frame[2] = kDefaultAddr;
  frame[3] = kCmdSendKbGeneralData;
  frame[4] = 0x08;
  frame[5] = modifiers;
  frame[6] = 0x00;
  for (std::size_t i = 0; i < 6; ++i) {
    frame[7 + i] = keys[i];
  }
  frame[13] = Checksum(frame.data(), 13);
  return frame;
}

inline uint16_t NormalizeAbsCoord(int value, int origin, int size) {
  if (size <= 1) return 0;
  const int64_t pixel =
      std::clamp<int64_t>(static_cast<int64_t>(value) - origin, 0, size - 1);
  const int64_t scaled = (pixel * 4095 + (size - 1) / 2) / (size - 1);
  return static_cast<uint16_t>(std::clamp<int64_t>(scaled, 0, 4095));
}

inline std::array<uint8_t, 13> BuildAbsoluteMouseFrame(uint8_t buttons,
                                                       uint16_t abs_x,
                                                       uint16_t abs_y,
                                                       int8_t wheel = 0) {
  const uint16_t x = (std::min<uint16_t>)(abs_x, 4095);
  const uint16_t y = (std::min<uint16_t>)(abs_y, 4095);
  std::array<uint8_t, 13> frame{};
  frame[0] = kFrameHeader0;
  frame[1] = kFrameHeader1;
  frame[2] = kDefaultAddr;
  frame[3] = kCmdSendMsAbsData;
  frame[4] = 0x07;
  frame[5] = 0x02;
  frame[6] = buttons & 0x07u;
  frame[7] = static_cast<uint8_t>(x & 0xFFu);
  frame[8] = static_cast<uint8_t>((x >> 8) & 0xFFu);
  frame[9] = static_cast<uint8_t>(y & 0xFFu);
  frame[10] = static_cast<uint8_t>((y >> 8) & 0xFFu);
  frame[11] = static_cast<uint8_t>(wheel);
  frame[12] = Checksum(frame.data(), 12);
  return frame;
}

inline uint8_t ClampSignedDeltaByte(int value) {
  const int clamped = std::clamp(value, -127, 127);
  return static_cast<uint8_t>(static_cast<int8_t>(clamped));
}

inline std::array<uint8_t, 11> BuildRelativeMouseFrame(uint8_t buttons, int dx,
                                                       int dy, int wheel = 0) {
  std::array<uint8_t, 11> frame{};
  frame[0] = kFrameHeader0;
  frame[1] = kFrameHeader1;
  frame[2] = kDefaultAddr;
  frame[3] = kCmdSendMsRelData;
  frame[4] = 0x05;
  frame[5] = 0x01;
  frame[6] = buttons & 0x07u;
  frame[7] = ClampSignedDeltaByte(dx);
  frame[8] = ClampSignedDeltaByte(dy);
  frame[9] = ClampSignedDeltaByte(wheel);
  frame[10] = Checksum(frame.data(), 10);
  return frame;
}

struct HidKey {
  uint8_t modifier_bit = 0;  // Non-zero for Ctrl/Shift/Alt/Win modifiers.
  uint8_t usage = 0;         // USB HID Usage Page 0x07 code for normal keys.

  bool Valid() const { return modifier_bit != 0 || usage != 0; }
};

// Map PS/2 Set-1 scan code (+ E0 extended flag) to USB HID Usage ID.
inline HidKey MapScanCodeToHid(uint32_t scan_code, bool extended) {
  const uint8_t sc = static_cast<uint8_t>(scan_code & 0xFFu);
  if (sc == 0) return {};

  if (extended) {
    switch (sc) {
      case 0x1C: return {0, 0x58};  // Keypad Enter
      case 0x1D: return {kModRightCtrl, 0};
      case 0x35: return {0, 0x54};  // Keypad /
      case 0x37: return {0, 0x46};  // Print Screen
      case 0x38: return {kModRightAlt, 0};
      case 0x47: return {0, 0x4A};  // Home
      case 0x48: return {0, 0x52};  // Up Arrow
      case 0x49: return {0, 0x4B};  // Page Up
      case 0x4B: return {0, 0x50};  // Left Arrow
      case 0x4D: return {0, 0x4F};  // Right Arrow
      case 0x4F: return {0, 0x4D};  // End
      case 0x50: return {0, 0x51};  // Down Arrow
      case 0x51: return {0, 0x4E};  // Page Down
      case 0x52: return {0, 0x49};  // Insert
      case 0x53: return {0, 0x4C};  // Delete
      case 0x5B: return {kModLeftGui, 0};
      case 0x5C: return {kModRightGui, 0};
      case 0x5D: return {0, 0x65};  // Application / Menu
      default: return {};
    }
  }

  switch (sc) {
    case 0x01: return {0, 0x29};  // Escape
    case 0x02: return {0, 0x1E};  // 1
    case 0x03: return {0, 0x1F};  // 2
    case 0x04: return {0, 0x20};  // 3
    case 0x05: return {0, 0x21};  // 4
    case 0x06: return {0, 0x22};  // 5
    case 0x07: return {0, 0x23};  // 6
    case 0x08: return {0, 0x24};  // 7
    case 0x09: return {0, 0x25};  // 8
    case 0x0A: return {0, 0x26};  // 9
    case 0x0B: return {0, 0x27};  // 0
    case 0x0C: return {0, 0x2D};  // -
    case 0x0D: return {0, 0x2E};  // =
    case 0x0E: return {0, 0x2A};  // Backspace
    case 0x0F: return {0, 0x2B};  // Tab
    case 0x10: return {0, 0x14};  // Q
    case 0x11: return {0, 0x1A};  // W
    case 0x12: return {0, 0x08};  // E
    case 0x13: return {0, 0x15};  // R
    case 0x14: return {0, 0x17};  // T
    case 0x15: return {0, 0x1C};  // Y
    case 0x16: return {0, 0x18};  // U
    case 0x17: return {0, 0x0C};  // I
    case 0x18: return {0, 0x12};  // O
    case 0x19: return {0, 0x13};  // P
    case 0x1A: return {0, 0x2F};  // [
    case 0x1B: return {0, 0x30};  // ]
    case 0x1C: return {0, 0x28};  // Enter
    case 0x1D: return {kModLeftCtrl, 0};
    case 0x1E: return {0, 0x04};  // A
    case 0x1F: return {0, 0x16};  // S
    case 0x20: return {0, 0x07};  // D
    case 0x21: return {0, 0x09};  // F
    case 0x22: return {0, 0x0A};  // G
    case 0x23: return {0, 0x0B};  // H
    case 0x24: return {0, 0x0D};  // J
    case 0x25: return {0, 0x0E};  // K
    case 0x26: return {0, 0x0F};  // L
    case 0x27: return {0, 0x33};  // ;
    case 0x28: return {0, 0x34};  // '
    case 0x29: return {0, 0x35};  // `
    case 0x2A: return {kModLeftShift, 0};
    case 0x2B: return {0, 0x31};  // Backslash
    case 0x2C: return {0, 0x1D};  // Z
    case 0x2D: return {0, 0x1B};  // X
    case 0x2E: return {0, 0x06};  // C
    case 0x2F: return {0, 0x19};  // V
    case 0x30: return {0, 0x05};  // B
    case 0x31: return {0, 0x11};  // N
    case 0x32: return {0, 0x10};  // M
    case 0x33: return {0, 0x36};  // ,
    case 0x34: return {0, 0x37};  // .
    case 0x35: return {0, 0x38};  // /
    case 0x36: return {kModRightShift, 0};
    case 0x37: return {0, 0x55};  // Keypad *
    case 0x38: return {kModLeftAlt, 0};
    case 0x39: return {0, 0x2C};  // Space
    case 0x3A: return {0, 0x39};  // Caps Lock
    case 0x3B: return {0, 0x3A};  // F1
    case 0x3C: return {0, 0x3B};  // F2
    case 0x3D: return {0, 0x3C};  // F3
    case 0x3E: return {0, 0x3D};  // F4
    case 0x3F: return {0, 0x3E};  // F5
    case 0x40: return {0, 0x3F};  // F6
    case 0x41: return {0, 0x40};  // F7
    case 0x42: return {0, 0x41};  // F8
    case 0x43: return {0, 0x42};  // F9
    case 0x44: return {0, 0x43};  // F10
    case 0x45: return {0, 0x53};  // Num Lock
    case 0x46: return {0, 0x47};  // Scroll Lock
    case 0x47: return {0, 0x5F};  // Keypad 7 / Home
    case 0x48: return {0, 0x60};  // Keypad 8 / Up
    case 0x49: return {0, 0x61};  // Keypad 9 / PgUp
    case 0x4A: return {0, 0x56};  // Keypad -
    case 0x4B: return {0, 0x5C};  // Keypad 4 / Left
    case 0x4C: return {0, 0x5D};  // Keypad 5
    case 0x4D: return {0, 0x5E};  // Keypad 6 / Right
    case 0x4E: return {0, 0x57};  // Keypad +
    case 0x4F: return {0, 0x59};  // Keypad 1 / End
    case 0x50: return {0, 0x5A};  // Keypad 2 / Down
    case 0x51: return {0, 0x5B};  // Keypad 3 / PgDn
    case 0x52: return {0, 0x62};  // Keypad 0 / Ins
    case 0x53: return {0, 0x63};  // Keypad . / Del
    case 0x56: return {0, 0x64};  // Non-US \ and |
    case 0x57: return {0, 0x44};  // F11
    case 0x58: return {0, 0x45};  // F12
    case 0x64: return {0, 0x68};  // F13
    case 0x65: return {0, 0x69};  // F14
    case 0x66: return {0, 0x6A};  // F15
    case 0x67: return {0, 0x6B};  // F16
    case 0x68: return {0, 0x6C};  // F17
    case 0x69: return {0, 0x6D};  // F18
    case 0x6A: return {0, 0x6E};  // F19
    case 0x6B: return {0, 0x6F};  // F20
    case 0x6C: return {0, 0x70};  // F21
    case 0x6D: return {0, 0x71};  // F22
    case 0x6E: return {0, 0x72};  // F23
    case 0x76: return {0, 0x73};  // F24
    default: return {};
  }
}

// Map Windows Virtual-Key (VK_*) + scan metadata to USB HID Usage ID.
inline HidKey MapWindowsKeyToHid(int vk, uint32_t scan_code, bool extended) {
  // Side-specific modifiers take precedence over scan code ambiguities.
  switch (vk) {
    case 0xA2: return {kModLeftCtrl, 0};   // VK_LCONTROL
    case 0xA3: return {kModRightCtrl, 0};  // VK_RCONTROL
    case 0xA0: return {kModLeftShift, 0};  // VK_LSHIFT
    case 0xA1: return {kModRightShift, 0}; // VK_RSHIFT
    case 0xA4: return {kModLeftAlt, 0};    // VK_LMENU
    case 0xA5: return {kModRightAlt, 0};   // VK_RMENU
    case 0x5B: return {kModLeftGui, 0};    // VK_LWIN
    case 0x5C: return {kModRightGui, 0};   // VK_RWIN
    case 0x11: return {extended ? kModRightCtrl : kModLeftCtrl, 0};   // VK_CONTROL
    case 0x10: return {(scan_code & 0xFFu) == 0x36 ? kModRightShift : kModLeftShift, 0}; // VK_SHIFT
    case 0x12: return {extended ? kModRightAlt : kModLeftAlt, 0};     // VK_MENU
    case 0x13: return {0, 0x48};           // VK_PAUSE
    case 0x90: return {0, 0x53};           // VK_NUMLOCK
    case 0x2C: return {0, 0x46};           // VK_SNAPSHOT (PrintScreen)
    case 0x91: return {0, 0x47};           // VK_SCROLL
    default: break;
  }

  // Prefer explicit physical scan code when provided.
  if (scan_code != 0) {
    const HidKey from_scan = MapScanCodeToHid(scan_code, extended);
    if (from_scan.Valid()) return from_scan;
  }

  // Fallback to VK mapping (e.g., logical events with scan_code == 0).
  if (vk >= 'A' && vk <= 'Z') {
    return {0, static_cast<uint8_t>(0x04 + (vk - 'A'))};
  }
  if (vk >= '1' && vk <= '9') {
    return {0, static_cast<uint8_t>(0x1E + (vk - '1'))};
  }
  if (vk == '0') return {0, 0x27};
  if (vk >= 0x70 && vk <= 0x7B) {  // VK_F1..VK_F12
    return {0, static_cast<uint8_t>(0x3A + (vk - 0x70))};
  }
  if (vk >= 0x7C && vk <= 0x87) {  // VK_F13..VK_F24
    return {0, static_cast<uint8_t>(0x68 + (vk - 0x7C))};
  }
  if (vk >= 0x61 && vk <= 0x69) {  // VK_NUMPAD1..VK_NUMPAD9
    return {0, static_cast<uint8_t>(0x59 + (vk - 0x61))};
  }

  switch (vk) {
    case 0x08: return {0, 0x2A};  // VK_BACK
    case 0x09: return {0, 0x2B};  // VK_TAB
    case 0x0D: return {0, static_cast<uint8_t>(extended ? 0x58 : 0x28)};  // VK_RETURN / KP Enter
    case 0x14: return {0, 0x39};  // VK_CAPITAL
    case 0x1B: return {0, 0x29};  // VK_ESCAPE
    case 0x20: return {0, 0x2C};  // VK_SPACE
    case 0x21: return {0, 0x4B};  // VK_PRIOR (Page Up)
    case 0x22: return {0, 0x4E};  // VK_NEXT (Page Down)
    case 0x23: return {0, 0x4D};  // VK_END
    case 0x24: return {0, 0x4A};  // VK_HOME
    case 0x25: return {0, 0x50};  // VK_LEFT
    case 0x26: return {0, 0x52};  // VK_UP
    case 0x27: return {0, 0x4F};  // VK_RIGHT
    case 0x28: return {0, 0x51};  // VK_DOWN
    case 0x2D: return {0, 0x49};  // VK_INSERT
    case 0x2E: return {0, 0x4C};  // VK_DELETE
    case 0x5D: return {0, 0x65};  // VK_APPS
    case 0x60: return {0, 0x62};  // VK_NUMPAD0
    case 0x6A: return {0, 0x55};  // VK_MULTIPLY
    case 0x6B: return {0, 0x57};  // VK_ADD
    case 0x6D: return {0, 0x56};  // VK_SUBTRACT
    case 0x6E: return {0, 0x63};  // VK_DECIMAL
    case 0x6F: return {0, 0x54};  // VK_DIVIDE
    case 0xBA: return {0, 0x33};  // VK_OEM_1 (;:)
    case 0xBB: return {0, 0x2E};  // VK_OEM_PLUS (=+)
    case 0xBC: return {0, 0x36};  // VK_OEM_COMMA (,<)
    case 0xBD: return {0, 0x2D};  // VK_OEM_MINUS (-_)
    case 0xBE: return {0, 0x37};  // VK_OEM_PERIOD (.>)
    case 0xBF: return {0, 0x38};  // VK_OEM_2 (/?)
    case 0xC0: return {0, 0x35};  // VK_OEM_3 (`~)
    case 0xDB: return {0, 0x2F};  // VK_OEM_4 ([{)
    case 0xDC: return {0, 0x31};  // VK_OEM_5 (\|)
    case 0xDD: return {0, 0x30};  // VK_OEM_6 (]})
    case 0xDE: return {0, 0x34};  // VK_OEM_7 ('")
    case 0xE2: return {0, 0x64};  // VK_OEM_102 (ISO \)
    default: return {};
  }
}

struct AsciiHidStroke {
  uint8_t modifiers = 0;
  uint8_t usage = 0;
};

inline std::optional<AsciiHidStroke> MapAsciiCharToHid(char ch) {
  if (ch >= 'a' && ch <= 'z') {
    return AsciiHidStroke{0, static_cast<uint8_t>(0x04 + (ch - 'a'))};
  }
  if (ch >= 'A' && ch <= 'Z') {
    return AsciiHidStroke{kModLeftShift, static_cast<uint8_t>(0x04 + (ch - 'A'))};
  }
  if (ch >= '1' && ch <= '9') {
    return AsciiHidStroke{0, static_cast<uint8_t>(0x1E + (ch - '1'))};
  }
  switch (ch) {
    case '0': return AsciiHidStroke{0, 0x27};
    case '\r':
    case '\n': return AsciiHidStroke{0, 0x28};
    case '\t': return AsciiHidStroke{0, 0x2B};
    case ' ': return AsciiHidStroke{0, 0x2C};
    case '-': return AsciiHidStroke{0, 0x2D};
    case '=': return AsciiHidStroke{0, 0x2E};
    case '[': return AsciiHidStroke{0, 0x2F};
    case ']': return AsciiHidStroke{0, 0x30};
    case '\\': return AsciiHidStroke{0, 0x31};
    case ';': return AsciiHidStroke{0, 0x33};
    case '\'': return AsciiHidStroke{0, 0x34};
    case '`': return AsciiHidStroke{0, 0x35};
    case ',': return AsciiHidStroke{0, 0x36};
    case '.': return AsciiHidStroke{0, 0x37};
    case '/': return AsciiHidStroke{0, 0x38};
    case '!': return AsciiHidStroke{kModLeftShift, 0x1E};
    case '@': return AsciiHidStroke{kModLeftShift, 0x1F};
    case '#': return AsciiHidStroke{kModLeftShift, 0x20};
    case '$': return AsciiHidStroke{kModLeftShift, 0x21};
    case '%': return AsciiHidStroke{kModLeftShift, 0x22};
    case '^': return AsciiHidStroke{kModLeftShift, 0x23};
    case '&': return AsciiHidStroke{kModLeftShift, 0x24};
    case '*': return AsciiHidStroke{kModLeftShift, 0x25};
    case '(': return AsciiHidStroke{kModLeftShift, 0x26};
    case ')': return AsciiHidStroke{kModLeftShift, 0x27};
    case '_': return AsciiHidStroke{kModLeftShift, 0x2D};
    case '+': return AsciiHidStroke{kModLeftShift, 0x2E};
    case '{': return AsciiHidStroke{kModLeftShift, 0x2F};
    case '}': return AsciiHidStroke{kModLeftShift, 0x30};
    case '|': return AsciiHidStroke{kModLeftShift, 0x31};
    case ':': return AsciiHidStroke{kModLeftShift, 0x33};
    case '"': return AsciiHidStroke{kModLeftShift, 0x34};
    case '~': return AsciiHidStroke{kModLeftShift, 0x35};
    case '<': return AsciiHidStroke{kModLeftShift, 0x36};
    case '>': return AsciiHidStroke{kModLeftShift, 0x37};
    case '?': return AsciiHidStroke{kModLeftShift, 0x38};
    default: return std::nullopt;
  }
}

inline bool IsPureTypableAscii(std::string_view text) {
  if (text.empty()) return false;
  for (unsigned char c : text) {
    if (!MapAsciiCharToHid(static_cast<char>(c)).has_value()) {
      return false;
    }
  }
  return true;
}

inline uint8_t MouseFlagToHidButtonBit(MouseFlag flag) {
  switch (flag) {
    case MouseFlag::left_down:
    case MouseFlag::left_up:
      return kMouseLeftBit;
    case MouseFlag::right_down:
    case MouseFlag::right_up:
      return kMouseRightBit;
    case MouseFlag::middle_down:
    case MouseFlag::middle_up:
      return kMouseMiddleBit;
    default:
      return 0;
  }
}

// Convert CrossDesk MouseButtonIndex mask (bits 0..4) to CH9329 button bits (0..2).
inline uint8_t MouseButtonMaskToHidBits(unsigned mask) {
  uint8_t bits = 0;
  if (mask & (1u << 0)) bits |= kMouseLeftBit;
  if (mask & (1u << 1)) bits |= kMouseRightBit;
  if (mask & (1u << 2)) bits |= kMouseMiddleBit;
  return bits;
}

class KeyboardReportState {
 public:
  void Apply(HidKey key, bool is_down) {
    if (key.modifier_bit != 0) {
      if (is_down) {
        modifiers_ |= key.modifier_bit;
      } else {
        modifiers_ &= static_cast<uint8_t>(~key.modifier_bit);
      }
      return;
    }
    if (key.usage == 0) return;

    if (is_down) {
      for (uint8_t existing : keys_) {
        if (existing == key.usage) return;
      }
      for (uint8_t& slot : keys_) {
        if (slot == 0) {
          slot = key.usage;
          return;
        }
      }
      // 6-key rollover saturated: shift out the oldest held key.
      for (std::size_t i = 0; i + 1 < keys_.size(); ++i) {
        keys_[i] = keys_[i + 1];
      }
      keys_.back() = key.usage;
    } else {
      for (uint8_t& slot : keys_) {
        if (slot == key.usage) {
          slot = 0;
        }
      }
    }
  }

  void Reset() {
    modifiers_ = 0;
    keys_.fill(0);
  }

  uint8_t modifiers() const { return modifiers_; }
  const std::array<uint8_t, 6>& keys() const { return keys_; }

  std::array<uint8_t, 14> BuildFrame() const {
    return BuildKeyboardFrame(modifiers_, keys_);
  }

 private:
  uint8_t modifiers_ = 0;
  std::array<uint8_t, 6> keys_{};
};

}  // namespace crossdesk::ch9329

#endif
