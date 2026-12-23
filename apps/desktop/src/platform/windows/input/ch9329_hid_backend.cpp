#include "ch9329_hid_backend.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "interactive_desktop.h"
#include "rd_log.h"

namespace crossdesk {
namespace {

constexpr auto kProbeRetryInterval = std::chrono::milliseconds(1500);
constexpr auto kErrorLogInterval = std::chrono::seconds(2);
constexpr int kWindowsWheelDelta = 120;

std::string TrimAscii(std::string s) {
  auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
  s.erase(s.begin(), std::find_if_not(s.begin(), s.end(), is_space));
  s.erase(std::find_if_not(s.rbegin(), s.rend(), is_space).base(), s.end());
  return s;
}

std::string ToLowerAscii(std::string s) {
  for (char& c : s) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return s;
}

std::optional<std::string> ReadEnvString(const char* name) {
  char* raw = nullptr;
  std::size_t len = 0;
  if (_dupenv_s(&raw, &len, name) != 0 || !raw) return std::nullopt;
  std::string value(raw);
  std::free(raw);
  value = TrimAscii(std::move(value));
  if (value.empty()) return std::nullopt;
  return value;
}

int ParseComPortNumber(const std::string& port) {
  if (port.size() < 4) return -1;
  if (std::toupper(static_cast<unsigned char>(port[0])) != 'C' ||
      std::toupper(static_cast<unsigned char>(port[1])) != 'O' ||
      std::toupper(static_cast<unsigned char>(port[2])) != 'M') {
    return -1;
  }
  int num = 0;
  for (std::size_t i = 3; i < port.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(port[i]))) return -1;
    num = num * 10 + (port[i] - '0');
  }
  return num;
}

std::wstring BuildSerialDevicePath(const std::string& port_name) {
  std::wstring wide;
  wide.reserve(port_name.size() + 4);
  if (port_name.rfind("\\\\.\\", 0) != 0) {
    wide.append(L"\\\\.\\");
  }
  for (unsigned char c : port_name) {
    wide.push_back(static_cast<wchar_t>(c));
  }
  return wide;
}

bool ConfigureSerialHandle(HANDLE handle, uint32_t baud_rate, DWORD read_timeout_ms,
                           DWORD write_timeout_ms) {
  DCB dcb{};
  dcb.DCBlength = sizeof(DCB);
  if (!GetCommState(handle, &dcb)) return false;

  dcb.BaudRate = baud_rate;
  dcb.ByteSize = 8;
  dcb.Parity = NOPARITY;
  dcb.StopBits = ONESTOPBIT;
  dcb.fBinary = TRUE;
  dcb.fParity = FALSE;
  dcb.fOutxCtsFlow = FALSE;
  dcb.fOutxDsrFlow = FALSE;
  dcb.fDtrControl = DTR_CONTROL_DISABLE;
  dcb.fRtsControl = RTS_CONTROL_DISABLE;
  dcb.fOutX = FALSE;
  dcb.fInX = FALSE;
  dcb.fAbortOnError = FALSE;
  if (!SetCommState(handle, &dcb)) return false;

  COMMTIMEOUTS timeouts{};
  timeouts.ReadIntervalTimeout = 20;
  timeouts.ReadTotalTimeoutMultiplier = 0;
  timeouts.ReadTotalTimeoutConstant = read_timeout_ms;
  timeouts.WriteTotalTimeoutMultiplier = 0;
  timeouts.WriteTotalTimeoutConstant = write_timeout_ms;
  if (!SetCommTimeouts(handle, &timeouts)) return false;

  SetupComm(handle, 1024, 1024);
  PurgeComm(handle, PURGE_RXCLEAR | PURGE_TXCLEAR);
  return true;
}

bool WriteAllBytes(HANDLE handle, const uint8_t* data, std::size_t length) {
  std::size_t written_total = 0;
  while (written_total < length) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(length - written_total);
    if (!WriteFile(handle, data + written_total, chunk, &written, nullptr) ||
        written == 0) {
      return false;
    }
    written_total += written;
  }
  return true;
}

bool SetClipboardUtf8Text(const std::string& utf8) {
  const int wide_len = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
      nullptr, 0);
  if (wide_len <= 0) return false;

  const std::size_t bytes =
      static_cast<std::size_t>(wide_len + 1) * sizeof(wchar_t);
  HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (!mem) return false;

  auto* dst = static_cast<wchar_t*>(GlobalLock(mem));
  if (!dst) {
    GlobalFree(mem);
    return false;
  }
  const int written = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
      dst, wide_len);
  dst[wide_len] = L'\0';
  GlobalUnlock(mem);
  if (written != wide_len) {
    GlobalFree(mem);
    return false;
  }

  ScopedInteractiveDesktop desktop;
  desktop.Bind(L"");

  bool opened = false;
  for (int attempt = 0; attempt < 5; ++attempt) {
    if (OpenClipboard(nullptr)) {
      opened = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!opened) {
    GlobalFree(mem);
    return false;
  }

  if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, mem)) {
    CloseClipboard();
    GlobalFree(mem);
    return false;
  }
  CloseClipboard();
  return true;
}

}  // namespace

HidInputMode ParseHidInputMode(const std::string& value,
                               HidInputMode fallback) {
  const std::string lower = ToLowerAscii(TrimAscii(value));
  if (lower == "auto" || lower == "0") return HidInputMode::Auto;
  if (lower == "hid" || lower == "ch9329" || lower == "strict" || lower == "1")
    return HidInputMode::HidOnly;
  if (lower == "off" || lower == "disabled" || lower == "sendinput" ||
      lower == "none" || lower == "2") {
    return HidInputMode::Disabled;
  }
  return fallback;
}

const char* HidInputModeName(HidInputMode mode) {
  switch (mode) {
    case HidInputMode::Auto: return "auto";
    case HidInputMode::HidOnly: return "hid";
    case HidInputMode::Disabled: return "sendinput";
    default: return "auto";
  }
}

Ch9329HidBackend& Ch9329HidBackend::Instance() {
  static Ch9329HidBackend instance;
  return instance;
}

Ch9329HidBackend::Ch9329HidBackend() {
  HidInputConfig initial{};
  if (auto mode = ReadEnvString("CROSSDESK_HID_MODE")) {
    initial.mode = ParseHidInputMode(*mode, HidInputMode::Auto);
  }
  if (auto port = ReadEnvString("CROSSDESK_HID_PORT")) {
    initial.serial_port = *port;
  }
  if (auto baud = ReadEnvString("CROSSDESK_HID_BAUD")) {
    const unsigned long parsed = std::strtoul(baud->c_str(), nullptr, 10);
    if (parsed >= 1200 && parsed <= 921600) {
      initial.baud_rate = static_cast<uint32_t>(parsed);
    }
  }
  config_ = std::move(initial);
}

Ch9329HidBackend::~Ch9329HidBackend() { Shutdown(); }

void Ch9329HidBackend::Configure(const HidInputConfig& config) {
  std::lock_guard lock(mutex_);
  HidInputConfig effective = config;
  // Environment variables always override config.ini for easy testing/ops.
  if (auto mode = ReadEnvString("CROSSDESK_HID_MODE")) {
    effective.mode = ParseHidInputMode(*mode, effective.mode);
  }
  if (auto port = ReadEnvString("CROSSDESK_HID_PORT")) {
    effective.serial_port = *port;
  }
  if (auto baud = ReadEnvString("CROSSDESK_HID_BAUD")) {
    const unsigned long parsed = std::strtoul(baud->c_str(), nullptr, 10);
    if (parsed >= 1200 && parsed <= 921600) {
      effective.baud_rate = static_cast<uint32_t>(parsed);
    }
  }

  const bool changed = effective.mode != config_.mode ||
                       effective.serial_port != config_.serial_port ||
                       effective.baud_rate != config_.baud_rate;
  config_ = std::move(effective);
  if (!changed) return;

  LOG_INFO("CH9329 HID config updated: mode={}, port={}, baud={}",
           HidInputModeName(config_.mode),
           config_.serial_port.empty() ? "auto" : config_.serial_port,
           config_.baud_rate);

  if (config_.mode == HidInputMode::Disabled) {
    CloseLocked(true);
    return;
  }
  // Force fresh open with the updated port/baud when a session is active.
  CloseLocked(true);
  last_probe_time_ = {};
  if (!active_sessions_.empty()) {
    EnsureOpenLocked();
  }
}

HidInputConfig Ch9329HidBackend::GetConfig() const {
  std::lock_guard lock(mutex_);
  return config_;
}

void Ch9329HidBackend::AcquireSession(const std::string& session_id) {
  std::lock_guard lock(mutex_);
  if (!session_id.empty()) {
    active_sessions_.insert(session_id);
  }
  if (config_.mode == HidInputMode::Disabled) return;
  if (port_handle_ == INVALID_HANDLE_VALUE) {
    last_probe_time_ = {};
    EnsureOpenLocked();
  }
}

void Ch9329HidBackend::ReleaseSession(const std::string& session_id) {
  std::lock_guard lock(mutex_);
  active_sessions_.erase(session_id);
  if (active_sessions_.empty()) {
    CloseLocked(true);
  }
}

void Ch9329HidBackend::ReleaseAllSessions() {
  std::lock_guard lock(mutex_);
  active_sessions_.clear();
  CloseLocked(true);
}

void Ch9329HidBackend::Shutdown() {
  std::lock_guard lock(mutex_);
  active_sessions_.clear();
  CloseLocked(true);
}

bool Ch9329HidBackend::ShouldUseHid() {
  std::lock_guard lock(mutex_);
  if (config_.mode == HidInputMode::Disabled) return false;
  if (port_handle_ != INVALID_HANDLE_VALUE) return true;
  if (EnsureOpenLocked()) return true;
  return config_.mode == HidInputMode::HidOnly;
}

bool Ch9329HidBackend::IsHardwareConnected() const {
  std::lock_guard lock(mutex_);
  return port_handle_ != INVALID_HANDLE_VALUE;
}

std::string Ch9329HidBackend::ActivePortName() const {
  std::lock_guard lock(mutex_);
  return active_port_;
}

uint32_t Ch9329HidBackend::ActiveBaudRate() const {
  std::lock_guard lock(mutex_);
  return active_baud_;
}

std::vector<std::string> Ch9329HidBackend::EnumerateSerialPorts() {
  std::vector<std::string> ports;
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0,
                    KEY_READ, &key) != ERROR_SUCCESS) {
    return ports;
  }

  DWORD index = 0;
  wchar_t value_name[256];
  wchar_t data[128];
  for (;;) {
    DWORD value_name_len = static_cast<DWORD>(std::size(value_name));
    DWORD data_bytes = sizeof(data);
    DWORD type = 0;
    const LSTATUS status =
        RegEnumValueW(key, index++, value_name, &value_name_len, nullptr, &type,
                      reinterpret_cast<LPBYTE>(data), &data_bytes);
    if (status == ERROR_NO_MORE_ITEMS) break;
    if (status != ERROR_SUCCESS || type != REG_SZ) continue;

    const std::size_t chars = data_bytes / sizeof(wchar_t);
    std::string port;
    for (std::size_t i = 0; i < chars && data[i] != L'\0'; ++i) {
      if (data[i] < 128) port.push_back(static_cast<char>(data[i]));
    }
    if (!port.empty() &&
        std::find(ports.begin(), ports.end(), port) == ports.end()) {
      ports.push_back(std::move(port));
    }
  }
  RegCloseKey(key);

  // Prefer higher COM numbers first (USB-SERIAL adapters like COM4/COM5
  // usually sit above onboard COM1/COM2/COM3).
  std::sort(ports.begin(), ports.end(),
            [](const std::string& a, const std::string& b) {
              const int na = ParseComPortNumber(a);
              const int nb = ParseComPortNumber(b);
              if (na != nb) return na > nb;
              return a < b;
            });
  return ports;
}

bool Ch9329HidBackend::TryProbePort(const std::string& port_name,
                                    uint32_t baud_rate) {
  if (port_name.empty() || baud_rate == 0) return false;
  const std::wstring path = BuildSerialDevicePath(port_name);
  HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                              nullptr, OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;

  bool matched = false;
  if (ConfigureSerialHandle(handle, baud_rate, 120, 250)) {
    const auto query = ch9329::BuildGetInfoFrame();
    if (WriteAllBytes(handle, query.data(), query.size())) {
      std::this_thread::sleep_for(
          std::chrono::milliseconds(baud_rate >= 57600 ? 15 : 40));
      uint8_t reply[32]{};
      std::size_t total = 0;
      for (int attempt = 0; attempt < 3 && total < 14; ++attempt) {
        DWORD read = 0;
        if (!ReadFile(handle, reply + total,
                      static_cast<DWORD>(sizeof(reply) - total), &read,
                      nullptr) ||
            read == 0) {
          break;
        }
        total += read;
      }
      // Scan reply buffer in case of a leading noise byte.
      for (std::size_t offset = 0; offset + 14 <= total; ++offset) {
        if (ch9329::IsValidGetInfoReply(reply + offset, total - offset)) {
          matched = true;
          break;
        }
      }
    }
  }
  CloseHandle(handle);
  return matched;
}

bool Ch9329HidBackend::OpenPortLocked(const std::string& port_name,
                                      uint32_t baud_rate) {
  const std::wstring path = BuildSerialDevicePath(port_name);
  HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                              nullptr, OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;

  if (!ConfigureSerialHandle(handle, baud_rate, 150, 500)) {
    CloseHandle(handle);
    return false;
  }

  port_handle_ = handle;
  active_port_ = port_name;
  active_baud_ = baud_rate;
  cached_port_ = port_name;
  cached_baud_ = baud_rate;
  keyboard_state_.Reset();
  mouse_buttons_ = 0;
  last_abs_x_.reset();
  last_abs_y_.reset();
  wheel_remainder_ = 0;

  // Release any stale pressed state on open.
  const auto kb_zero = keyboard_state_.BuildFrame();
  const auto ms_zero = ch9329::BuildRelativeMouseFrame(0, 0, 0, 0);
  if (!WriteFrameLocked(kb_zero.data(), kb_zero.size()) ||
      !WriteFrameLocked(ms_zero.data(), ms_zero.size())) {
    CloseHandle(port_handle_);
    port_handle_ = INVALID_HANDLE_VALUE;
    active_port_.clear();
    active_baud_ = 0;
    return false;
  }

  LOG_INFO("CH9329 HID serial port opened: port={}, baud={}", active_port_,
           active_baud_);
  return true;
}

bool Ch9329HidBackend::EnsureOpenLocked() {
  if (config_.mode == HidInputMode::Disabled) return false;
  if (port_handle_ != INVALID_HANDLE_VALUE) return true;

  const auto now = std::chrono::steady_clock::now();
  if (last_probe_time_ != std::chrono::steady_clock::time_point{} &&
      now - last_probe_time_ < kProbeRetryInterval) {
    return false;
  }
  last_probe_time_ = now;

  std::vector<uint32_t> baud_candidates;
  auto push_baud = [&](uint32_t b) {
    if (b != 0 && std::find(baud_candidates.begin(), baud_candidates.end(),
                            b) == baud_candidates.end()) {
      baud_candidates.push_back(b);
    }
  };
  if (config_.baud_rate != 0) {
    push_baud(config_.baud_rate);
  } else {
    push_baud(cached_baud_);
    push_baud(115200);
    push_baud(9600);
  }

  std::vector<std::string> port_candidates;
  auto push_port = [&](const std::string& p) {
    if (!p.empty() && std::find(port_candidates.begin(), port_candidates.end(),
                                p) == port_candidates.end()) {
      port_candidates.push_back(p);
    }
  };
  if (!config_.serial_port.empty()) {
    push_port(config_.serial_port);
  } else {
    push_port(cached_port_);
    for (const auto& p : EnumerateSerialPorts()) {
      push_port(p);
    }
  }

  // Fast path: if we already have a cached port+baud (or explicit port+baud),
  // probe it first before scanning other ports.
  for (const auto& port : port_candidates) {
    for (uint32_t baud : baud_candidates) {
      if (TryProbePort(port, baud)) {
        if (OpenPortLocked(port, baud)) {
          return true;
        }
      }
    }
  }

  if (last_error_log_time_ == std::chrono::steady_clock::time_point{} ||
      now - last_error_log_time_ >= kErrorLogInterval) {
    last_error_log_time_ = now;
    LOG_WARN("CH9329 HID device not detected (mode={}, checked {} ports)",
             HidInputModeName(config_.mode), port_candidates.size());
  }
  return false;
}

void Ch9329HidBackend::CloseLocked(bool send_reset) {
  if (port_handle_ == INVALID_HANDLE_VALUE) return;

  if (send_reset) {
    keyboard_state_.Reset();
    mouse_buttons_ = 0;
    const auto kb_zero = keyboard_state_.BuildFrame();
    const auto ms_zero = ch9329::BuildRelativeMouseFrame(0, 0, 0, 0);
    WriteAllBytes(port_handle_, kb_zero.data(), kb_zero.size());
    std::this_thread::sleep_for(
        std::chrono::milliseconds(active_baud_ >= 57600 ? 2 : 5));
    WriteAllBytes(port_handle_, ms_zero.data(), ms_zero.size());
  }

  LOG_INFO("CH9329 HID serial port closed: port={}", active_port_);
  CloseHandle(port_handle_);
  port_handle_ = INVALID_HANDLE_VALUE;
  active_port_.clear();
  active_baud_ = 0;
  last_abs_x_.reset();
  last_abs_y_.reset();
  wheel_remainder_ = 0;
}

bool Ch9329HidBackend::WriteFrameLocked(const uint8_t* data,
                                        std::size_t length) {
  if (port_handle_ == INVALID_HANDLE_VALUE) return false;
  if (!WriteAllBytes(port_handle_, data, length)) {
    const DWORD error = GetLastError();
    LOG_WARN("CH9329 HID serial write failed on {}: error={}", active_port_,
             error);
    CloseLocked(false);
    return false;
  }
  // Brief inter-frame pacing so CH9329 UART RX buffer is never overrun.
  std::this_thread::sleep_for(
      std::chrono::milliseconds(active_baud_ >= 57600 ? 1 : 4));
  return true;
}

int Ch9329HidBackend::ConsumeWheelNotchesLocked(int wheel_steps,
                                                int wheel_delta) {
  if (wheel_delta != 0) {
    wheel_remainder_ += wheel_delta;
    const int notches = wheel_remainder_ / kWindowsWheelDelta;
    wheel_remainder_ %= kWindowsWheelDelta;
    return notches;
  }
  return wheel_steps;
}

bool Ch9329HidBackend::SendRelativeChunksLocked(int dx, int dy, int wheel) {
  int rem_x = dx;
  int rem_y = dy;
  int rem_w = wheel;
  do {
    const int step_x = std::clamp(rem_x, -127, 127);
    const int step_y = std::clamp(rem_y, -127, 127);
    const int step_w = std::clamp(rem_w, -127, 127);
    const auto frame =
        ch9329::BuildRelativeMouseFrame(mouse_buttons_, step_x, step_y, step_w);
    if (!WriteFrameLocked(frame.data(), frame.size())) return false;
    rem_x -= step_x;
    rem_y -= step_y;
    rem_w -= step_w;
  } while (rem_x != 0 || rem_y != 0 || rem_w != 0);
  return true;
}

bool Ch9329HidBackend::SendMouseAbsolute(int pixel_x, int pixel_y,
                                         int virtual_left, int virtual_top,
                                         int virtual_width, int virtual_height,
                                         MouseFlag flag, int wheel_steps,
                                         int wheel_delta) {
  std::lock_guard lock(mutex_);
  if (!EnsureOpenLocked()) return false;

  const uint16_t abs_x =
      ch9329::NormalizeAbsCoord(pixel_x, virtual_left, virtual_width);
  const uint16_t abs_y =
      ch9329::NormalizeAbsCoord(pixel_y, virtual_top, virtual_height);

  if (flag == MouseFlag::wheel_horizontal) {
    // CH9329 standard mouse report does not support horizontal wheel; ignore
    // gracefully rather than failing the remote input queue.
    return true;
  }

  if (flag == MouseFlag::wheel_vertical) {
    int notches = ConsumeWheelNotchesLocked(wheel_steps, wheel_delta);
    if (notches == 0) return true;
    // Move to target position first if changed, then emit scroll notches.
    if (!last_abs_x_ || !last_abs_y_ || *last_abs_x_ != abs_x ||
        *last_abs_y_ != abs_y) {
      const auto move_frame =
          ch9329::BuildAbsoluteMouseFrame(mouse_buttons_, abs_x, abs_y, 0);
      if (!WriteFrameLocked(move_frame.data(), move_frame.size())) return false;
      last_abs_x_ = abs_x;
      last_abs_y_ = abs_y;
    }
    while (notches != 0) {
      const int step = std::clamp(notches, -127, 127);
      const auto frame = ch9329::BuildAbsoluteMouseFrame(
          mouse_buttons_, abs_x, abs_y, static_cast<int8_t>(step));
      if (!WriteFrameLocked(frame.data(), frame.size())) return false;
      notches -= step;
    }
    return true;
  }

  if (IsSideButton(flag)) {
    // CH9329 standard 3-button mouse report does not expose XButton1/XButton2.
    return true;
  }

  const uint8_t btn_bit = ch9329::MouseFlagToHidButtonBit(flag);
  if (btn_bit != 0) {
    const bool is_up = IsMouseButtonUp(flag);
    // If clicking at a new position, move the cursor first before pressing.
    if (!is_up && (!last_abs_x_ || !last_abs_y_ || *last_abs_x_ != abs_x ||
                   *last_abs_y_ != abs_y)) {
      const auto move_frame =
          ch9329::BuildAbsoluteMouseFrame(mouse_buttons_, abs_x, abs_y, 0);
      if (!WriteFrameLocked(move_frame.data(), move_frame.size())) return false;
    }
    if (is_up) {
      mouse_buttons_ &= static_cast<uint8_t>(~btn_bit);
    } else {
      mouse_buttons_ |= btn_bit;
    }
  } else if (flag != MouseFlag::move) {
    return false;
  }

  const auto frame =
      ch9329::BuildAbsoluteMouseFrame(mouse_buttons_, abs_x, abs_y, 0);
  if (!WriteFrameLocked(frame.data(), frame.size())) return false;
  last_abs_x_ = abs_x;
  last_abs_y_ = abs_y;
  return true;
}

bool Ch9329HidBackend::SendMouseRelative(int dx, int dy, MouseFlag flag,
                                         int wheel_steps, int wheel_delta) {
  std::lock_guard lock(mutex_);
  if (!EnsureOpenLocked()) return false;

  last_abs_x_.reset();
  last_abs_y_.reset();

  if (flag == MouseFlag::wheel_horizontal || IsSideButton(flag)) {
    return true;
  }

  if (flag == MouseFlag::wheel_vertical) {
    const int notches = ConsumeWheelNotchesLocked(wheel_steps, wheel_delta);
    if (notches == 0) return true;
    return SendRelativeChunksLocked(0, 0, notches);
  }

  const uint8_t btn_bit = ch9329::MouseFlagToHidButtonBit(flag);
  if (btn_bit != 0) {
    if (IsMouseButtonUp(flag)) {
      mouse_buttons_ &= static_cast<uint8_t>(~btn_bit);
    } else {
      mouse_buttons_ |= btn_bit;
    }
    return SendRelativeChunksLocked(0, 0, 0);
  }

  if (flag == MouseFlag::move) {
    return SendRelativeChunksLocked(dx, dy, 0);
  }
  return false;
}

unsigned Ch9329HidBackend::ReleaseMouseButtons(unsigned mask) {
  std::lock_guard lock(mutex_);
  mask &= kAllMouseButtons;
  const uint8_t hid_mask = ch9329::MouseButtonMaskToHidBits(mask);
  if ((mouse_buttons_ & hid_mask) == 0) return mask;

  const uint8_t updated = mouse_buttons_ & static_cast<uint8_t>(~hid_mask);
  if (port_handle_ != INVALID_HANDLE_VALUE) {
    const auto frame = ch9329::BuildRelativeMouseFrame(updated, 0, 0, 0);
    if (!WriteFrameLocked(frame.data(), frame.size())) {
      // Port failed/closed; reset state anyway so cleanup does not wedge.
      mouse_buttons_ = updated;
      return mask;
    }
  }
  mouse_buttons_ = updated;
  return mask;
}

bool Ch9329HidBackend::SendKeyboardResetAndReopenRetryLocked(
    const std::array<uint8_t, 14>& frame) {
  if (WriteFrameLocked(frame.data(), frame.size())) return true;
  last_probe_time_ = {};
  if (EnsureOpenLocked()) {
    return WriteFrameLocked(frame.data(), frame.size());
  }
  return false;
}

bool Ch9329HidBackend::SendKeyboard(int key_code, bool is_down,
                                    uint32_t scan_code, bool extended) {
  std::lock_guard lock(mutex_);
  if (!EnsureOpenLocked()) return false;

  // Legacy Unicode packet (VK_PACKET = 0xE7): scan_code holds UTF-16 code unit.
  if (key_code == VK_PACKET) {
    if (!is_down) return true;
    const wchar_t wc = static_cast<wchar_t>(scan_code & 0xFFFFu);
    if (wc >= 0xD800 && wc <= 0xDFFF) return true;  // Ignore bare surrogates.
    char utf8[8]{};
    const int len =
        WideCharToMultiByte(CP_UTF8, 0, &wc, 1, utf8, sizeof(utf8), nullptr, nullptr);
    if (len <= 0) return false;
    const std::string text(utf8, static_cast<std::size_t>(len));
    if (ch9329::IsPureTypableAscii(text)) {
      return TypeAsciiLocked(text);
    }
    return PasteUtf8ViaClipboardLocked(text);
  }

  const ch9329::HidKey hid =
      ch9329::MapWindowsKeyToHid(key_code, scan_code, extended);
  if (!hid.Valid()) {
    LOG_WARN("CH9329 HID unmapped key: vk=0x{:X}, scan=0x{:X}, ext={}",
             key_code, scan_code, extended);
    return true;
  }

  keyboard_state_.Apply(hid, is_down);
  const auto frame = keyboard_state_.BuildFrame();
  return SendKeyboardResetAndReopenRetryLocked(frame);
}

bool Ch9329HidBackend::TypeAsciiLocked(const std::string& ascii) {
  const auto saved_mods = keyboard_state_.modifiers();
  const auto saved_keys = keyboard_state_.keys();

  bool ok = true;
  for (std::size_t i = 0; i < ascii.size(); ++i) {
    const char ch = ascii[i];
    if (ch == '\r' && i + 1 < ascii.size() && ascii[i + 1] == '\n') {
      ++i;
    }
    const auto stroke = ch9329::MapAsciiCharToHid(ch);
    if (!stroke) continue;

    std::array<uint8_t, 6> keys{};
    keys[0] = stroke->usage;
    const auto down = ch9329::BuildKeyboardFrame(stroke->modifiers, keys);
    const auto up = ch9329::BuildKeyboardFrame(0, {});
    if (!WriteFrameLocked(down.data(), down.size())) {
      ok = false;
      break;
    }
    std::this_thread::sleep_for(
        std::chrono::milliseconds(active_baud_ >= 57600 ? 6 : 12));
    if (!WriteFrameLocked(up.data(), up.size())) {
      ok = false;
      break;
    }
    std::this_thread::sleep_for(
        std::chrono::milliseconds(active_baud_ >= 57600 ? 4 : 10));
  }

  // Restore any held keyboard state (usually empty during text commits).
  if (ok && (saved_mods != 0 || saved_keys != std::array<uint8_t, 6>{})) {
    const auto restore = ch9329::BuildKeyboardFrame(saved_mods, saved_keys);
    WriteFrameLocked(restore.data(), restore.size());
  }
  return ok;
}

bool Ch9329HidBackend::PasteUtf8ViaClipboardLocked(
    const std::string& utf8_text) {
  if (!SetClipboardUtf8Text(utf8_text)) {
    LOG_WARN("CH9329 HID text paste failed: unable to write Windows clipboard");
    return false;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(35));

  // Send Ctrl down -> Ctrl+V down -> Ctrl down -> all up.
  const std::array<uint8_t, 6> empty_keys{};
  std::array<uint8_t, 6> v_key{};
  v_key[0] = 0x19;  // USB HID usage for 'V'

  const auto ctrl_down =
      ch9329::BuildKeyboardFrame(ch9329::kModLeftCtrl, empty_keys);
  const auto ctrl_v = ch9329::BuildKeyboardFrame(ch9329::kModLeftCtrl, v_key);
  const auto all_up = ch9329::BuildKeyboardFrame(0, empty_keys);

  if (!WriteFrameLocked(ctrl_down.data(), ctrl_down.size())) return false;
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  if (!WriteFrameLocked(ctrl_v.data(), ctrl_v.size())) return false;
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  if (!WriteFrameLocked(ctrl_down.data(), ctrl_down.size())) return false;
  std::this_thread::sleep_for(std::chrono::milliseconds(15));
  return WriteFrameLocked(all_up.data(), all_up.size());
}

bool Ch9329HidBackend::SendText(const std::string& utf8_text) {
  if (utf8_text.empty() || utf8_text.size() > kMaxTextInputBytes ||
      utf8_text.find('\0') != std::string::npos) {
    return false;
  }
  std::lock_guard lock(mutex_);
  if (!EnsureOpenLocked()) return false;

  if (ch9329::IsPureTypableAscii(utf8_text)) {
    return TypeAsciiLocked(utf8_text);
  }
  return PasteUtf8ViaClipboardLocked(utf8_text);
}

void Ch9329HidBackend::ResetDevice() {
  std::lock_guard lock(mutex_);
  keyboard_state_.Reset();
  mouse_buttons_ = 0;
  last_abs_x_.reset();
  last_abs_y_.reset();
  wheel_remainder_ = 0;
  if (port_handle_ == INVALID_HANDLE_VALUE) return;
  const auto kb_zero = keyboard_state_.BuildFrame();
  const auto ms_zero = ch9329::BuildRelativeMouseFrame(0, 0, 0, 0);
  WriteFrameLocked(kb_zero.data(), kb_zero.size());
  WriteFrameLocked(ms_zero.data(), ms_zero.size());
}

}  // namespace crossdesk
