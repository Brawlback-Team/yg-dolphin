// SPDX-License-Identifier: GPL-2.0-or-later

// Gameplay-only rollback region resolution for Brawl / Project+. Resolves named Brawl heaps,
// REL module data/bss sections, sound heaps/tables, and explicit include/remove/exclude byte
// ranges into disjoint physical memory intervals.

#pragma once

#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Rollback/FileLoadHold.h"
#include "InputCommon/GCPadStatus.h"

namespace Core
{
class System;
}

namespace Rollback
{
struct PhysRange
{
  u32 phys_start = 0;
  u32 phys_end = 0;
};

struct ResolvedGameplayRegions
{
  std::string name;
  // Sorted, disjoint, byte-exact physical intervals (MEM1: 0x00000000.., MEM2: 0x10000000..)
  // with both "remove" and "exclude" ranges already subtracted.
  std::vector<PhysRange> include;
  u64 total_bytes = 0;
};

// True when YG_GAMEPLAY_ONLY=1 (or YG_GAMEPLAY_REGIONS is set).
bool GameplayOnlyEnabled();

// For the session compatibility key: empty when gameplay-only snapshots are off, else the hash of
// the region set file. Peers must agree on both: a rollback restores only the tracked bytes, and
// the desync checksum is GameplayStateHash instead of all of RAM.
std::string GameplayKeyPart();

// True when Brawl/P+ is in scMelee with match heaps allocated and gameplay frame >= min_frame.
bool IsInMeleeGameplay(Core::System& system, u32 min_game_frame = 10);

// True in scMelee once the match is decided (stOperatorRuleMelee isGameSet), or when that byte
// cannot be read there.
bool IsGameSet(Core::System& system);

// True when Brawl/P+ is on character select (scSelctCharacter).
bool IsOnCharacterSelect(Core::System& system);

// True when Brawl/P+ is in the match scene (scMelee), whatever its frame counter reads.
bool IsInMeleeScene(Core::System& system);

// Per port, a human player in the current match (Brawl/P+ match init data); all false if unreadable.
std::array<bool, 4> HumanPortsInMatch(Core::System& system);

// True in match gameplay (frame >= 30) before game set.
bool IsMatchLive(Core::System& system);

// True when gameplay-only snapshots are safe: the match is live (IsMatchLive), and no file request
// is queued or in progress unless the file-load hold (FileLoadHold.h) finishes every request first.
bool CanUseGameplayOnlySnapshots(Core::System& system);

// True when every [address, word] pair reads as that word (a word that cannot be read does not).
bool RequiredWordsMatch(const std::vector<std::pair<u32, u32>>& words,
                        const FileLoadHold::Read32& read32);

// True when this match can use gameplay-only snapshots: they are on, the region set loads, and
// its "require_words" (the game patches it depends on) are in RAM. Game state only, so every peer
// agrees. Vanilla Brawl fails it and keeps whole-machine snapshots.
bool GameplaySetApplies(Core::System& system);

// The region set file's "file_load_hold" block (FileLoadHold.h), if it has a valid one.
std::optional<FileLoadHold::Layout> FileLoadHoldLayout();

// Current Brawl/P+ in-match frame counter (GAME_FRAME + 4), or 0 if unavailable.
u32 CurrentMeleeGameFrame(Core::System& system);

// Resolves the configured gameplay region set (default "brawl-gameplay") against live guest RAM.
// Returns std::nullopt if the JSON cannot be loaded or match heaps are missing.
std::optional<ResolvedGameplayRegions> ResolveGameplayRegions(Core::System& system);

// Deterministic hash of key Brawl/P+ gameplay state (game frame, RNG seeds, fighter damage/stocks/
// positions/action states) for verifying zero-desync equivalence between rollback and reference.
u64 GameplayStateHash(Core::System& system);
void FlushGameplayTrace();

// Guest-side scene draw skipping for rollback re-runs.
// Clears g_gfSceneRoot's layer draw bits, shadow bit, and EFB copy slots before skipped re-run
// passes, leaving nw4r::ef updates intact, and restores them at the next loop top before any
// save or load observes them.
// YG_SKIP_GUEST_RENDER: 0 = off (default), 1 = intermediate re-runs only, 2 = all re-run passes.
namespace GuestRenderSkip
{
int Mode();
// Whether the frame about to run skips its draws: a re-run pass `mode` covers, while the desync
// check compares match state (gameplay_checksum) and loads restore only gameplay state
// (gameplay_snapshots).
bool Wanted(int mode, bool resimulating, bool intermediate, bool gameplay_checksum,
            bool gameplay_snapshots);
void Suppress(Core::System& system);
void Restore(Core::System& system);
// Forgets the cleared bits of a frame the game was stopped in: they belong to RAM that is gone.
void Forget();
u64 SkippedPasses();
}  // namespace GuestRenderSkip

// Direct host-decoded gfPadStatus injection into Brawl/P+ RAM (0x805BAD00) at the loop top,
// bypassing the 1-frame guest pad-thread queue (gfPadSystem+0x34 bit 0x08).
// Gated behind YG_DIRECT_PADS=1.
namespace DirectPads
{
bool Enabled();
// Enabled() and the running profile is Brawl/P+'s (frame hook 0x80017504), whose RAM layout the
// injection and the pad-thread hook assume.
bool Active();
// "|direct_pads" while Active(), else empty: the game reads its pads a frame earlier with it on, so
// players with it on and off must not meet in a session.
std::string KeyPart();
void HostDecodePadSlot(const GCPadStatus& st, u16 light, u8* pad);
void ApplyAtLoopTop(Core::System& system, const std::array<GCPadStatus, 4>& pads);
void OnPadThreadUpdated(Core::System& system);
void Clear();
u64 InjectedFrames();
}  // namespace DirectPads
}  // namespace Rollback
