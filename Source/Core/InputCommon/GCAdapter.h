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
// One port's 9 payload bytes (a connected controller's) as a pad: the decoding Input() uses.
GCPadStatus DecodeChannel(const u8* channel_data);

// The adapter's input report over USB: a header byte, then each port's bytes (its state, two bytes of
// buttons, four stick axes and two triggers).
constexpr std::size_t REPORT_HEADER_SIZE = 1;
constexpr std::size_t REPORT_PORT_SIZE = 9;
constexpr std::size_t REPORT_PORTS = 4;
constexpr std::size_t REPORT_SIZE = REPORT_HEADER_SIZE + REPORT_PORT_SIZE * REPORT_PORTS;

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

// The adapter's newest input report as it came, each port's origin, and the report's age. nullopt
// without an adapter or before its first report. Any thread.
struct Report
{
  std::array<u8, REPORT_SIZE> data{};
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
