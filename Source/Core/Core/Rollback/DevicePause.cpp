// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/DevicePause.h"

#include <algorithm>
#include <array>
#include <string_view>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/FileLoadHold.h"
#include "Core/Rollback/GameplayRegions.h"
#include "Core/System.h"

namespace Rollback::DevicePause
{
namespace
{
// VIWaitForRetrace's first instruction (stwu r1, -0x10(r1)).
constexpr u32 WAIT_WORD = 0x9421FFF0;
// Longer than any frame that does not wait for a device.
constexpr s64 STUCK_FIELDS = 4;

struct Pause
{
  bool active = false;
  u64 ticks = 0;
  u64 time_base = 0;
  // The decrementer as the load found it.
  u32 dec_value = 0;
  u64 dec_ticks = 0;
};
Pause s_pause;
bool s_pads_due = false;
u32 s_early_ends = 0;

// A file load that held the game at a frame boundary.
struct Hold
{
  // Video fields it took; 0: there was none.
  s64 fields = 0;
  // The time base and the disc drive's buffer when it began.
  u64 time_base = 0;
  DVD::DVDInterface::ReadBuffer disc;
};

struct FrameClock
{
  s64 frame = -1;
  u64 time_base = 0;
  Hold hold;
};
// Each recent frame's start, as on a machine that ran every frame once. More than any rollback goes
// back.
std::array<FrameClock, 64> s_clocks;

// The frame the re-run is at.
s64 s_frame = -1;
// The hold at the boundary the game is at, the one that has just ended (or is under way), and the
// one at the boundary the load was made at.
Hold s_hold;
Hold s_next_hold;
Hold s_live_hold;
bool s_hold_in_pause = false;
// The disc drive's buffer before that hold.
DVD::DVDInterface::ReadBuffer s_live_disc;
// How far the time base is ahead of the frame that is held.
u64 s_disc_lag = 0;
u64 s_hold_ticks = 0;

// The time base in CPU ticks.
u64 Read(const CoreTiming::CoreTimingManager& timing)
{
  return timing.GetFakeTBStartValue() * SystemTimers::TIMER_RATIO + timing.GetTicks() -
         timing.GetFakeTBStartTicks();
}

void Set(CoreTiming::CoreTimingManager& timing, u64 time_base)
{
  timing.SetFakeTBStartValue(time_base / SystemTimers::TIMER_RATIO);
  timing.SetFakeTBStartTicks(timing.GetTicks() - time_base % SystemTimers::TIMER_RATIO);
}

FrameClock* Find(s64 frame)
{
  if (frame < 0)
    return nullptr;
  FrameClock& clock = s_clocks[frame % s_clocks.size()];
  return clock.frame == frame ? &clock : nullptr;
}

s64 FieldTicks(Core::System& system)
{
  return system.GetVideoInterface().GetTicksPerField();
}

void StartPause(Core::System& system, u64 time_base)
{
  auto& timing = system.GetCoreTiming();
  s_pause = {.active = true,
             .ticks = timing.GetTicks(),
             .time_base = time_base,
             .dec_value = timing.GetFakeDecStartValue(),
             .dec_ticks = timing.GetFakeDecStartTicks()};
  timing.SetEventsAside(&RunsDuringPause);
  timing.SetAsideLimit(STUCK_FIELDS * FieldTicks(system));
  s_pads_due = true;
}

void PutBack(Core::System& system)
{
  auto& timing = system.GetCoreTiming();
  const bool dec_written = timing.GetFakeDecStartValue() != s_pause.dec_value ||
                           timing.GetFakeDecStartTicks() != s_pause.dec_ticks;
  timing.PutEventsBack();
  Set(timing, s_pause.time_base);
  s_pause.active = false;
  // The game set a timer in the re-run, on the re-run's clock. Its OS looks at its alarm queue when
  // the decrementer fires and sets it again, so let it fire now.
  if (dec_written)
  {
    system.GetPPCState().spr[SPR_DEC] = 0;
    system.GetSystemTimers().DecrementerSet();
  }
}

// The re-run is at the start of its next frame: gives it the clock its first run had.
void NextFrame(Core::System& system)
{
  auto& timing = system.GetCoreTiming();
  timing.SetAsideLimit(STUCK_FIELDS * FieldTicks(system));
  ++s_frame;
  FrameClock* const clock = Find(s_frame);
  if (!clock)
    return;
  const s64 more = s_hold.fields - clock->hold.fields;
  if (more != 0)
  {
    // A late input brought a file load here, or took one away. A machine that had the input in time
    // waited for that load, so every clock from here on moves with it.
    const u64 ticks = static_cast<u64>(more * FieldTicks(system));
    for (FrameClock& later : s_clocks)
    {
      if (later.frame < s_frame)
        continue;
      later.time_base += ticks;
      if (later.frame > s_frame)
        later.hold.time_base += ticks;
    }
    s_pause.time_base += ticks;
  }
  else if (s_hold.fields != 0)
  {
    // The load of the first run again: the drive is where it was since then.
    system.GetDVDInterface().SetReadBuffer(s_live_disc);
  }
  clock->hold = s_hold;
  Set(timing, clock->time_base);
}
}  // namespace

s64 WithoutWholeFields(s64 ticks, s64 field)
{
  if (field <= 0)
    return ticks;
  const s64 half = field / 2;
  const s64 fields = (ticks >= 0 ? ticks + half : ticks - half) / field;
  return ticks - fields * field;
}

bool RunsDuringPause(const char* event_name)
{
  constexpr std::array<std::string_view, 5> NAMES{
      "SyncGPUCallback", "CPInterrupt", "SetTokenFinish", "GPUSleeper", "invalidateEmulatedCache"};
  return std::ranges::find(NAMES, std::string_view(event_name)) != NAMES.end();
}

bool Enabled()
{
  return RollbackSwitch("YG_PAUSE_DEVICES", &Orca::Profile::pause_devices) == 1 &&
         GameplayOnlyEnabled() && FileLoadHoldLayout().has_value();
}

u64 DiscTicks(Core::System& system)
{
  const auto& timing = system.GetCoreTiming();
  return Enabled() ? Read(timing) - s_disc_lag : timing.GetTicks();
}

void OnBoundary(const Core::CPUThreadGuard& guard)
{
  if (!Enabled())
    return;
  s_hold = s_next_hold;
  s_next_hold = {};
  if (s_pause.active)
    NextFrame(guard.GetSystem());
  const u32 wait = FileLoadHoldLayout()->wait_for_retrace;
  if (HLE::GetHookByAddress(wait) != 0 || !PowerPC::MMU::HostIsRAMAddress(guard, wait) ||
      PowerPC::MMU::HostRead<u32>(guard, wait) != WAIT_WORD)
  {
    return;
  }
  HLE::Patch(guard.GetSystem(), wait, "OrcaRetraceWait");
}

void OnRetraceWait(const Core::CPUThreadGuard& guard)
{
  if (!s_pause.active)
    return;
  auto& ppc = guard.GetSystem().GetPPCState();
  ppc.pc = ppc.npc = LR(ppc);
  HLE::g_leave_block_after_hook = 1;
}

void Begin(Core::System& system, s64 frame)
{
  if (!Enabled() || HLE::GetHookByAddress(FileLoadHoldLayout()->wait_for_retrace) == 0)
    return;
  s_frame = frame;
  if (s_pause.active)
    return;
  s_live_hold = s_hold;
  StartPause(system, Read(system.GetCoreTiming()));
}

void OnSave(Core::System& system, s64 frame)
{
  if (!Enabled() || frame < 0)
    return;
  if (!s_pause.active)
    s_clocks[frame % s_clocks.size()] = {frame, Read(system.GetCoreTiming()), s_hold};
}

void End(Core::System& system, const char* why)
{
  s_hold_in_pause = false;
  if (!s_pause.active)
    return;
  // Back at the frame the load was made in, which may not have been saved yet.
  if (!why && !Find(s_frame))
  {
    s_pause.time_base += (s_hold.fields - s_live_hold.fields) * FieldTicks(system);
    if (s_hold.fields != 0 && s_hold.fields == s_live_hold.fields)
      system.GetDVDInterface().SetReadBuffer(s_live_disc);
  }
  PutBack(system);
  if (why && ++s_early_ends <= 20)
  {
    const auto& ppc = system.GetPPCState();
    WARN_LOG_FMT(ROLLBACK, "Device pause ended early: {} (pc {:08x}, lr {:08x})", why, ppc.pc,
                 LR(ppc));
  }
}

void Forget(Core::System& system)
{
  system.GetCoreTiming().DropAsideEvents();
  s_pause = {};
  s_hold_in_pause = false;
  s_disc_lag = 0;
}

void OnStuck(Core::System& system)
{
  End(system, "a frame waits for a device");
}

void HoldStarted(Core::System& system)
{
  if (!Enabled())
    return;
  auto& timing = system.GetCoreTiming();
  auto& disc = system.GetDVDInterface();
  s_next_hold = {0, Read(timing), disc.GetReadBuffer()};
  s_hold_in_pause = s_pause.active;
  if (!s_pause.active)
  {
    s_hold_ticks = timing.GetTicks();
    return;
  }
  s_live_disc = disc.GetReadBuffer();
  // The same load as in the frame's first run takes the same time.
  const FrameClock* const clock = Find(s_frame + 1);
  if (const Hold& first = clock ? clock->hold : s_live_hold; first.fields != 0)
  {
    s_next_hold = {0, first.time_base, first.disc};
    disc.SetReadBuffer(s_next_hold.disc);
  }
  PutBack(system);
  s_disc_lag = Read(timing) - s_next_hold.time_base;
  s_hold_ticks = timing.GetTicks();
}

void HoldReleased(Core::System& system)
{
  if (!Enabled())
    return;
  const s64 field = FieldTicks(system);
  const s64 ran = static_cast<s64>(system.GetCoreTiming().GetTicks() - s_hold_ticks);
  const s64 rest = WithoutWholeFields(ran, field);
  s_next_hold.fields = field > 0 ? (ran - rest) / field : 0;
  s_disc_lag = 0;
  if (!s_hold_in_pause)
    return;
  s_hold_in_pause = false;
  // The devices ran for the load, which cannot be undone. Keep the clock's place in the video field
  // and take the whole fields out: NextFrame counts those the frame's first run did not have.
  StartPause(system, s_pause.time_base + rest);
}

bool TakePadsDue()
{
  const bool due = s_pads_due;
  s_pads_due = s_pause.active;
  return due;
}
}  // namespace Rollback::DevicePause
