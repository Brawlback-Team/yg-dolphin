// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/CssReload.h"

#include <cstddef>
#include <cstring>
#include <string_view>
#include <tuple>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/FreeSpace.h"
#include "Core/Orca/Games/Brawl/MatchBlock.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/Rollback/DevicePause.h"
#include "Core/Rollback/GameplayRegions.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/Fifo.h"

namespace Rollback::CssReload
{
Decision Step(Tracker& tracker, s64 n, const Facts& facts)
{
  Decision decision;

  // New presses this frame, on plugged seats only.
  bool new_start = false;
  std::array<u8, 4> bits{};
  std::array<u8, 4> fresh{};
  for (std::size_t seat = 0; seat < facts.pad_bits.size(); ++seat)
  {
    bits[seat] = (facts.pad_bits[seat] & WIRE_UNPLUGGED) != 0 ?
                     u8{0} :
                     static_cast<u8>(facts.pad_bits[seat] & (WIRE_A | WIRE_B | WIRE_START));
    fresh[seat] = static_cast<u8>(bits[seat] & ~tracker.held[seat]);
    new_start |= (fresh[seat] & WIRE_START) != 0;
    tracker.held[seat] = bits[seat];
    // A masked button stays masked until it is released.
    tracker.masked[seat] &= bits[seat];
  }

  switch (tracker.phase)
  {
  case Phase::Idle:
    // Not on game set alone: on the first frame of scMelee the frame counter and rule still read
    // as a finished match.
    if (facts.in_match && !facts.game_set)
    {
      // From here on the match may use gameplay-only snapshots: no image until the next reload.
      tracker.phase = Phase::InMatch;
    }
    else if (facts.on_css && tracker.in_step && new_start &&
             (tracker.last_capture < 0 || n >= tracker.last_capture + CAPTURE_GAP))
    {
      // START on the CSS: this may be the press that starts the match, so keep the CSS as it is
      // before the frame reads it.
      decision.capture = true;
      tracker.last_capture = n;
    }
    break;
  case Phase::InMatch:
    if (facts.game_set)
    {
      // The results screen follows: reload once every player has closed their panel.
      tracker.phase = Phase::Armed;
      tracker.arm_frame = n;
      tracker.results_opening = 0;
      tracker.results_page = {};
      // Only the match's human players have a panel to close (a seat sitting the match out has
      // none). Unreadable: every seat.
      bool any = false;
      for (std::size_t seat = 0; seat < bits.size(); ++seat)
      {
        tracker.results_closed[seat] = !facts.human_ports[seat];
        any |= facts.human_ports[seat];
      }
      if (!any)
        tracker.results_closed = {};
    }
    else if (!facts.in_melee_scene)
    {
      // Left without game set (quit from the pause menu), straight to the CSS: no results to wait
      // for, and the players could leave the CSS before a press would arm. Reload at once. Judged
      // by the scene, not IsInMeleeGameplay: in a Project+ ranked set the game's frame counter
      // restarts about 50 frames into scMelee, which reads as no match for a few frames.
      tracker.phase = Phase::Pressed;
      tracker.arm_frame = n;
      tracker.reload_frame = n + RELOAD_DELAY;
    }
    break;
  case Phase::Armed:
  {
    if (n < tracker.arm_frame + ARM_GUARD)
      break;
    if (facts.in_match && !facts.game_set)
    {
      // The game left the results without the presses counted here, and the next match runs: never
      // cut it off. Without a reload the checks resume, and find any peer that is out of step.
      tracker.phase = Phase::InMatch;
      break;
    }
    const bool opening = tracker.results_opening < RESULTS_OPENING_PRESSES;
    if (opening)
    {
      for (const u8 pressed : fresh)
      {
        if ((pressed & (WIRE_A | WIRE_START)) != 0)
        {
          ++tracker.results_opening;
          break;
        }
      }
    }
    // Each player's panel as Project+ pages it: A forward, B back (not past the first page; not in
    // ranked, whose results screen keeps B from the game), START or the last page closes it.
    bool all_closed = true;
    for (std::size_t seat = 0; seat < bits.size(); ++seat)
    {
      u8& page = tracker.results_page[seat];
      const u8 pressed = opening ? u8{0} : fresh[seat];
      if ((pressed & WIRE_B) != 0 && facts.results_b_counts && page > 0)
        --page;
      if ((pressed & WIRE_A) != 0)
        ++page;
      if ((pressed & WIRE_START) != 0 || page >= RESULTS_A_PRESSES)
        tracker.results_closed[seat] = true;
      const bool plugged = (facts.pad_bits[seat] & WIRE_UNPLUGGED) == 0;
      all_closed &= !plugged || tracker.results_closed[seat];
    }
    if (all_closed)
    {
      tracker.phase = Phase::Pressed;
      tracker.reload_frame = n + RELOAD_DELAY;
    }
    break;
  }
  case Phase::Pressed:
    if (n >= tracker.reload_frame)
    {
      // Without an image the peers stay apart and the checks resume: a desync then ends the
      // session as it would have without this.
      tracker.phase = Phase::Idle;
      decision.reload = facts.has_image;
      tracker.in_step = facts.has_image;
      tracker.checked_from = n + UNCHECKED_AFTER;
      // The image's CSS has never seen the press that led here: a button still held would read as
      // a new press there (an A picks the player's token back up). Hide it until released.
      if (decision.reload)
      {
        for (std::size_t seat = 0; seat < bits.size(); ++seat)
          tracker.masked[seat] = static_cast<u8>(bits[seat] & (WIRE_A | WIRE_START));
      }
    }
    break;
  }

  decision.unchecked = tracker.phase == Phase::Armed || tracker.phase == Phase::Pressed ||
                       n < tracker.checked_from;
  return decision;
}

bool StartAfresh(Orca::UX::GuestMemory& m, s64 n)
{
  namespace Fresh = Orca::UX::FreshMove;
  constexpr u32 SEED = Fresh::RNG_MENU + Fresh::RNG_SEED;
  bool done = false;
  if (m.Valid(SEED) && m.Valid(SEED + 3))
  {
    // Never 0, which ApplySeed takes as "no seed".
    const u32 seed = Fresh::RngSeed(m.Read32(SEED), static_cast<u32>(n)) | 0x80000000u;
    done = Fresh::ApplySeed(m, seed);
  }
  // Only where the patch has landed: elsewhere the word is the game's.
  if (!m.Valid(MENU_SONG_HOOK) || m.Read32(MENU_SONG_HOOK) != MENU_SONG_BRANCH ||
      !m.Valid(MENU_SONG_REQUEST))
  {
    return false;
  }
  m.Write32(MENU_SONG_REQUEST, 1);
  return done;
}

bool HoldsJoins(const Tracker& tracker)
{
  return tracker.phase == Phase::Armed || tracker.phase == Phase::Pressed;
}

namespace
{
// Orca's match block (set score, character order, steps) is the session's own record, not the
// game's: it carries over the reload. MEM1 physical = virtual & 0x01FFFFFF.
constexpr Orca::UX::FreeSpace::Range KEPT_RANGE = Orca::UX::FreeSpace::kMatchBlock;
constexpr u32 MEM1_PHYSICAL_MASK = 0x01FFFFFFu;

// MaskedButtons, set by the active Reloader at each frame start. CPU thread only.
std::array<u16, 4> s_masked{};

// A ranked queue room's match (the match block's header says so; friends rooms and solo play have
// none).
bool IsRankedMatch(const Memory::MemoryManager& memory)
{
  namespace B = Orca::UX::MatchBlock;
  return memory.Read_U32(B::MAGIC) == B::MAGIC_VALUE &&
         memory.Read_U8(B::VERSION) == B::VERSION_VALUE &&
         memory.Read_U8(B::MODE) == static_cast<u8>(B::Mode::Ranked);
}

void SyncGpu(Core::System& system)
{
  // As RingPort::Save: in dual core the video thread must finish the FIFO first. Next-gen dual
  // core is fine, since Capture writes a full state.
  if (system.IsDualCoreMode() && !system.GetFifo().DualCoreNG())
    system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other, true);
}
}  // namespace

Reloader::Reloader(Core::System& system, s64 reach) : m_system(system), m_reach(reach)
{
}

Reloader::~Reloader()
{
  s_masked = {};
}

u16 MaskedButtons(int port)
{
  return port >= 0 && port < static_cast<int>(s_masked.size()) ? s_masked[port] : u16{0};
}

std::string KeyPart()
{
  const auto set = Orca::GetEnv("YG_CSS_RELOAD");
  if (set == "0")
    return "|cssreload=0";
  // The default without DevicePause.
  return set == "1" && DevicePause::Enabled() ? "|cssreload=1" : "";
}

Saved Reloader::Save() const
{
  Saved saved;
  saved.tracker = m_tracker;
  if (!m_images.empty())
    std::tie(saved.image_frame, saved.image) = m_images.back();
  return saved;
}

void Reloader::Load(const Saved& saved)
{
  m_tracker = saved.tracker;
  m_last = -1;
  m_before.clear();
  m_unchecked.clear();
  m_images.clear();
  if (saved.image)
    m_images.emplace_back(saved.image_frame, saved.image);
}

bool Reloader::Wanted()
{
  if (Orca::GetEnv("YG_CSS_RELOAD") == "0" || !GameplayOnlyEnabled())
    return false;
  // With it the peers stay in step after a match, and the game keeps its results (the crown).
  if (DevicePause::Enabled() && Orca::GetEnv("YG_CSS_RELOAD") != "1")
    return false;
  const Orca::Profile* profile = Orca::ActiveProfile();
  return profile && profile->game_id == "PPLUS321";
}

bool Reloader::BeforeFrame(s64 n, const std::array<u8, 4>& pad_bits)
{
  // Re-running frame n: start from the tracker as it was before n's first step.
  if (n <= m_last)
    Rewound(n);
  m_before[n] = m_tracker;
  while (!m_before.empty() && m_before.begin()->first < n - m_reach)
    m_before.erase(m_before.begin());
  m_last = n;

  Facts facts;
  facts.in_match = IsInMeleeGameplay(m_system, 30);
  facts.game_set = IsGameSet(m_system);
  facts.on_css = IsOnCharacterSelect(m_system);
  facts.in_melee_scene = IsInMeleeScene(m_system);
  facts.results_b_counts = !IsRankedMatch(m_system.GetMemory());
  facts.human_ports = HumanPortsInMatch(m_system);
  facts.has_image = !m_images.empty();
  facts.pad_bits = pad_bits;
  const Decision decision = Step(m_tracker, n, facts);

  for (std::size_t seat = 0; seat < s_masked.size(); ++seat)
  {
    const u8 masked = m_tracker.masked[seat];
    s_masked[seat] = static_cast<u16>(((masked & WIRE_A) != 0 ? PAD_BUTTON_A : 0) |
                                      ((masked & WIRE_START) != 0 ? PAD_BUTTON_START : 0));
  }

  if (decision.unchecked)
    m_unchecked.insert(n);
  // Checksums are compared within a few seconds of their frame.
  constexpr s64 KEPT_UNCHECKED = 3600;
  while (!m_unchecked.empty() && *m_unchecked.begin() < n - KEPT_UNCHECKED)
    m_unchecked.erase(m_unchecked.begin());

  if (decision.capture)
    Capture(n);
  return decision.reload && Reload(n);
}

void Reloader::Rewound(s64 n)
{
  const auto it = m_before.find(n);
  if (it == m_before.end())
  {
    // Not stepped yet (the first frame), or older than any rollback reaches.
    if (n <= m_last)
      ERROR_LOG_FMT(ROLLBACK, "CSS reload: no tracker for frame {}", n);
    return;
  }
  m_tracker = it->second;
  m_last = n - 1;
  // Images taken at n or later belong to the frames about to be re-run.
  std::erase_if(m_images, [n](const auto& image) { return image.first >= n; });
}

bool Reloader::Unchecked(s64 n) const
{
  if (m_unchecked.contains(n))
    return true;
  // Not stepped yet: as the frame before it.
  return n > m_last && (m_tracker.phase == Phase::Armed || m_tracker.phase == Phase::Pressed ||
                        n < m_tracker.checked_from);
}

void Reloader::Capture(s64 n)
{
  SyncGpu(m_system);
  auto image = std::make_shared<MachineImage>();
  if (!SnapshotRing::Capture(m_system, image.get(), false))
  {
    ERROR_LOG_FMT(ROLLBACK, "CSS reload: the image at frame {} could not be taken", n);
    return;
  }
  m_images.emplace_back(n, std::move(image));
  // A rollback reaches back m_reach frames at most, so only the newest image older than that is
  // still needed among the older ones.
  while (m_images.size() > 1 && m_images[1].first <= n - m_reach)
    m_images.erase(m_images.begin());
}

bool Reloader::Reload(s64 n)
{
  auto& [image_frame, image] = m_images.back();
  auto& memory = m_system.GetMemory();
  u8* const kept = memory.GetRAM() + (KEPT_RANGE.begin & MEM1_PHYSICAL_MASK);
  const std::vector<u8> live(kept, kept + KEPT_RANGE.Size());

  SyncGpu(m_system);
  if (!SnapshotRing::ReloadImage(m_system, *image))
  {
    // The RAM may be half restored: the checks that resume a few frames on report the desync.
    ERROR_LOG_FMT(ROLLBACK, "CSS reload: the image of frame {} did not load at frame {}",
                  image_frame, n);
    return false;
  }
  std::memcpy(kept, live.data(), live.size());
  m_system.GetJitInterface().InvalidateICache(KEPT_RANGE.begin, KEPT_RANGE.Size(), true);
  {
    const Core::CPUThreadGuard guard(m_system);
    Orca::UX::GuardMemory guest(guard);
    if (!StartAfresh(guest, n))
      WARN_LOG_FMT(ROLLBACK, "CSS reload: no new menu song or random numbers at frame {}", n);
  }
  NOTICE_LOG_FMT(ROLLBACK, "CSS reload: loaded the image of frame {} at frame {}", image_frame, n);
  return true;
}
}  // namespace Rollback::CssReload
