// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/FileLoadHold.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <utility>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/DevicePause.h"
#include "Core/Rollback/GameplayRegions.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Rollback::FileLoadHold
{
namespace
{
std::optional<u32> Field(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  if (it == o.end())
    return std::nullopt;
  if (it->second.is<double>())
    return static_cast<u32>(it->second.get<double>());
  if (!it->second.is<std::string>())
    return std::nullopt;
  const std::string& s = it->second.get<std::string>();
  char* end = nullptr;
  const unsigned long value = std::strtoul(s.c_str(), &end, 0);
  if (end == s.c_str() || *end != '\0' || value > 0xFFFFFFFFul)
    return std::nullopt;
  return static_cast<u32>(value);
}

bool IsGameAddress(u32 address)
{
  return address >= 0x80000000u && address < 0x81800000u;
}

// The registers a hold keeps: VIWaitForRetrace and the threads that run while the main thread
// sleeps may change any of them, and the frame hook sits in the middle of the game's frame loop.
struct Registers
{
  std::array<u32, 32> gpr;
  std::array<PowerPC::PairedSingle, 32> ps;
  PowerPC::ConditionRegister cr;
  u32 fpscr;
  u32 lr;
  u32 ctr;
  u8 xer_ca;
  u8 xer_so_ov;
  u16 xer_stringctrl;
};

Registers Keep(const PowerPC::PowerPCState& ppc)
{
  Registers r;
  std::copy(std::begin(ppc.gpr), std::end(ppc.gpr), r.gpr.begin());
  std::copy(std::begin(ppc.ps), std::end(ppc.ps), r.ps.begin());
  r.cr = ppc.cr;
  r.fpscr = ppc.fpscr.Hex;
  r.lr = LR(ppc);
  r.ctr = CTR(ppc);
  r.xer_ca = ppc.xer_ca;
  r.xer_so_ov = ppc.xer_so_ov;
  r.xer_stringctrl = ppc.xer_stringctrl;
  return r;
}

void PutBack(const Registers& r, PowerPC::PowerPCState& ppc)
{
  std::copy(r.gpr.begin(), r.gpr.end(), std::begin(ppc.gpr));
  std::copy(r.ps.begin(), r.ps.end(), std::begin(ppc.ps));
  ppc.cr = r.cr;
  ppc.fpscr.Hex = r.fpscr;
  LR(ppc) = r.lr;
  CTR(ppc) = r.ctr;
  ppc.xer_ca = r.xer_ca;
  ppc.xer_so_ov = r.xer_so_ov;
  ppc.xer_stringctrl = r.xer_stringctrl;
}

struct State
{
  Machine machine{HOLD_LIMIT_WAITS};
  Registers registers{};
  std::chrono::steady_clock::time_point started;
  std::string requests;
  std::optional<std::string> failure;
};

State& TheState()
{
  static State state;
  return state;
}

std::atomic<bool> s_holding{false};

// The file thread's sleep ends at the hold's start, as a normal wake for it; the same rule on every
// pass and every machine.
void WakeFileThread(const Core::CPUThreadGuard& guard, const Layout::Wake& wake)
{
  auto& system = guard.GetSystem();
  const auto read32 = [&guard](u32 a) -> std::optional<u32> {
    return PowerPC::MMU::HostIsRAMAddress(guard, a) ?
               std::optional<u32>(PowerPC::MMU::HostRead<u32>(guard, a)) :
               std::nullopt;
  };
  const auto write32 = [&guard](u32 a, u32 v) { PowerPC::MMU::HostWrite<u32>(guard, v, a); };
  const s64 bias = static_cast<s64>(PowerPC::MMU::HostRead<u64>(guard, wake.system_time_bias));
  const s64 now = static_cast<s64>(system.GetSystemTimers().GetFakeTimeBase()) + bias;
  if (!MoveAlarmToNow(wake, now, read32, write32))
    return;
  // At the queue's head, the decrementer is what fires it: make it fire at once.
  if (PowerPC::MMU::HostRead<u32>(guard, wake.queue_head) == wake.alarm)
  {
    system.GetPPCState().spr[SPR_DEC] = 0;
    system.GetSystemTimers().DecrementerSet();
  }
}
}  // namespace

std::optional<Layout> ParseLayout(const picojson::value& block)
{
  if (!block.is<picojson::object>())
    return std::nullopt;
  const auto& o = block.get<picojson::object>();
  Layout l;
  const std::pair<const char*, u32*> words[] = {
      {"manager", &l.manager},
      {"thread_flags", &l.thread_flags},
      {"pool", &l.pool},
      {"pool_in_use", &l.pool_in_use},
      {"pool_in_use_words", &l.pool_in_use_words},
      {"pool_requests", &l.pool_requests},
      {"slots", &l.slots},
      {"request_size", &l.request_size},
      {"request_ready", &l.request_ready},
      {"request_done", &l.request_done},
      {"request_path", &l.request_path},
      {"path_max", &l.path_max},
      {"wait_for_retrace", &l.wait_for_retrace},
  };
  for (const auto& [key, out] : words)
  {
    const auto value = Field(o, key);
    if (!value)
      return std::nullopt;
    *out = *value;
  }
  const auto may_run = Field(o, "thread_may_run");
  const auto done_bit = Field(o, "request_done_bit");
  if (!may_run || !done_bit || *may_run == 0 || *may_run > 0xFF || *done_bit == 0 ||
      *done_bit > 0xFF)
  {
    return std::nullopt;
  }
  l.thread_may_run = static_cast<u8>(*may_run);
  l.request_done_bit = static_cast<u8>(*done_bit);
  if (!IsGameAddress(l.manager) || !IsGameAddress(l.wait_for_retrace) || l.slots == 0 ||
      l.slots > 1024 || l.request_size == 0 || l.path_max > 256)
  {
    return std::nullopt;
  }
  if (const auto it = o.find("wake"); it != o.end())
  {
    if (!it->second.is<picojson::object>())
      return std::nullopt;
    const auto& w = it->second.get<picojson::object>();
    Layout::Wake wake;
    const std::pair<const char*, u32*> wake_words[] = {
        {"queue_head", &wake.queue_head},   {"queue_tail", &wake.queue_tail},
        {"alarm", &wake.alarm},             {"thread", &wake.thread},
        {"alarm_tag", &wake.alarm_tag},     {"alarm_fire", &wake.alarm_fire},
        {"alarm_prev", &wake.alarm_prev},   {"alarm_next", &wake.alarm_next},
        {"system_time_bias", &wake.system_time_bias},
    };
    for (const auto& [key, out] : wake_words)
    {
      const auto value = Field(w, key);
      if (!value)
        return std::nullopt;
      *out = *value;
    }
    if (!IsGameAddress(wake.queue_head) || !IsGameAddress(wake.queue_tail) ||
        !IsGameAddress(wake.alarm) || !IsGameAddress(wake.system_time_bias))
    {
      return std::nullopt;
    }
    l.wake = wake;
  }
  if (const auto it = o.find("finish"); it != o.end())
  {
    if (!it->second.is<picojson::object>())
      return std::nullopt;
    const auto& f = it->second.get<picojson::object>();
    Layout::Finish finish;
    const std::pair<const char*, u32*> finish_words[] = {
        {"start", &finish.start}, {"start_word", &finish.start_word},
        {"done", &finish.done},   {"done_word", &finish.done_word},
        {"sleep", &finish.sleep}, {"mark", &finish.mark},
    };
    for (const auto& [key, out] : finish_words)
    {
      const auto value = Field(f, key);
      if (!value)
        return std::nullopt;
      *out = *value;
    }
    if (!IsGameAddress(finish.start) || !IsGameAddress(finish.done) ||
        !IsGameAddress(finish.sleep) || finish.mark == 0 || finish.mark >= l.request_size)
    {
      return std::nullopt;
    }
    l.finish = finish;
  }
  return l;
}

std::optional<s64> MoveAlarmToNow(const Layout::Wake& w, s64 now, const Read32& read32,
                                  const Write32& write32)
{
  const auto r32 = [&](u32 a) { return read32(a).value_or(0); };
  const auto fire_of = [&](u32 alarm) {
    return static_cast<s64>((u64{r32(alarm + w.alarm_fire)} << 32) | r32(alarm + w.alarm_fire + 4));
  };
  // Only an alarm that is in the queue and belongs to the sleeping file thread.
  bool queued = false;
  int count = 0;
  for (u32 a = r32(w.queue_head); a && count < 256; a = r32(a + w.alarm_next), ++count)
    queued |= a == w.alarm;
  if (!queued || r32(w.alarm + w.alarm_tag) != w.thread)
    return std::nullopt;
  const s64 was = fire_of(w.alarm);
  // Out of the queue.
  const u32 prev = r32(w.alarm + w.alarm_prev);
  const u32 next = r32(w.alarm + w.alarm_next);
  write32(prev ? prev + w.alarm_next : w.queue_head, next);
  write32(next ? next + w.alarm_prev : w.queue_tail, prev);
  // Fire now, and back in after every alarm that fires no later.
  write32(w.alarm + w.alarm_fire, static_cast<u32>(static_cast<u64>(now) >> 32));
  write32(w.alarm + w.alarm_fire + 4, static_cast<u32>(now));
  u32 after = 0;
  u32 before = r32(w.queue_head);
  for (count = 0; before && fire_of(before) <= now && count < 256; ++count)
  {
    after = before;
    before = r32(before + w.alarm_next);
  }
  write32(w.alarm + w.alarm_prev, after);
  write32(w.alarm + w.alarm_next, before);
  write32(after ? after + w.alarm_next : w.queue_head, w.alarm);
  write32(before ? before + w.alarm_prev : w.queue_tail, w.alarm);
  return was - now;
}

std::optional<std::vector<u32>> PendingRequests(const Layout& layout, const Read32& read32,
                                                const Read8& read8)
{
  const auto manager = read32(layout.manager);
  const auto pool = manager && *manager ? read32(*manager + layout.pool) : std::nullopt;
  const auto in_use = pool && *pool ? read32(*pool + layout.pool_in_use) : std::nullopt;
  const auto requests = pool && *pool ? read32(*pool + layout.pool_requests) : std::nullopt;
  if (!in_use || !*in_use || !requests || !*requests)
    return std::nullopt;
  std::vector<u32> pending;
  for (u32 slot = 0; slot < layout.slots; ++slot)
  {
    const auto bits = read32(*in_use + layout.pool_in_use_words + 4 * (slot / 32));
    if (!bits)
      return std::nullopt;
    if (!((*bits >> (slot % 32)) & 1))
      continue;
    const u32 request = *requests + slot * layout.request_size;
    const auto ready = read32(request + layout.request_ready);
    const auto done = read8(request + layout.request_done);
    if (!ready || !done)
      return std::nullopt;
    if (((*ready >> 12) & 0xFF) == 1 || (*done & layout.request_done_bit))
      continue;
    pending.push_back(request);
  }
  return pending;
}

bool MayEndHold(int waits)
{
  return waits >= HOLD_LENGTHS.back() ||
         std::find(HOLD_LENGTHS.begin(), HOLD_LENGTHS.end(), waits) != HOLD_LENGTHS.end();
}

Action Machine::Step(bool active, bool pending, bool back_from_wait)
{
  if (m_holding && back_from_wait)
  {
    ++m_waits;
    if (!pending && (!m_fixed_lengths || MayEndHold(m_waits)))
    {
      m_holding = false;
      return Action::Release;
    }
    if (pending && m_waits >= m_limit)
    {
      m_holding = false;
      m_given_up = true;
      m_parked = false;
      return Action::GiveUp;
    }
    return Action::Wait;
  }
  // A hold whose wait did not come back (emulation restarted) is dropped.
  m_holding = false;
  if (!active)
    m_given_up = false;
  if (!active || m_given_up)
  {
    if (!m_parked)
      return Action::None;
    m_parked = false;
    return Action::Run;
  }
  m_parked = true;
  if (!pending)
    return Action::Park;
  m_holding = true;
  m_waits = 0;
  return Action::StartHold;
}

void Machine::Loaded(bool parked_in_ram)
{
  if (parked_in_ram)
    m_parked = true;
}

bool Enabled()
{
  static const bool switched_on = [] {
    const char* v = std::getenv("YG_FILE_HOLD");
    return !(v && v[0] == '0');
  }();
  // A hold returns to the frame hook, so it needs the profile's.
  const Orca::Profile* profile = Orca::ActiveProfile();
  return switched_on && GameplayOnlyEnabled() && profile && profile->frame_hook &&
         FileLoadHoldLayout().has_value();
}

bool OnBoundary(const Core::CPUThreadGuard& guard)
{
  if (!Enabled())
    return false;
  const u32 hook = *Orca::ActiveProfile()->frame_hook;
  const Layout layout = *FileLoadHoldLayout();
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  State& s = TheState();

  const auto read32 = [&guard](u32 a) -> std::optional<u32> {
    return PowerPC::MMU::HostIsRAMAddress(guard, a) ?
               std::optional<u32>(PowerPC::MMU::HostRead<u32>(guard, a)) :
               std::nullopt;
  };
  const auto read8 = [&guard](u32 a) -> std::optional<u8> {
    return PowerPC::MMU::HostIsRAMAddress(guard, a) ?
               std::optional<u8>(PowerPC::MMU::HostRead<u8>(guard, a)) :
               std::nullopt;
  };
  const auto pending = PendingRequests(layout, read32, read8);
  // A match with gameplay-only snapshots only: outside one the manager's pool may not exist yet,
  // and with whole-machine snapshots (vanilla Brawl) a rollback restores the file thread too.
  const bool active =
      pending && Orca::SessionActive() && IsMatchLive(system) && GameplaySetApplies(system);
  // A failure no session step took (the session had already ended) is not for a later one.
  if (!active)
    s.failure.reset();
  // A wait returns to the hook with the stack pointer it left with.
  const bool back_from_wait = s.machine.Holding() && ppc.gpr[1] == s.registers.gpr[1];
  if (s.machine.Holding() && !back_from_wait)
  {
    s_holding.store(false, std::memory_order_relaxed);
    WARN_LOG_FMT(ROLLBACK, "File load hold dropped: its wait did not come back");
  }
  const int frame = static_cast<int>(CurrentMeleeGameFrame(system));
  s.machine.SetFixedLengths(DevicePause::Enabled());
  const Action action = s.machine.Step(active, pending && !pending->empty(), back_from_wait);

  const auto manager = read32(layout.manager);
  const u32 flags_at = manager.value_or(0) + layout.thread_flags;
  const auto set_thread = [&](bool may_run) {
    if (!manager || !*manager)
      return;
    const u8 flags = PowerPC::MMU::HostRead<u8>(guard, flags_at);
    const u8 want = may_run ? (flags | layout.thread_may_run) : (flags & ~layout.thread_may_run);
    if (want != flags)
      PowerPC::MMU::HostWrite<u8>(guard, want, flags_at);
  };
  const auto wait_one_video_frame = [&] {
    set_thread(true);
    ppc.pc = ppc.npc = layout.wait_for_retrace;
    LR(ppc) = hook;
    // The JIT leaves the compiled block for npc after this hook.
    HLE::g_leave_block_after_hook = 1;
  };
  const auto finish = [&](const char* how) {
    PutBack(s.registers, ppc);
    ppc.pc = ppc.npc = hook;
    DevicePause::HoldReleased(system);
    s_holding.store(false, std::memory_order_relaxed);
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s.started)
            .count();
    NOTICE_LOG_FMT(ROLLBACK, "File load hold at game frame {}: {} after {} video frames, {:.2f} ms{}",
                   frame, how, s.machine.Waits(), ms, s.requests);
  };

  switch (action)
  {
  case Action::None:
    return false;
  case Action::Park:
    set_thread(false);
    return false;
  case Action::Run:
    set_thread(true);
    // Its sleep dates from its last hold, which a machine that rolled back ran more than once.
    if (layout.wake && DevicePause::Enabled())
      WakeFileThread(guard, *layout.wake);
    return false;
  case Action::StartHold:
  {
    DevicePause::HoldStarted(system);
    s.registers = Keep(ppc);
    s.started = std::chrono::steady_clock::now();
    s.requests.clear();
    for (const u32 request : *pending)
    {
      std::string path;
      for (u32 i = 0; i < layout.path_max; ++i)
      {
        const auto c = read8(request + layout.request_path + i);
        if (!c || *c == 0)
          break;
        path.push_back(static_cast<char>(*c));
      }
      s.requests += fmt::format(" [{}]", path);
    }
    s_holding.store(true, std::memory_order_relaxed);
    if (layout.wake)
      WakeFileThread(guard, *layout.wake);
    wait_one_video_frame();
    return true;
  }
  case Action::Wait:
    wait_one_video_frame();
    return true;
  case Action::Release:
    set_thread(false);
    finish(IsResimulating() ? "done (re-run)" : "done");
    return false;
  case Action::GiveUp:
    set_thread(true);
    finish("GAVE UP, the read did not finish");
    s.failure = fmt::format("A file load did not finish in {} video frames (game frame {})",
                            HOLD_LIMIT_WAITS, frame);
    ERROR_LOG_FMT(ROLLBACK, "{}: the session ends", *s.failure);
    return false;
  }
  return false;
}

void OnLoaded(Core::System& system)
{
  if (!Enabled() || !IsMatchLive(system) || !GameplaySetApplies(system))
    return;
  // In a live match the hold parks the thread at every boundary, so a clear run bit here is its own.
  const Layout layout = *FileLoadHoldLayout();
  auto& memory = system.GetMemory();
  const u32 manager = memory.Read_U32(layout.manager);
  if (manager)
  {
    const u8 flags = memory.Read_U8(manager + layout.thread_flags);
    TheState().machine.Loaded(!(flags & layout.thread_may_run));
  }
}

bool Holding()
{
  return s_holding.load(std::memory_order_relaxed);
}

void DropHold()
{
  if (!Holding())
    return;
  TheState().machine = Machine{HOLD_LIMIT_WAITS};
  s_holding.store(false, std::memory_order_relaxed);
}

std::optional<std::string> TakeFailure()
{
  return std::exchange(TheState().failure, std::nullopt);
}
}  // namespace Rollback::FileLoadHold
