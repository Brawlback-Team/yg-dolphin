// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

// Sounds across a gameplay-only rollback (Brawl/P+).
//
// The game's sound system (sndSystem) is not in the gameplay region set: its table of playing sounds
// goes on through a load, while the fighters' copies of the sound numbers it gave out are put back.
// A re-run frame would then start its sounds a second time, the game would keep only the newer
// number, and a looping sound's first copy would never be stopped.
//
// So the sounds each frame starts are noted. A re-run frame that starts one its last run started
// gets that sound's number back instead of a second copy. What the last run started and the re-run
// did not is stopped once the frame has run.
//
// Not covered: a sound that a wrongly predicted frame stopped stays stopped.

#pragma once

#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}  // namespace Core

namespace Rollback
{
class SoundLedger
{
public:
  // What a frame asked for: the sound's id and the owner it is started for.
  struct Request
  {
    u32 id = 0;
    u32 owner = 0;
    bool operator==(const Request&) const = default;
  };

  // `keep_frames`: how far back a load can go.
  explicit SoundLedger(int keep_frames) : m_keep_frames(keep_frames) {}

  // `frame` is about to run, for the first time or again.
  void BeginFrame(int frame);
  // The machine was put back to the start of a frame, its sound system too: the frames from it on
  // have started nothing.
  void SoundRewound(int frame);
  // Forgets everything (another machine's state was loaded).
  void Clear();

  // The running frame starts a sound. Returns the number of the same sound from the frame's last run
  // if there is one that `known(number)` says the game still knows; it must then not start again.
  template <typename Known>
  std::optional<u32> Reuse(const Request& request, const Known& known)
  {
    for (auto it = m_last_run.begin(); it != m_last_run.end(); ++it)
    {
      if (it->request != request || !known(it->number))
        continue;
      const u32 number = it->number;
      m_last_run.erase(it);
      m_starts[m_frame].push_back({request, number});
      ++m_reused;
      return number;
    }
    return std::nullopt;
  }
  // The running frame started a sound and the game gave it `number`.
  void Started(const Request& request, u32 number);

  // The next sound to stop, oldest first.
  std::optional<u32> TakeStop();

  int Reused() const { return m_reused; }
  int Stopped() const { return m_stopped; }

private:
  struct Start
  {
    Request request;
    u32 number = 0;
  };

  int m_keep_frames;
  int m_frame = -1;
  std::map<int, std::vector<Start>> m_starts;  // by frame, as last run
  std::vector<Start> m_last_run;  // the running frame's last run: not started again so far
  std::vector<u32> m_stops;
  int m_reused = 0;
  int m_stopped = 0;
};

// The game's side: hooks on sndSystem's functions, for the running session's ledger (RingPort).
// They move the CPU only to reuse or stop a sound, so frames without a gameplay-only load run
// exactly as without them.
namespace GuestSounds
{
// Sets the hooks once the game's code is in RAM. Returns true when they are set.
bool Install(Core::System& system);

void OnPlay(const Core::CPUThreadGuard& guard);
void OnPlayForOwner(const Core::CPUThreadGuard& guard);
void OnPrepare(const Core::CPUThreadGuard& guard);
// At the one exit of each of those three.
void OnStarted(const Core::CPUThreadGuard& guard);
// sndSystem::update, once per pass of the game's main loop.
void OnUpdate(const Core::CPUThreadGuard& guard);
// The session's port goes away.
void Forget();
}  // namespace GuestSounds
}  // namespace Rollback
