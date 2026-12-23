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
// A request's mark is the video field it began in, modulo this, plus 1.
constexpr s64 MARKS = 255;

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
  s_pause.active = false;
  timing.PutEventsBack();
  Set(timing, s_pause.time_base);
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
    }
    s_pause.time_base += ticks;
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
         GameplayOnlyEnabled() && FileLoadHoldLayout().has_value() &&
         FileLoadHoldLayout()->finish.has_value();
}

s64 FileDoneAt(s64 start_field, s64 now, s64 field)
{
  s64 at = (start_field + 1) * field + field / 2;
  // A little late is on time: the thread's own sleep ends just after.
  while (at + field / 8 < now)
    at += field;
  return at;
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
  const FileLoadHold::Layout::Finish finish = *FileLoadHoldLayout()->finish;
  if (PowerPC::MMU::HostRead<u32>(guard, finish.start) == finish.start_word &&
      PowerPC::MMU::HostRead<u32>(guard, finish.done) == finish.done_word)
  {
    HLE::Patch(guard.GetSystem(), finish.start, "OrcaFileStart");
    HLE::Patch(guard.GetSystem(), finish.done, "OrcaFileDone");
  }
  else
  {
    WARN_LOG_FMT(ROLLBACK, "Device pause: the game's file thread has other code than expected, so "
                           "file loads keep their own timing");
  }
}

void OnFileStart(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  const FileLoadHold::Layout::Finish finish = *FileLoadHoldLayout()->finish;
  const u32 mark = system.GetPPCState().gpr[4] + finish.mark;
  // The byte that ends a path of the greatest length. Nothing else reads it.
  if (PowerPC::MMU::HostRead<u8>(guard, mark - 1) != 0)
    return;
  const u64 field = system.GetCoreTiming().GetTicks() / FieldTicks(system);
  PowerPC::MMU::HostWrite<u8>(guard, static_cast<u8>(field % MARKS + 1), mark);
}

void OnFileDone(const Core::CPUThreadGuard& guard)
{
  // The game stands still for a hold, which has its own fixed lengths.
  if (FileLoadHold::Holding())
    return;
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  const FileLoadHold::Layout::Finish finish = *FileLoadHoldLayout()->finish;
  const s64 field = FieldTicks(system);
  const s64 now = static_cast<s64>(system.GetCoreTiming().GetTicks());
  // 0: no mark, as for the request under way when the hooks landed.
  const s64 mark = PowerPC::MMU::HostRead<u8>(guard, ppc.gpr[31] + finish.mark);
  const s64 fields = mark == 0 ? 0 : (now / field % MARKS + 1 - mark + MARKS) % MARKS;
  const s64 at = FileDoneAt(now / field - fields, now, field);
  if (at <= now)
    return;
  // The thread sleeps until then, and comes back here.
  const u64 sleep = static_cast<u64>(at - now) / SystemTimers::TIMER_RATIO + 1;
  ppc.gpr[3] = static_cast<u32>(sleep >> 32);
  ppc.gpr[4] = static_cast<u32>(sleep);
  LR(ppc) = finish.done;
  ppc.pc = ppc.npc = finish.sleep;
  HLE::g_leave_block_after_hook = 1;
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

void NoteFrame(Core::System& system, s64 frame)
{
  if (!Enabled() || frame < 0 || s_pause.active)
    return;
  // Later frames are from before a load, or from a session before this one.
  for (FrameClock& clock : s_clocks)
  {
    if (clock.frame > frame)
      clock = {};
  }
  s_clocks[frame % s_clocks.size()] = {frame, Read(system.GetCoreTiming()), s_hold};
}

bool Active()
{
  return s_pause.active;
}

void End(Core::System& system, const char* why)
{
  s_hold_in_pause = false;
  if (!s_pause.active)
    return;
  // Back at the frame the load was made in, which may not have been saved yet.
  if (!why && !Find(s_frame))
    s_pause.time_base += (s_hold.fields - s_live_hold.fields) * FieldTicks(system);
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
}

void Reset()
{
  s_pause = {};
  s_pads_due = false;
  s_clocks.fill({});
  s_frame = -1;
  s_hold = {};
  s_next_hold = {};
  s_live_hold = {};
  s_hold_in_pause = false;
}

void OnStuck(Core::System& system)
{
  End(system, "a frame waits for a device");
}

void HoldStarted(Core::System& system)
{
  if (!Enabled())
    return;
  s_next_hold = {};
  s_hold_in_pause = s_pause.active;
  if (s_pause.active)
    PutBack(system);
  s_hold_ticks = system.GetCoreTiming().GetTicks();
}

void HoldReleased(Core::System& system)
{
  if (!Enabled())
    return;
  const s64 field = FieldTicks(system);
  const s64 ran = static_cast<s64>(system.GetCoreTiming().GetTicks() - s_hold_ticks);
  const s64 rest = WithoutWholeFields(ran, field);
  s_next_hold.fields = field > 0 ? (ran - rest) / field : 0;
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
