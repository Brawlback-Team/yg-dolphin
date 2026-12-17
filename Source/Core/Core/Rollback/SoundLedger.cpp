// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/SoundLedger.h"

#include <algorithm>
#include <array>
#include <string_view>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/HLE/HLE.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/GameplayRegions.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"

namespace Rollback
{
void SoundLedger::BeginFrame(int frame)
{
  // The frame that just ran is over: what only its earlier run started should not be heard.
  for (const Start& start : m_last_run)
    m_stops.push_back(start.number);
  m_last_run.clear();
  m_frame = frame;
  if (const auto it = m_starts.find(frame); it != m_starts.end())
  {
    m_last_run = std::move(it->second);
    m_starts.erase(it);
  }
  m_starts.erase(m_starts.begin(), m_starts.lower_bound(frame - m_keep_frames));
}

void SoundLedger::SoundRewound(int frame)
{
  m_starts.erase(m_starts.lower_bound(frame), m_starts.end());
  m_last_run.clear();
  // Numbers are given out again from the restored counter.
  m_stops.clear();
}

void SoundLedger::Clear()
{
  m_starts.clear();
  m_last_run.clear();
  m_stops.clear();
  m_frame = -1;
}

void SoundLedger::Started(const Request& request, u32 number)
{
  if (m_frame >= 0)
    m_starts[m_frame].push_back({request, number});
}

std::optional<u32> SoundLedger::TakeStop()
{
  if (m_stops.empty())
    return std::nullopt;
  const u32 number = m_stops.front();
  m_stops.erase(m_stops.begin());
  ++m_stopped;
  return number;
}

namespace GuestSounds
{
namespace
{
// sndSystem (Brawl NTSC, the same in P+). The three functions that start a sound take the system in
// r3, the sound's id in r4 and its owner in r5, and return its number or -1.
constexpr u32 PLAY = 0x800742B0, PLAY_EXIT = 0x80074DD4, PLAY_FRAME = 0x90;
constexpr u32 PLAY_FOR_OWNER = 0x80074EF8, PLAY_FOR_OWNER_EXIT = 0x800754D0,
              PLAY_FOR_OWNER_FRAME = 0x70;
constexpr u32 PREPARE = 0x800754E8, PREPARE_EXIT = 0x80075818, PREPARE_FRAME = 0x60;
constexpr u32 UPDATE = 0x800737E4;
// stopSE(system, number, fade): does nothing for a number the system no longer knows.
constexpr u32 STOP = 0x80075F1C;
// A short fade, so a stop in the middle of a wave does not click.
constexpr u32 STOP_FADE = 3;
// The table of playing sounds: a number's low byte is its entry, which holds the number.
constexpr u32 TABLE_NUMBER = 0x2D8, TABLE_STRIDE = 0x20, TABLE_ENTRIES = 32;
constexpr u32 NO_SOUND = 0xFFFFFFFF;

struct Site
{
  u32 address;
  u32 word;  // the game's instruction there
  std::string_view hook;
};
constexpr std::array<Site, 7> SITES{{
    {PLAY, 0x9421FF70, "OrcaSoundPlay"},
    {PLAY_FOR_OWNER, 0x9421FF90, "OrcaSoundPlayForOwner"},
    {PREPARE, 0x9421FFA0, "OrcaSoundPrepare"},
    {PLAY_EXIT, 0x39610090, "OrcaSoundStarted"},
    {PLAY_FOR_OWNER_EXIT, 0x39610070, "OrcaSoundStarted"},
    {PREPARE_EXIT, 0x39610060, "OrcaSoundStarted"},
    {UPDATE, 0x9421FF50, "OrcaSoundUpdate"},
}};
constexpr u32 STOP_WORD = 0x2C04FFFF;

// The start under way, from a function's entry to its exit.
struct Call
{
  SoundLedger::Request request;
  u32 exit_sp = 0;
};
std::optional<Call> s_call;

// The registers sndSystem::update was called with, while stops run ahead of it.
struct UpdateCall
{
  std::array<u32, 13> gpr{};
  std::array<PowerPC::PairedSingle, 14> ps{};
  u32 lr = 0;
};
std::optional<UpdateCall> s_update;

SoundLedger* ActiveLedger()
{
  RingPort* const port = RingPort::Active();
  return port ? &port->Sounds() : nullptr;
}

void Goto(PowerPC::PowerPCState& ppc, u32 address)
{
  ppc.pc = ppc.npc = address;
  HLE::g_leave_block_after_hook = 1;
}

void OnEntry(const Core::CPUThreadGuard& guard, u32 frame_size)
{
  SoundLedger* const ledger = ActiveLedger();
  if (!ledger)
    return;
  auto& ppc = guard.GetSystem().GetPPCState();
  const u32 sound_system = ppc.gpr[3];
  const SoundLedger::Request request{ppc.gpr[4], ppc.gpr[5]};
  const auto known = [&](u32 number) {
    const u32 entry = number & 0xFF;
    const u32 address = sound_system + TABLE_NUMBER + entry * TABLE_STRIDE;
    return entry < TABLE_ENTRIES && PowerPC::MMU::HostIsRAMAddress(guard, address) &&
           PowerPC::MMU::HostRead<u32>(guard, address) == number;
  };
  if (const auto number = ledger->Reuse(request, known))
  {
    s_call.reset();
    ppc.gpr[3] = *number;
    Goto(ppc, LR(ppc));
    return;
  }
  s_call = Call{request, ppc.gpr[1] - frame_size};
}
}  // namespace

bool Install(Core::System& system)
{
  if (!GameplayOnlyEnabled())
    return false;
  const Core::CPUThreadGuard guard(system);
  const auto holds = [&](u32 address, u32 word) {
    return PowerPC::MMU::HostIsRAMAddress(guard, address) &&
           PowerPC::MMU::HostRead<u32>(guard, address) == word;
  };
  if (!holds(STOP, STOP_WORD) ||
      !std::ranges::all_of(SITES, [&](const Site& s) { return holds(s.address, s.word); }))
  {
    return false;
  }
  for (const Site& site : SITES)
  {
    if (HLE::GetHookByAddress(site.address) == 0)
      HLE::Patch(system, site.address, site.hook);
  }
  return true;
}

void OnPlay(const Core::CPUThreadGuard& guard)
{
  OnEntry(guard, PLAY_FRAME);
}

void OnPlayForOwner(const Core::CPUThreadGuard& guard)
{
  OnEntry(guard, PLAY_FOR_OWNER_FRAME);
}

void OnPrepare(const Core::CPUThreadGuard& guard)
{
  OnEntry(guard, PREPARE_FRAME);
}

void OnStarted(const Core::CPUThreadGuard& guard)
{
  const auto& ppc = guard.GetSystem().GetPPCState();
  if (!s_call || s_call->exit_sp != ppc.gpr[1])
    return;
  const Call call = *s_call;
  s_call.reset();
  SoundLedger* const ledger = ActiveLedger();
  if (ledger && ppc.gpr[3] != NO_SOUND)
    ledger->Started(call.request, ppc.gpr[3]);
}

void OnUpdate(const Core::CPUThreadGuard& guard)
{
  auto& ppc = guard.GetSystem().GetPPCState();
  SoundLedger* const ledger = ActiveLedger();
  const auto number = ledger ? ledger->TakeStop() : std::nullopt;
  if (number)
  {
    if (!s_update)
    {
      UpdateCall& call = s_update.emplace();
      std::copy_n(ppc.gpr, call.gpr.size(), call.gpr.begin());
      std::copy_n(ppc.ps, call.ps.size(), call.ps.begin());
      call.lr = LR(ppc);
    }
    // stopSE returns to update's first instruction, so this hook runs again for the next one.
    ppc.gpr[3] = s_update->gpr[3];
    ppc.gpr[4] = *number;
    ppc.gpr[5] = STOP_FADE;
    LR(ppc) = UPDATE;
    Goto(ppc, STOP);
    return;
  }
  if (!s_update)
    return;
  std::copy(s_update->gpr.begin(), s_update->gpr.end(), ppc.gpr);
  std::copy(s_update->ps.begin(), s_update->ps.end(), ppc.ps);
  LR(ppc) = s_update->lr;
  s_update.reset();
}

void Forget()
{
  s_call.reset();
  if (!s_update)
    return;
  WARN_LOG_FMT(ROLLBACK, "Sounds: the session ended while the game was stopping a sound");
  s_update.reset();
}
}  // namespace GuestSounds
}  // namespace Rollback
