/*
 * Windows CH9329 USB-to-HID keyboard & mouse backend.
 * Opens the serial port exclusively while remote control sessions are active
 * and resets + closes it when all remote controllers disconnect.
 */

#ifndef _CH9329_HID_BACKEND_H_
#define _CH9329_HID_BACKEND_H_

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include <remote_action.h>

#include "ch9329_hid_protocol.h"

namespace crossdesk {

enum class HidInputMode {
  Auto = 0,       // Prefer CH9329 HID if detected; fall back to SendInput.
  HidOnly = 1,    // Require CH9329 HID; never inject via SendInput.
  Disabled = 2,   // Always use SendInput.
};

struct HidInputConfig {
  HidInputMode mode = HidInputMode::Auto;
  std::string serial_port;  // Empty = auto-detect via CMD_GET_INFO.
  uint32_t baud_rate = 0;   // 0 = auto-detect (115200, then 9600).
};

HidInputMode ParseHidInputMode(const std::string& value,
                               HidInputMode fallback = HidInputMode::Auto);
const char* HidInputModeName(HidInputMode mode);

class Ch9329HidBackend {
 public:
  static Ch9329HidBackend& Instance();

  // Apply config from config.ini (environment variables override if set).
  void Configure(const HidInputConfig& config);
  HidInputConfig GetConfig() const;

  // Session lifecycle: opens serial port when a remote controller connects
  // and resets + closes it when all remote controllers disconnect.
  void AcquireSession(const std::string& session_id);
  void ReleaseSession(const std::string& session_id);
  void ReleaseAllSessions();
  void Shutdown();

  // Returns true when CH9329 HID is currently open & active, OR when HidOnly
  // mode is configured (meaning SendInput must be bypassed).
  bool ShouldUseHid();

  // Returns true only when the CH9329 serial port is currently open.
  bool IsHardwareConnected() const;

  std::string ActivePortName() const;
  uint32_t ActiveBaudRate() const;

  // Mouse injection (virtual desktop coordinates for absolute mode).
  bool SendMouseAbsolute(int pixel_x, int pixel_y, int virtual_left,
                         int virtual_top, int virtual_width, int virtual_height,
                         MouseFlag flag, int wheel_steps, int wheel_delta);
  bool SendMouseRelative(int dx, int dy, MouseFlag flag, int wheel_steps,
                         int wheel_delta);
  unsigned ReleaseMouseButtons(unsigned mask = kAllMouseButtons);

  // Keyboard and committed text injection.
  bool SendKeyboard(int key_code, bool is_down, uint32_t scan_code,
                    bool extended);
  bool SendText(const std::string& utf8_text);

  // Release all held keyboard keys and mouse buttons on the hardware module.
  void ResetDevice();

 private:
  Ch9329HidBackend();
  ~Ch9329HidBackend();
  Ch9329HidBackend(const Ch9329HidBackend&) = delete;
  Ch9329HidBackend& operator=(const Ch9329HidBackend&) = delete;

  bool EnsureOpenLocked();
  void CloseLocked(bool send_reset);
  bool OpenPortLocked(const std::string& port_name, uint32_t baud_rate);
  static bool TryProbePort(const std::string& port_name, uint32_t baud_rate);
  static std::vector<std::string> EnumerateSerialPorts();

  bool WriteFrameLocked(const uint8_t* data, std::size_t length);
  bool SendRelativeChunksLocked(int dx, int dy, int wheel);
  bool SendKeyboardResetAndReopenRetryLocked(const std::array<uint8_t, 14>& frame);
  bool TypeAsciiLocked(const std::string& ascii);
  bool PasteUtf8ViaClipboardLocked(const std::string& utf8_text);
  int ConsumeWheelNotchesLocked(int wheel_steps, int wheel_delta);

  mutable std::mutex mutex_;
  HidInputConfig config_;
  std::unordered_set<std::string> active_sessions_;

  HANDLE port_handle_ = INVALID_HANDLE_VALUE;
  std::string active_port_;
  uint32_t active_baud_ = 0;
  std::string cached_port_;
  uint32_t cached_baud_ = 0;

  std::chrono::steady_clock::time_point last_probe_time_{};
  std::chrono::steady_clock::time_point last_error_log_time_{};

  ch9329::KeyboardReportState keyboard_state_;
  uint8_t mouse_buttons_ = 0;
  std::optional<uint16_t> last_abs_x_;
  std::optional<uint16_t> last_abs_y_;
  int wheel_remainder_ = 0;
};

}  // namespace crossdesk

#endif
