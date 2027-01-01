// Copyright 2014 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <optional>

#include "Common/CommonTypes.h"

struct GCPadStatus;

namespace GCAdapter
{
void Init();
bool IsInitialized();
// Reads the adapter whatever the SI ports are set to. For an Orca session, whose ports are always
// standard controllers (Orca/UX/ControllerSource.h). Call before Init.
void SetAlwaysWanted(bool wanted);
void ResetRumble();
void Shutdown();
void SetAdapterCallback(std::function<void(void)> func);

// Buttons have PAD_GET_ORIGIN set on new connection
// Netplay and CSIDevice_GCAdapter make use of this.
GCPadStatus Input(int chan);

// One port's part of the adapter's input report, byte for byte as it comes over USB.
struct PortReport
{
  // `status`: the kind of controller in the port. Neither bit is set when the port is empty.
  static constexpr u8 STATUS_WIRED = 0x10;
  static constexpr u8 STATUS_WIRELESS = 0x20;
  // The bits of `buttons_high` that are buttons.
  static constexpr u8 BUTTONS_HIGH_MASK = 0x0F;

  u8 status = 0;
  u8 buttons_low = 0;   // from bit 0: A, B, X, Y, Left, Right, Down, Up
  u8 buttons_high = 0;  // from bit 0: Start, Z, R, L
  u8 stick_x = 0;
  u8 stick_y = 0;
  u8 substick_x = 0;
  u8 substick_y = 0;
  u8 trigger_left = 0;
  u8 trigger_right = 0;

  bool IsWired() const { return (status & STATUS_WIRED) != 0; }
  bool IsConnected() const { return (status & (STATUS_WIRED | STATUS_WIRELESS)) != 0; }
};
static_assert(sizeof(PortReport) == 9);

constexpr std::size_t REPORT_PORTS = 4;

// The whole input report as it comes over USB.
struct InputReport
{
  u8 header = 0;
  std::array<PortReport, REPORT_PORTS> ports{};
};
static_assert(sizeof(InputReport) == 37);

// A connected controller's port as a pad: the decoding Input() uses.
GCPadStatus DecodeChannel(const PortReport& port);

// Where a controller's sticks and triggers rest: their values in its first report after it was
// plugged in, as on a GameCube.
struct Origin
{
  u8 stick_x = 0;
  u8 stick_y = 0;
  u8 substick_x = 0;
  u8 substick_y = 0;
  u8 trigger_left = 0;
  u8 trigger_right = 0;
};

// The adapter's newest input report, each port's origin, and the report's age. nullopt without
// an adapter or before its first report. Any thread.
struct Report
{
  std::array<PortReport, REPORT_PORTS> ports{};
  std::array<Origin, REPORT_PORTS> origins{};
  double age_ms = 0;
};
std::optional<Report> LatestReport();

void Output(int chan, u8 rumble_command);
bool IsDetected(const char** error_message);
bool DeviceConnected(int chan);
void ResetDeviceType(int chan);

// Callable from any thread. Returns 0 when the adapter is not detected.
double GetCurrentPollRate();

}  // namespace GCAdapter
