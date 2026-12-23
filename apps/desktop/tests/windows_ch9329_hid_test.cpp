#include <Windows.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>

#define _RD_LOG_H_
#define LOG_INFO(...) ((void)0)
#define LOG_WARN(...) ((void)0)
#define LOG_ERROR(...) ((void)0)

#include "../src/platform/windows/input/ch9329_hid_backend.cpp"

namespace {

int g_failures = 0;

void Expect(bool cond, const char* msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    ++g_failures;
  }
}

void TestFramesAndChecksums() {
  using namespace crossdesk::ch9329;

  const auto info = BuildGetInfoFrame();
  Expect(info == (std::array<uint8_t, 6>{0x57, 0xAB, 0x00, 0x01, 0x00, 0x03}),
         "CMD_GET_INFO frame bytes");

  // Real CH9329 V1.8 reply observed on COM5.
  const std::array<uint8_t, 14> reply = {
      0x57, 0xAB, 0x00, 0x81, 0x08, 0x38, 0x01,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC4};
  Expect(IsValidGetInfoReply(reply.data(), reply.size()),
         "Valid GET_INFO reply accepted");

  auto bad_reply = reply;
  bad_reply[13] ^= 0x01;
  Expect(!IsValidGetInfoReply(bad_reply.data(), bad_reply.size()),
         "Corrupted GET_INFO checksum rejected");

  // Absolute mouse at (0, 0) and (1919, 1079) on 1920x1080.
  Expect(NormalizeAbsCoord(0, 0, 1920) == 0, "Abs coord min");
  Expect(NormalizeAbsCoord(1919, 0, 1920) == 4095, "Abs coord max");
  Expect(NormalizeAbsCoord(-1920, -1920, 3840) == 0, "Multi-monitor negative origin min");
  Expect(NormalizeAbsCoord(1919, -1920, 3840) == 4095, "Multi-monitor max");

  const auto abs_frame = BuildAbsoluteMouseFrame(kMouseLeftBit, 2048, 1024, -1);
  Expect(abs_frame[0] == 0x57 && abs_frame[1] == 0xAB && abs_frame[3] == 0x04 &&
             abs_frame[4] == 0x07 && abs_frame[5] == 0x02,
         "Abs mouse header");
  Expect(abs_frame[6] == 0x01, "Abs mouse left button");
  Expect(abs_frame[7] == 0x00 && abs_frame[8] == 0x08, "Abs mouse X=2048 LE");
  Expect(abs_frame[9] == 0x00 && abs_frame[10] == 0x04, "Abs mouse Y=1024 LE");
  Expect(abs_frame[11] == 0xFF, "Abs mouse wheel=-1");
  Expect(abs_frame[12] == Checksum(abs_frame.data(), 12), "Abs mouse checksum");

  const auto rel_frame = BuildRelativeMouseFrame(kMouseRightBit, 500, -500, 3);
  Expect(rel_frame[3] == 0x05 && rel_frame[6] == 0x02, "Rel mouse header & button");
  Expect(rel_frame[7] == 127, "Rel mouse dx clamped +127");
  Expect(rel_frame[8] == static_cast<uint8_t>(static_cast<int8_t>(-127)),
         "Rel mouse dy clamped -127");
  Expect(rel_frame[9] == 3, "Rel mouse wheel");
  Expect(rel_frame[10] == Checksum(rel_frame.data(), 10), "Rel mouse checksum");
}

void TestKeyMappingAndRollover() {
  using namespace crossdesk::ch9329;

  Expect(MapWindowsKeyToHid('A', 0x1E, false).usage == 0x04, "Map A");
  Expect(MapWindowsKeyToHid('Z', 0, false).usage == 0x1D, "Map Z by VK");
  Expect(MapWindowsKeyToHid(VK_LCONTROL, 0x1D, false).modifier_bit == kModLeftCtrl,
         "Map Left Ctrl");
  Expect(MapWindowsKeyToHid(VK_RCONTROL, 0x1D, true).modifier_bit == kModRightCtrl,
         "Map Right Ctrl");
  Expect(MapWindowsKeyToHid(VK_RSHIFT, 0x36, false).modifier_bit == kModRightShift,
         "Map Right Shift");
  Expect(MapWindowsKeyToHid(VK_LWIN, 0x5B, true).modifier_bit == kModLeftGui,
         "Map Left Win");
  Expect(MapWindowsKeyToHid(VK_RETURN, 0x1C, false).usage == 0x28, "Map Enter");
  Expect(MapWindowsKeyToHid(VK_RETURN, 0x1C, true).usage == 0x58, "Map Keypad Enter");
  Expect(MapWindowsKeyToHid(VK_UP, 0x48, true).usage == 0x52, "Map Up Arrow");
  Expect(MapWindowsKeyToHid(VK_NUMPAD8, 0x48, false).usage == 0x60, "Map Numpad 8");
  Expect(MapWindowsKeyToHid(VK_PAUSE, 0x45, false).usage == 0x48, "Map Pause");
  Expect(MapWindowsKeyToHid(VK_NUMLOCK, 0x45, true).usage == 0x53, "Map NumLock");
  Expect(MapWindowsKeyToHid(VK_F12, 0x58, false).usage == 0x45, "Map F12");

  // Keyboard 6KRO state machine.
  KeyboardReportState state;
  state.Apply(MapWindowsKeyToHid(VK_LCONTROL, 0x1D, false), true);
  state.Apply(MapWindowsKeyToHid('V', 0x2F, false), true);
  auto frame = state.BuildFrame();
  Expect(frame[5] == kModLeftCtrl && frame[7] == 0x19, "Ctrl+V down report");
  Expect(frame[13] == Checksum(frame.data(), 13), "Keyboard frame checksum");

  // Duplicate press must not occupy a second slot.
  state.Apply(MapWindowsKeyToHid('V', 0x2F, false), true);
  Expect(state.keys()[0] == 0x19 && state.keys()[1] == 0x00, "No duplicate key slot");

  // Release both.
  state.Apply(MapWindowsKeyToHid('V', 0x2F, false), false);
  state.Apply(MapWindowsKeyToHid(VK_LCONTROL, 0x1D, false), false);
  Expect(state.modifiers() == 0 && state.keys()[0] == 0, "All keys released");

  // ASCII vs UTF-8 Chinese detection.
  Expect(IsPureTypableAscii("Hello, World! 123\n"), "ASCII text detected");
  Expect(!IsPureTypableAscii("你好世界"), "Chinese UTF-8 routes to clipboard paste");
  Expect(MapAsciiCharToHid('A')->modifiers == kModLeftShift &&
             MapAsciiCharToHid('A')->usage == 0x04,
         "Uppercase ASCII uses Shift");
}

void TestModeParsing() {
  using namespace crossdesk;
  Expect(ParseHidInputMode("auto") == HidInputMode::Auto, "Parse auto");
  Expect(ParseHidInputMode("hid") == HidInputMode::HidOnly, "Parse hid");
  Expect(ParseHidInputMode("CH9329") == HidInputMode::HidOnly, "Parse CH9329");
  Expect(ParseHidInputMode("sendinput") == HidInputMode::Disabled, "Parse sendinput");
  Expect(ParseHidInputMode("off") == HidInputMode::Disabled, "Parse off");
}

void TestLiveProbe() {
  using namespace crossdesk;
  auto& backend = Ch9329HidBackend::Instance();
  HidInputConfig cfg;
  cfg.mode = HidInputMode::Auto;
  backend.Configure(cfg);

  backend.AcquireSession("test-session");
  std::cout << "Live probe: connected=" << (backend.IsHardwareConnected() ? "true" : "false")
            << " port=" << backend.ActivePortName()
            << " baud=" << backend.ActiveBaudRate() << "\n";
  Expect(backend.IsHardwareConnected(), "Live CH9329 detected and opened");
  Expect(!backend.ActivePortName().empty(), "Active COM port reported");
  Expect(backend.ActiveBaudRate() == 9600 || backend.ActiveBaudRate() == 115200,
         "Detected baud rate is 9600 or 115200");

  // ReleaseAllSessions must immediately close the serial port so other tools
  // (such as WeCom.Tool) can exclusively open it.
  backend.ReleaseAllSessions();
  Expect(!backend.IsHardwareConnected(), "Serial port closed on session release");
}

}  // namespace

int main(int argc, char** argv) {
  TestFramesAndChecksums();
  TestKeyMappingAndRollover();
  TestModeParsing();

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--live-probe") == 0) {
      TestLiveProbe();
    }
  }

  std::cout << "windows_ch9329_hid_test: "
            << (g_failures == 0 ? "PASS" : "FAIL") << " (" << g_failures
            << " failures)\n";
  return g_failures == 0 ? 0 : 1;
}
