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

// A reading of the time base: its value and the CPU ticks since it last changed.
struct TimeBase
{
  u64 value = 0;
  u64 ticks = 0;
};

struct Pause
{
  bool active = false;
  // Interrupted by a file load.
  bool held = false;
  u64 ticks = 0;
  TimeBase time_base;
  // The decrementer as the load found it.
  u32 dec_value = 0;
  u64 dec_ticks = 0;
};
Pause s_pause;
bool s_pads_due = false;
u32 s_early_ends = 0;

struct FrameClock
{
  s64 frame = -1;
  TimeBase time_base;
};
// The time base at the start of each recent frame's first run. More than any rollback goes back.
std::array<FrameClock, 64> s_first_runs;

TimeBase Read(const CoreTiming::CoreTimingManager& timing)
{
  const u64 elapsed = timing.GetTicks() - timing.GetFakeTBStartTicks();
  return {timing.GetFakeTBStartValue() + elapsed / SystemTimers::TIMER_RATIO,
          elapsed % SystemTimers::TIMER_RATIO};
}

void Set(CoreTiming::CoreTimingManager& timing, const TimeBase& time_base)
{
  timing.SetFakeTBStartValue(time_base.value);
  timing.SetFakeTBStartTicks(timing.GetTicks() - time_base.ticks);
}

s64 FieldTicks(Core::System& system)
{
  return system.GetVideoInterface().GetTicksPerField();
}

void StartPause(Core::System& system, const TimeBase& time_base)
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

void OnBoundary(const Core::CPUThreadGuard& guard)
{
  if (!Enabled())
    return;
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

void Begin(Core::System& system)
{
  if (s_pause.active || !Enabled() ||
      HLE::GetHookByAddress(FileLoadHoldLayout()->wait_for_retrace) == 0)
  {
    return;
  }
  StartPause(system, Read(system.GetCoreTiming()));
}

void OnSave(Core::System& system, s64 frame)
{
  if (!Enabled() || frame < 0)
    return;
  auto& timing = system.GetCoreTiming();
  FrameClock& clock = s_first_runs[frame % s_first_runs.size()];
  if (!s_pause.active)
  {
    clock = {frame, Read(timing)};
    return;
  }
  timing.SetAsideLimit(STUCK_FIELDS * FieldTicks(system));
  if (clock.frame == frame)
    Set(timing, clock.time_base);
}

void End(Core::System& system, const char* why)
{
  s_pause.held = false;
  if (!s_pause.active)
    return;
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
}

void OnStuck(Core::System& system)
{
  End(system, "a frame waits for a device");
}

void HoldStarted(Core::System& system)
{
  s_pause.held = s_pause.active;
  if (s_pause.active)
    PutBack(system);
}

void HoldReleased(Core::System& system)
{
  if (!s_pause.held)
    return;
  // The devices ran for the load, which cannot be undone. Keep the clock's place in the video field
  // and take the whole fields out, as on a machine that did not run these frames again.
  auto& timing = system.GetCoreTiming();
  const s64 ran = static_cast<s64>(timing.GetTicks() - s_pause.ticks);
  const s64 ticks =
      static_cast<s64>(s_pause.time_base.ticks) + WithoutWholeFields(ran, FieldTicks(system));
  // Floor division: the rest of a field can be negative.
  const s64 ratio = SystemTimers::TIMER_RATIO;
  const s64 whole = ticks >= 0 ? ticks / ratio : -((-ticks + ratio - 1) / ratio);
  StartPause(system, {s_pause.time_base.value + whole, static_cast<u64>(ticks - whole * ratio)});
}

bool TakePadsDue()
{
  const bool due = s_pads_due;
  s_pads_due = s_pause.active;
  return due;
}
}  // namespace Rollback::DevicePause
