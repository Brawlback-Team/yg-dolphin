// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Brings every peer back in step at character select after a match with gameplay-only snapshots.
//
// A gameplay-only load restores the match's RAM and CPU registers but leaves device timing on the
// live timeline, so after a match with rollbacks the peers' post-match file loads finish a frame
// apart and the results screen and the CSS no longer match. Instead of syncing state between
// peers, each machine keeps an image of itself taken on the CSS before the match (at a START
// press, while the peers are known to be in step) and loads it again after the match, at a frame
// set by confirmed inputs: RELOAD_DELAY frames after every plugged player has closed their results
// panel as Project+ lets them (START, or paging past the last page with A, back with B, once two
// presses have brought the panels up), counting presses from ARM_GUARD frames after the match
// ended. The results screen in between runs unchecked. Nothing crosses the wire, and replays and
// joiners re-derive the same reloads from the same inputs.
//
// Step below is the pure decision. Reloader runs it on a machine: RingPort (SessionPort.cpp) calls
// it at each SetPads, the one point every timeline passes (live session, rollback re-runs, a
// joiner's catch-up, replay playback), and tells it about each load.

#pragma once

#include <array>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Rollback/Rollback.h"

namespace Core
{
class System;
}

namespace Orca::UX
{
class GuestMemory;
}

namespace Rollback::CssReload
{
// Frames after the match ends before presses count: the results screen appears about 140 frames
// after game set and Project+ takes its first press about 41 frames later.
constexpr s64 ARM_GUARD = 180;
// Presses of A or START, from any player, that bring up Project+'s results panels; they page and
// close nothing.
constexpr u8 RESULTS_OPENING_PRESSES = 2;
// Presses of A that then page a player's results panel closed (B pages back, not past the first
// page); START closes it at once. The screen goes on once every player has closed theirs, 35 frames
// after the last. Counted from inputs, since the screen itself can be a frame apart between peers.
constexpr u8 RESULTS_A_PRESSES = 3;
// Frames from the press to the reload. More than the deepest rollback (the session stalls once it
// is max_rollback frames ahead of the confirmed frame), so the reload almost never runs on a
// guessed press; when it does, the rollback that corrects the guess undoes it.
constexpr s64 RELOAD_DELAY = 16;
// Frames after the reload that stay unchecked: the snapshot of the reload frame itself is taken
// before the reload.
constexpr s64 UNCHECKED_AFTER = 5;
// Frames between two CSS images: START pressed again sooner keeps the earlier image. This bounds
// how many images a rollback may still need (Reloader keeps every one it could go back to).
constexpr s64 CAPTURE_GAP = 10;

// The wire bits of a pad's first byte (PadCodec.h): A, B, START, and an unplugged port.
constexpr u8 WIRE_A = 0x01;
constexpr u8 WIRE_B = 0x02;
constexpr u8 WIRE_START = 0x10;
constexpr u8 WIRE_UNPLUGGED = 0x80;

// What the machine looks like at the start of frame n, and the pads frame n runs with.
struct Facts
{
  bool in_match = false;  // IsInMeleeGameplay
  bool game_set = false;  // stOperatorRuleMelee isGameSet
  bool on_css = false;    // scene scSelctCharacter
  bool in_melee_scene = false;  // scene scMelee, whatever its frame counter reads
  bool has_image = false;  // an image to reload is held
  // B pages back on the results screen: not in a ranked match, whose input gate keeps B from it.
  bool results_b_counts = true;
  // Per port, a human player in the match (its init data), read for the results screen.
  std::array<bool, 4> human_ports{};
  // Per seat, the first byte of the wire pad (WIRE_A | WIRE_B | WIRE_START bits, WIRE_UNPLUGGED).
  std::array<u8, 4> pad_bits{};
};

enum class Phase : u8
{
  Idle,     // not in a match, or the match's reload is done
  InMatch,  // a match is running
  Armed,    // the match ended: waiting for every player to close their results panel
  Pressed,  // all closed: reloading at reload_frame
};

struct Tracker
{
  Phase phase = Phase::Idle;
  // The peers are known to be in step: no match since the session started or since the last
  // reload. Only then is a CSS image taken.
  bool in_step = true;
  s64 arm_frame = -1;
  s64 reload_frame = -1;
  // Checks stay off before this frame (reload_frame + UNCHECKED_AFTER).
  s64 checked_from = -1;
  s64 last_capture = -1;
  // A, B and START held per seat in the previous frame, for new presses.
  std::array<u8, 4> held{};
  // On the results screen (Armed): the opening presses so far.
  u8 results_opening = 0;
  // Per seat there: the page its panel is on, and whether it is closed (or
  // has no panel).
  std::array<u8, 4> results_page{};
  std::array<bool, 4> results_closed{};
  // A and START hidden from the game per seat (wire bits): held at the reload and not released
  // since.
  std::array<u8, 4> masked{};
};

struct Decision
{
  bool capture = false;    // take the CSS image now (start of frame n)
  bool reload = false;     // load the CSS image now (start of frame n)
  bool unchecked = false;  // frame n's desync checksum is not compared
};

// Advances the tracker over frame n. Deterministic: the same facts and pads give the same result on
// every machine and every re-run.
Decision Step(Tracker& tracker, s64 n, const Facts& facts);

// True from a match end to its reload. A drop-in keyframe taken then would fail: it carries the
// host's full-RAM hash, and the joiner's catch-up runs the match without rollbacks, so its RAM
// differs until the reload. Joins wait for the reload instead.
bool HoldsJoins(const Tracker& tracker);

// The GameCube buttons (PAD_BUTTON_*) the game must not see on `port` this frame: A or START held
// through a reload until released (Tracker::masked). Applied by Rollback::InputOverride.
u16 MaskedButtons(int port);

// The request word of PPLUS321.patches' menu song group, and that group's hook: muSelCharTask::
// processDefault's first word, with the branch to the group's code.
constexpr u32 MENU_SONG_REQUEST = 0x806F7E80;
constexpr u32 MENU_SONG_HOOK = 0x806876D4;
constexpr u32 MENU_SONG_BRANCH = 0x4807072C;

// The image restores the earlier visit's song and random numbers: ask for a new menu song, and
// start the game's random numbers afresh, or every match would be followed by the same draws. A
// pure function of `m` and the reload's frame, the same on every peer and re-run. False when
// something wasn't there to write (the rest is still written).
bool StartAfresh(Orca::UX::GuestMemory& m, s64 n);

// What a Reloader needs to go on from a point of its timeline after the machine is put back there:
// without it, a match whose START came before that point would end without its reload.
struct Saved
{
  Tracker tracker;
  // The newest CSS image and its frame; null when none is held.
  s64 image_frame = -1;
  std::shared_ptr<MachineImage> image;
};

// "|cssreload=" and the value of YG_CSS_RELOAD where that is not the default, else empty: a peer
// that does not reload is out of step with one that does after the first match.
std::string KeyPart();

// Runs the tracker on a machine: reads the facts from guest RAM, takes and keeps the CSS images,
// and reloads. One per timeline: RingPort owns one in a session (and in replays and catch-up), the
// test harness one for a plain recording run.
class Reloader
{
public:
  // `reach`: how many frames back a rollback can load.
  Reloader(Core::System& system, s64 reach);
  ~Reloader();
  Reloader(const Reloader&) = delete;
  Reloader& operator=(const Reloader&) = delete;

  // On for Project+ (PPLUS321) with gameplay-only snapshots. Off with YG_CSS_RELOAD=0, and with
  // DevicePause unless YG_CSS_RELOAD=1.
  static bool Wanted();

  // At the frame boundary, before frame n runs, with the first byte of each seat's wire pad for n.
  // Returns true when it reloaded the CSS image (the machine is now at that image's frame, with
  // the live NAND and Orca's match block).
  bool BeforeFrame(s64 n, const std::array<u8, 4>& pad_bits);
  // The state is the start of frame n again (a rollback): the next BeforeFrame is for n.
  void Rewound(s64 n);
  // Frame n's desync checksum is not compared (the results screen and the reload).
  bool Unchecked(s64 n) const;
  // HoldsJoins for the newest frame stepped.
  bool HoldsJoins() const { return CssReload::HoldsJoins(m_tracker); }
  // The state at the start of the next frame, and back to it once the machine is there again.
  Saved Save() const;
  void Load(const Saved& saved);

private:
  void Capture(s64 n);
  bool Reload(s64 n);

  Core::System& m_system;
  s64 m_reach;
  Tracker m_tracker;
  // The frame of the last BeforeFrame, and the tracker before each recent frame's step.
  s64 m_last = -1;
  std::map<s64, Tracker> m_before;
  // CSS images by frame: the newest, and every one a rollback could make the newest again.
  std::vector<std::pair<s64, std::shared_ptr<MachineImage>>> m_images;
  std::set<s64> m_unchecked;
};
}  // namespace Rollback::CssReload
