// Copyright 2014 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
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

// The adapter's newest input report as it came over USB (byte 0, then 9 bytes a port), and its age.
// nullopt without an adapter or before its first report. Any thread.
struct Report
{
  std::array<u8, 37> data{};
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
