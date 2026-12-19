// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The CSS reload decision (Rollback/CssReload.h): where the CSS image is taken, when a match arms
// the reload, which press triggers it and at which frame, and which frames go unchecked.

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Rollback/CssReload.h"
#include "InputCommon/GCPadStatus.h"

namespace CR = Rollback::CssReload;

namespace
{
// A 1v1: seats 0 and 1 plugged in, 2 and 3 not.
constexpr std::array<u8, 4> NONE{0, 0, CR::WIRE_UNPLUGGED, CR::WIRE_UNPLUGGED};
// Both players close their results panel with START.
constexpr std::array<u8, 4> CLOSE{CR::WIRE_START, CR::WIRE_START, CR::WIRE_UNPLUGGED,
                                  CR::WIRE_UNPLUGGED};

std::array<u8, 4> Seat(int seat, u8 bits)
{
  std::array<u8, 4> pads = NONE;
  pads[seat] = bits;
  return pads;
}

// Tracker::masked for one seat (no unplugged bits).
std::array<u8, 4> Masked(int seat, u8 bits)
{
  std::array<u8, 4> masked{};
  masked[seat] = bits;
  return masked;
}

// The machine as the tracker sees it across a session: CSS, a match, the results screen.
struct Scene
{
  bool in_match = false;
  bool game_set = false;
  bool on_css = false;
  bool in_melee_scene = false;
};

struct Timeline
{
  CR::Tracker tracker;
  bool has_image = false;
  bool ranked = false;
  std::array<bool, 4> human_ports{};  // unreadable: every plugged seat has a panel
  std::vector<s64> captures;
  std::vector<s64> reloads;
  std::vector<s64> unchecked;

  CR::Decision Frame(s64 n, Scene scene, std::array<u8, 4> pads = NONE)
  {
    CR::Facts facts;
    facts.in_match = scene.in_match;
    facts.game_set = scene.game_set;
    facts.on_css = scene.on_css;
    facts.in_melee_scene = scene.in_melee_scene;
    facts.has_image = has_image;
    facts.results_b_counts = !ranked;
    facts.human_ports = human_ports;
    facts.pad_bits = pads;
    const CR::Decision d = CR::Step(tracker, n, facts);
    if (d.capture)
    {
      captures.push_back(n);
      has_image = true;
    }
    if (d.reload)
      reloads.push_back(n);
    if (d.unchecked)
      unchecked.push_back(n);
    return d;
  }
};

constexpr Scene CSS{false, false, true};
constexpr Scene MATCH{true, false, false, true};
constexpr Scene GAME_SET{true, true, false, true};
// Still scMelee, but IsInMeleeGameplay reads false: the game's frame counter is under 30 again.
constexpr Scene MATCH_COUNTER_RESET{false, false, false, true};
constexpr Scene RESULTS{false, false, false};

// The CSS up to frame 19, with START at 10.
void StartOnCss(Timeline& run)
{
  for (s64 n = 0; n < 20; ++n)
    run.Frame(n, CSS, n == 10 ? Seat(0, CR::WIRE_START) : NONE);
}

// CSS with START at 10, match 20-99, game set at 100, results from 105.
void PlayMatch(Timeline& run)
{
  StartOnCss(run);
  for (s64 n = 20; n < 100; ++n)
    run.Frame(n, MATCH);
  for (s64 n = 100; n < 105; ++n)
    run.Frame(n, GAME_SET);
}

// The two presses that bring up the results panels, the second 5 frames after the first. Returns the
// next frame.
s64 OpenResults(Timeline& run, s64 n)
{
  for (const s64 end = n + 10; n < end; ++n)
    run.Frame(n, RESULTS, n == end - 10 || n == end - 5 ? Seat(0, CR::WIRE_START) : NONE);
  return n;
}

// PlayMatch, then the results screen until its panels are up. Returns the next frame.
s64 PlayToOpenResults(Timeline& run)
{
  PlayMatch(run);
  s64 n = 105;
  for (; n < 100 + CR::ARM_GUARD; ++n)
    run.Frame(n, RESULTS);
  return OpenResults(run, n);
}
}  // namespace

TEST(CssReload, WireBitsMatchThePadCodec)
{
  GCPadStatus pad{};
  pad.button = PAD_BUTTON_A;
  EXPECT_EQ(Orca::Net::EncodePad(pad)[0] & (CR::WIRE_A | CR::WIRE_START), CR::WIRE_A);
  pad.button = PAD_BUTTON_START;
  EXPECT_EQ(Orca::Net::EncodePad(pad)[0] & (CR::WIRE_A | CR::WIRE_START), CR::WIRE_START);
  pad.button = PAD_BUTTON_B;
  EXPECT_EQ(Orca::Net::EncodePad(pad)[0], CR::WIRE_B);
}

TEST(CssReload, CapturesOnANewStartOnTheCssOnly)
{
  Timeline run;
  run.Frame(0, RESULTS, Seat(0, CR::WIRE_START));  // not the CSS
  run.Frame(1, CSS, Seat(0, CR::WIRE_START));      // still held: no new press
  run.Frame(2, CSS);
  run.Frame(3, CSS, Seat(1, CR::WIRE_A));      // A is not START
  run.Frame(4, CSS, Seat(1, CR::WIRE_START));  // new START on seat 1
  run.Frame(5, CSS);
  run.Frame(6, CSS, Seat(2, CR::WIRE_START));  // within CAPTURE_GAP: kept the earlier image
  run.Frame(7, CSS);
  run.Frame(4 + CR::CAPTURE_GAP, CSS, Seat(2, CR::WIRE_START));
  EXPECT_EQ(run.captures, (std::vector<s64>{4, 4 + CR::CAPTURE_GAP}));
}

TEST(CssReload, IgnoresUnpluggedSeats)
{
  Timeline run;
  run.Frame(0, CSS, Seat(3, CR::WIRE_START | CR::WIRE_UNPLUGGED));
  EXPECT_TRUE(run.captures.empty());
}

// As Project+'s results screen: after the opening presses each player closes their panel with START,
// or with RESULTS_A_PRESSES presses of A; the reload comes RELOAD_DELAY frames after the last one
// closes.
TEST(CssReload, ReloadsOnceEveryPlayerHasClosedTheirResults)
{
  Timeline run;
  PlayMatch(run);
  // Presses too early (the match end is still playing) do not count, though they would be enough to
  // bring up both panels and close them.
  s64 n = 105;
  for (; n < 100 + CR::ARM_GUARD; ++n)
    run.Frame(n, RESULTS, n < 111 && n % 2 == 1 ? CLOSE : NONE);
  n = OpenResults(run, n);
  // Seat 0 closes with START; seat 1 pages with A.
  run.Frame(n++, RESULTS, Seat(0, CR::WIRE_START));
  s64 press = -1;
  for (u8 a = 1; a <= CR::RESULTS_A_PRESSES; ++a)
  {
    for (s64 end = n + 30; n < end; ++n)
      run.Frame(n, RESULTS);
    press = n;
    run.Frame(n++, RESULTS, Seat(1, CR::WIRE_A));
  }
  EXPECT_EQ(run.tracker.phase, CR::Phase::Pressed);
  // A press after both closed changes nothing.
  run.Frame(n++, RESULTS, Seat(0, CR::WIRE_START));
  for (; n < press + CR::RELOAD_DELAY; ++n)
    run.Frame(n, RESULTS);
  EXPECT_TRUE(run.reloads.empty());
  EXPECT_TRUE(run.Frame(n, RESULTS).reload);
  EXPECT_EQ(run.reloads, (std::vector<s64>{press + CR::RELOAD_DELAY}));
  EXPECT_EQ(run.captures, (std::vector<s64>{10}));
}

// Presses measured in Project+ matches, in frames from the results screen's start, and the frame the
// last panel closed (the screen was left 35 frames later). The reload must not come later: the
// players would already be on the CSS, and the press it waits for would come in their next match.
TEST(CssReload, ClosesTheResultsWithTheGame)
{
  struct Press
  {
    s64 frame;
    int seat;
    u8 button;
  };
  struct Case
  {
    const char* name;
    std::vector<Press> presses;
    std::optional<s64> closed;
  };
  constexpr u8 A = CR::WIRE_A, B = CR::WIRE_B, S = CR::WIRE_START;
  const std::vector<Case> cases{
      {"START through the opening, then one player on A",
       {{106, 0, S}, {135, 0, S}, {152, 0, S}, {261, 1, A}, {301, 1, A}, {341, 1, A}},
       341},
      {"A only, the players apart",
       {{140, 0, A}, {150, 1, A}, {260, 0, A}, {270, 1, A}, {380, 0, A}, {390, 1, A}, {500, 0, A},
        {510, 1, A}},
       510},
      {"A only, one player in the opening",
       {{261, 1, A}, {301, 1, A}, {330, 0, A}, {339, 0, A}, {341, 1, A},
        {348, 0, A}, {355, 0, S}, {381, 1, A}, {421, 1, A}},
       421},
      {"A, then START", {{120, 0, A}, {125, 1, A}, {170, 0, S}, {175, 1, S}}, 175},
      {"B back a page",
       {{60, 0, A}, {60, 1, A}, {120, 0, A}, {120, 1, A}, {180, 0, A}, {180, 1, A}, {240, 0, B},
        {240, 1, B}, {300, 0, A}, {300, 1, A}, {360, 0, A}, {360, 1, A}, {420, 0, A}, {420, 1, A}},
       420},
      {"one START each only opens them", {{300, 0, S}, {305, 1, S}}, std::nullopt},
      {"both presses of one player went into the opening",
       {{100, 0, A}, {170, 0, S}, {261, 1, A}, {301, 1, A}, {341, 1, A}, {381, 1, A}},
       std::nullopt},
  };
  // The results screen starts 143 frames after game set.
  constexpr s64 RESULTS_START = 100 + 143;
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Timeline run;
    PlayMatch(run);
    for (s64 n = 105; n < RESULTS_START + 600; ++n)
    {
      std::array<u8, 4> pads = NONE;
      for (const Press& press : c.presses)
      {
        if (n == RESULTS_START + press.frame)
          pads[press.seat] |= press.button;
      }
      run.Frame(n, RESULTS, pads);
    }
    std::vector<s64> expected;
    if (c.closed)
      expected.push_back(RESULTS_START + *c.closed + CR::RELOAD_DELAY);
    EXPECT_EQ(run.reloads, expected);
  }
}

// Whatever was counted on the results screen, a match that has started is never cut off by the
// reload of the one before it.
TEST(CssReload, NeverReloadsInTheNextMatch)
{
  Timeline run;
  PlayMatch(run);
  s64 n = 105;
  for (; n < 600; ++n)
    run.Frame(n, RESULTS);
  for (; n < 700; ++n)
    run.Frame(n, CSS);
  for (; n < 1000; ++n)
    run.Frame(n, MATCH, n % 20 == 0 ? CLOSE : NONE);
  EXPECT_TRUE(run.reloads.empty());
  EXPECT_EQ(run.tracker.phase, CR::Phase::InMatch);
  EXPECT_FALSE(run.Frame(n, MATCH).unchecked);
}

// Presses seat 0's A or B at n, then lets go for 30 frames; seat 1 has closed already.
s64 Page(Timeline& run, s64 n, u8 button)
{
  run.Frame(n++, RESULTS, Seat(0, button));
  for (const s64 end = n + 30; n < end; ++n)
    run.Frame(n, RESULTS);
  return n;
}

s64 ToResultsWithSeat1Closed(Timeline& run)
{
  s64 n = PlayToOpenResults(run);
  run.Frame(n++, RESULTS, Seat(1, CR::WIRE_START));
  return n;
}

// B pages back as in Project+, never before the first page: here B on the first page, then
// A A A B, then the closing A presses.
TEST(CssReload, BPagesTheResultsBack)
{
  Timeline run;
  s64 n = ToResultsWithSeat1Closed(run);
  n = Page(run, n, CR::WIRE_B);
  for (u8 a = 1; a < CR::RESULTS_A_PRESSES; ++a)
    n = Page(run, n, CR::WIRE_A);
  n = Page(run, n, CR::WIRE_B);
  n = Page(run, n, CR::WIRE_A);
  EXPECT_EQ(run.tracker.phase, CR::Phase::Armed);
  const s64 closing = n;
  Page(run, n, CR::WIRE_A);
  EXPECT_EQ(run.reloads, (std::vector<s64>{closing + CR::RELOAD_DELAY}));
}

// In a ranked match the game never sees B on the results screen (the input gate keeps it for the
// hold-B leave), so B does not page back.
TEST(CssReload, BDoesNotPageBackInARankedMatch)
{
  Timeline run;
  run.ranked = true;
  s64 n = ToResultsWithSeat1Closed(run);
  for (u8 a = 1; a < CR::RESULTS_A_PRESSES; ++a)
    n = Page(run, n, CR::WIRE_A);
  n = Page(run, n, CR::WIRE_B);
  EXPECT_EQ(run.tracker.phase, CR::Phase::Armed);
  const s64 closing = n;
  Page(run, n, CR::WIRE_A);
  EXPECT_EQ(run.reloads, (std::vector<s64>{closing + CR::RELOAD_DELAY}));
}

// A plugged seat that sat the match out (a third player in a friends room) has no results panel:
// only the match's human players need to close theirs.
TEST(CssReload, ASeatOutOfTheMatchNeedNotClose)
{
  constexpr std::array<u8, 4> THREE{0, 0, 0, CR::WIRE_UNPLUGGED};
  Timeline run;
  run.human_ports = {true, true, false, false};
  PlayMatch(run);
  s64 n = 105;
  for (; n < 100 + CR::ARM_GUARD; ++n)
    run.Frame(n, RESULTS, THREE);
  n = OpenResults(run, n);
  std::array<u8, 4> close = THREE;
  close[0] = close[1] = CR::WIRE_START;
  const s64 closing = n;
  run.Frame(n++, RESULTS, close);
  for (; n <= closing + CR::RELOAD_DELAY; ++n)
    run.Frame(n, RESULTS, THREE);
  EXPECT_EQ(run.reloads, (std::vector<s64>{closing + CR::RELOAD_DELAY}));
}

// A seat that is not plugged in (or unplugs on the results screen) has nothing to close.
TEST(CssReload, AnUnpluggedSeatNeedNotClose)
{
  Timeline run;
  s64 n = PlayToOpenResults(run);
  run.Frame(n++, RESULTS, Seat(0, CR::WIRE_START));
  EXPECT_EQ(run.tracker.phase, CR::Phase::Armed);
  const s64 gone = n;
  run.Frame(n++, RESULTS, Seat(1, CR::WIRE_UNPLUGGED));
  EXPECT_EQ(run.tracker.phase, CR::Phase::Pressed);
  EXPECT_EQ(run.tracker.reload_frame, gone + CR::RELOAD_DELAY);
}

TEST(CssReload, LeavesTheResultsAndTheReloadUnchecked)
{
  Timeline run;
  s64 n = PlayToOpenResults(run);
  run.Frame(n++, RESULTS, CLOSE);
  const s64 reload = n - 1 + CR::RELOAD_DELAY;
  for (; n < reload + 20; ++n)
    run.Frame(n, n > reload ? CSS : RESULTS);
  std::vector<s64> expected;
  for (s64 f = 100; f < reload + CR::UNCHECKED_AFTER; ++f)
    expected.push_back(f);
  EXPECT_EQ(run.unchecked, expected);
}

TEST(CssReload, HoldsDropInJoinsFromTheMatchEndToTheReload)
{
  Timeline run;
  for (s64 n = 0; n < 20; ++n)
  {
    run.Frame(n, CSS, n == 10 ? Seat(0, CR::WIRE_START) : NONE);
    EXPECT_FALSE(CR::HoldsJoins(run.tracker)) << n;
  }
  for (s64 n = 20; n < 100; ++n)
  {
    run.Frame(n, MATCH);
    EXPECT_FALSE(CR::HoldsJoins(run.tracker)) << n;
  }
  s64 n = 100;
  for (; n < 100 + CR::ARM_GUARD; ++n)
  {
    run.Frame(n, n < 105 ? GAME_SET : RESULTS);
    EXPECT_TRUE(CR::HoldsJoins(run.tracker)) << n;
  }
  n = OpenResults(run, n);
  run.Frame(n++, RESULTS, CLOSE);
  const s64 reload = n - 1 + CR::RELOAD_DELAY;
  for (; n < reload; ++n)
  {
    run.Frame(n, RESULTS);
    EXPECT_TRUE(CR::HoldsJoins(run.tracker)) << n;
  }
  // After the reload every peer is at its own image again, which a joiner's catch-up rebuilds.
  EXPECT_TRUE(run.Frame(n, RESULTS).reload);
  EXPECT_FALSE(CR::HoldsJoins(run.tracker));
}

TEST(CssReload, TakesNoImageAfterAMatchUntilTheReload)
{
  Timeline run;
  PlayMatch(run);
  // A START seen on a CSS before the reload (e.g. a quit straight to the CSS): the peers may be
  // apart here, so no image.
  run.Frame(105, CSS, Seat(0, CR::WIRE_START));
  EXPECT_EQ(run.captures, (std::vector<s64>{10}));
}

TEST(CssReload, ArmsWhenTheMatchEndsWithoutGameSet)
{
  Timeline run;
  StartOnCss(run);
  for (s64 n = 20; n < 60; ++n)
    run.Frame(n, MATCH);
  // Quit from the pause menu: straight back to the CSS, and reloaded without waiting for a press
  // (which a quick START could beat to the stage select).
  for (s64 n = 60; n <= 60 + CR::RELOAD_DELAY + 5; ++n)
    run.Frame(n, CSS, n == 62 ? Seat(0, CR::WIRE_A) : NONE);
  EXPECT_EQ(run.reloads, (std::vector<s64>{60 + CR::RELOAD_DELAY}));
  EXPECT_TRUE(run.captures.size() == 1);
}

// Seen in a Project+ ranked set: about 50 frames into scMelee the game's frame counter restarts
// (49, then 4), so IsInMeleeGameplay reads false for some 25 frames. The match goes on: no reload.
TEST(CssReload, AFrameCounterRestartInTheMatchSceneIsNotAQuit)
{
  Timeline run;
  StartOnCss(run);
  for (s64 n = 20; n < 40; ++n)
    run.Frame(n, MATCH);
  for (s64 n = 40; n < 66; ++n)
    run.Frame(n, MATCH_COUNTER_RESET);
  for (s64 n = 66; n < 100; ++n)
    run.Frame(n, MATCH);
  EXPECT_TRUE(run.reloads.empty());
  EXPECT_EQ(run.tracker.phase, CR::Phase::InMatch);
  EXPECT_TRUE(run.unchecked.empty());
}

// Seen in Brawl/P+: on the first frame of scMelee the old frame counter and rule read as a match
// at game set, and the next frame as no match. That is not a match ending.
TEST(CssReload, AStaleGameSetAtMatchStartDoesNotArm)
{
  Timeline run;
  run.Frame(10, CSS, Seat(0, CR::WIRE_START));
  run.Frame(11, GAME_SET);
  run.Frame(12, RESULTS);
  for (s64 n = 13; n < 40; ++n)
    run.Frame(n, MATCH);
  EXPECT_EQ(run.tracker.phase, CR::Phase::InMatch);
  EXPECT_TRUE(run.unchecked.empty());
}

TEST(CssReload, WithoutAnImageChecksResumeAndNoImageIsTaken)
{
  Timeline run;
  // A session that starts in a match (no CSS seen).
  for (s64 n = 0; n < 40; ++n)
    run.Frame(n, MATCH);
  s64 n = 40;
  for (; n < 40 + CR::ARM_GUARD; ++n)
    run.Frame(n, GAME_SET);
  n = OpenResults(run, n);
  run.Frame(n, RESULTS, CLOSE);
  const s64 at = n + CR::RELOAD_DELAY;
  for (s64 f = n + 1; f <= at; ++f)
    EXPECT_FALSE(run.Frame(f, RESULTS).reload);
  EXPECT_FALSE(run.tracker.in_step);
  EXPECT_TRUE(run.Frame(at + CR::UNCHECKED_AFTER - 1, CSS).unchecked);
  EXPECT_FALSE(run.Frame(at + CR::UNCHECKED_AFTER, CSS).unchecked);
  run.Frame(at + 50, CSS, Seat(0, CR::WIRE_START));
  EXPECT_TRUE(run.captures.empty());
}

TEST(CssReload, TheNextMatchTakesANewImageAfterTheReload)
{
  Timeline run;
  s64 n = PlayToOpenResults(run);
  run.Frame(n++, RESULTS, CLOSE);
  const s64 reload = n - 1 + CR::RELOAD_DELAY;
  for (; n <= reload; ++n)
    run.Frame(n, RESULTS);
  run.Frame(n++, CSS, Seat(1, CR::WIRE_START));
  EXPECT_EQ(run.captures, (std::vector<s64>{10, reload + 1}));
}

// A or START held through the reload is hidden from the game until released; a new press after the
// release, and buttons not held at the reload, are not.
TEST(CssReload, HidesButtonsHeldThroughTheReloadUntilReleased)
{
  Timeline run;
  s64 n = PlayToOpenResults(run);
  // Seat 1 closes last, one frame after seat 0.
  const s64 reload = n + 1 + CR::RELOAD_DELAY;
  // Both close with START; seat 0 also presses A and holds both, seat 1 lets go.
  run.Frame(n++, RESULTS, Seat(0, CR::WIRE_A | CR::WIRE_START));
  run.Frame(n++, RESULTS, Seat(1, CR::WIRE_START));
  for (; n < reload; ++n)
    run.Frame(n, RESULTS, Seat(0, CR::WIRE_A | CR::WIRE_START));
  EXPECT_EQ(run.tracker.masked, Masked(0, 0));
  ASSERT_TRUE(run.Frame(n++, CSS, Seat(0, CR::WIRE_A | CR::WIRE_START)).reload);
  EXPECT_EQ(run.tracker.masked, Masked(0, CR::WIRE_A | CR::WIRE_START));
  run.Frame(n++, CSS, Seat(0, CR::WIRE_A));  // START released
  EXPECT_EQ(run.tracker.masked, Masked(0, CR::WIRE_A));
  run.Frame(n++, CSS, Seat(0, CR::WIRE_A | CR::WIRE_START));  // a new START is not hidden
  EXPECT_EQ(run.tracker.masked, Masked(0, CR::WIRE_A));
  run.Frame(n++, CSS);  // A released
  EXPECT_EQ(run.tracker.masked, Masked(0, 0));
  run.Frame(n++, CSS, Seat(0, CR::WIRE_A));
  EXPECT_EQ(run.tracker.masked, Masked(0, 0));
}

namespace
{
class FakeMemory final : public Orca::UX::GuestMemory
{
public:
  bool Valid(u32 a) const override { return words.contains(a & ~3u); }
  u32 Read32(u32 a) const override { return words.at(a); }
  u16 Read16(u32 a) const override
  {
    return static_cast<u16>(words.at(a & ~3u) >> ((a & 2) != 0 ? 0 : 16));
  }
  u8 Read8(u32 a) const override
  {
    return static_cast<u8>(words.at(a & ~3u) >> (24 - 8 * (a & 3)));
  }
  void Write8(u32, u8) override { ADD_FAILURE(); }
  void Write16(u32, u16) override { ADD_FAILURE(); }
  void Write32(u32 a, u32 v) override { words[a] = v; }
  std::map<u32, u32> words;
};

namespace Fresh = Orca::UX::FreshMove;

// The character select's image: the patch landed, nothing requested, the earlier visit's numbers.
FakeMemory CssImage()
{
  FakeMemory m;
  m.words = {{CR::MENU_SONG_HOOK, CR::MENU_SONG_BRANCH},
             {CR::MENU_SONG_REQUEST, 0},
             {Fresh::RNG_DEFAULT, Fresh::RNG_VTABLE},
             {Fresh::RNG_DEFAULT + Fresh::RNG_SEED, 0x4C561667},
             {Fresh::RNG_MENU, Fresh::RNG_VTABLE},
             {Fresh::RNG_MENU + Fresh::RNG_SEED, 0x207D5B71}};
  return m;
}
}  // namespace

TEST(CssReload, AReloadAsksForANewSongAndFreshRandomNumbers)
{
  constexpr u32 MENU = Fresh::RNG_MENU + Fresh::RNG_SEED;
  constexpr u32 FIGHT = Fresh::RNG_DEFAULT + Fresh::RNG_SEED;
  FakeMemory first = CssImage();
  ASSERT_TRUE(CR::StartAfresh(first, 15002));
  EXPECT_EQ(first.Read32(CR::MENU_SONG_REQUEST), 1u);
  EXPECT_NE(first.Read32(MENU), 0x207D5B71u);
  EXPECT_NE(first.Read32(FIGHT), 0x4C561667u);
  // Every peer, and a re-run, writes the same.
  FakeMemory peer = CssImage();
  ASSERT_TRUE(CR::StartAfresh(peer, 15002));
  EXPECT_EQ(peer.words, first.words);
  // The same image after another match draws other numbers.
  FakeMemory next = CssImage();
  ASSERT_TRUE(CR::StartAfresh(next, 25023));
  EXPECT_NE(next.Read32(MENU), first.Read32(MENU));
  EXPECT_NE(next.Read32(FIGHT), first.Read32(FIGHT));
}

TEST(CssReload, NoSongIsAskedForWhereThePatchHasNotLanded)
{
  FakeMemory m = CssImage();
  m.Write32(CR::MENU_SONG_HOOK, 0x9421FFE0);
  m.Write32(CR::MENU_SONG_REQUEST, 0x83A40004);
  EXPECT_FALSE(CR::StartAfresh(m, 15002));
  EXPECT_EQ(m.Read32(CR::MENU_SONG_REQUEST), 0x83A40004u);
  FakeMemory none;
  EXPECT_FALSE(CR::StartAfresh(none, 15002));
  EXPECT_TRUE(none.words.empty());
}

TEST(CssReload, TheShippedPatchHoldsTheHookAndTheRequest)
{
  const std::string sys =
      std::string(__FILE__).substr(0, std::string(__FILE__).find("Source")) + "Data/Sys/";
  std::ifstream file(sys + "Orca/PPLUS321.patches", std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(file), {}};
  std::string error;
  const auto patches = Orca::UX::ParseGamePatches(text, &error);
  ASSERT_TRUE(patches) << error;
  const auto value = [&](u32 address) -> std::optional<u32> {
    const auto it = std::ranges::find(*patches, address, &Orca::UX::GamePatch::address);
    return it == patches->end() ? std::nullopt : std::optional<u32>(it->value);
  };
  EXPECT_EQ(value(CR::MENU_SONG_HOOK), CR::MENU_SONG_BRANCH);
  EXPECT_EQ(value(CR::MENU_SONG_REQUEST), 0u);
  // The branch goes to the group's first word.
  EXPECT_EQ(CR::MENU_SONG_HOOK + (CR::MENU_SONG_BRANCH & 0x03FFFFFC), 0x806F7E00u);
  EXPECT_EQ(value(0x806F7E00), 0x3D80806Fu);
}
