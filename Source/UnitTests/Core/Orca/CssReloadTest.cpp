// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The CSS reload decision (Rollback/CssReload.h): where the CSS image is taken, when a match arms
// the reload, which press triggers it and at which frame, which frames go unchecked, and that a
// re-run from an earlier tracker with corrected pads decides what a run on those pads alone does.

#include <array>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Orca/Session/PadCodec.h"
#include "Core/Rollback/CssReload.h"
#include "InputCommon/GCPadStatus.h"

namespace CR = Rollback::CssReload;

namespace
{
constexpr std::array<u8, 4> NONE{};

std::array<u8, 4> Seat(int seat, u8 bits)
{
  std::array<u8, 4> pads{};
  pads[seat] = bits;
  return pads;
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

// CSS with START at 10, match 20-99, game set at 100, results from 105.
void PlayMatch(Timeline& run)
{
  for (s64 n = 0; n < 20; ++n)
    run.Frame(n, CSS, n == 10 ? Seat(0, CR::WIRE_START) : NONE);
  for (s64 n = 20; n < 100; ++n)
    run.Frame(n, MATCH);
  for (s64 n = 100; n < 105; ++n)
    run.Frame(n, GAME_SET);
}
}  // namespace

TEST(CssReload, WireBitsMatchThePadCodec)
{
  GCPadStatus pad{};
  pad.button = PAD_BUTTON_A;
  EXPECT_EQ(Orca::Net::EncodePad(pad)[0] & (CR::WIRE_A | CR::WIRE_START), CR::WIRE_A);
  pad.button = PAD_BUTTON_START;
  EXPECT_EQ(Orca::Net::EncodePad(pad)[0] & (CR::WIRE_A | CR::WIRE_START), CR::WIRE_START);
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

TEST(CssReload, ReloadsAtTheFirstPressAfterTheGuardPlusTheDelay)
{
  Timeline run;
  PlayMatch(run);
  const s64 armed = 100;
  // A press too early (the match end is still playing) does nothing.
  run.Frame(105, RESULTS, Seat(0, CR::WIRE_A));
  s64 n = 106;
  for (; n < armed + CR::ARM_GUARD + 3; ++n)
    run.Frame(n, RESULTS);
  const s64 press = n;
  run.Frame(n++, RESULTS, Seat(1, CR::WIRE_A));
  // A second press while waiting changes nothing.
  run.Frame(n++, RESULTS, Seat(0, CR::WIRE_START));
  for (; n < press + CR::RELOAD_DELAY; ++n)
    run.Frame(n, RESULTS);
  EXPECT_TRUE(run.reloads.empty());
  EXPECT_TRUE(run.Frame(n, RESULTS).reload);
  EXPECT_EQ(run.reloads, (std::vector<s64>{press + CR::RELOAD_DELAY}));
  EXPECT_EQ(run.captures, (std::vector<s64>{10}));
}

TEST(CssReload, LeavesTheResultsAndTheReloadUnchecked)
{
  Timeline run;
  PlayMatch(run);
  s64 n = 105;
  for (; n < 100 + CR::ARM_GUARD; ++n)
    run.Frame(n, RESULTS);
  run.Frame(n++, RESULTS, Seat(0, CR::WIRE_A));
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
  run.Frame(n++, RESULTS, Seat(0, CR::WIRE_A));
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
  for (s64 n = 0; n < 20; ++n)
    run.Frame(n, CSS, n == 10 ? Seat(0, CR::WIRE_START) : NONE);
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
  for (s64 n = 0; n < 20; ++n)
    run.Frame(n, CSS, n == 10 ? Seat(0, CR::WIRE_START) : NONE);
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
  run.Frame(n, RESULTS, Seat(0, CR::WIRE_START));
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
  PlayMatch(run);
  s64 n = 105;
  for (; n < 100 + CR::ARM_GUARD; ++n)
    run.Frame(n, RESULTS);
  run.Frame(n++, RESULTS, Seat(0, CR::WIRE_A));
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
  PlayMatch(run);
  s64 n = 105;
  for (; n < 100 + CR::ARM_GUARD; ++n)
    run.Frame(n, RESULTS);
  const s64 reload = n + CR::RELOAD_DELAY;
  for (; n < reload; ++n)
    run.Frame(n, RESULTS, Seat(0, CR::WIRE_A));  // pressed, then held
  EXPECT_EQ(run.tracker.masked, NONE);
  ASSERT_TRUE(run.Frame(n++, CSS, Seat(0, CR::WIRE_A | CR::WIRE_START)).reload);
  EXPECT_EQ(run.tracker.masked, Seat(0, CR::WIRE_A | CR::WIRE_START));
  run.Frame(n++, CSS, Seat(0, CR::WIRE_A));  // START released
  EXPECT_EQ(run.tracker.masked, Seat(0, CR::WIRE_A));
  run.Frame(n++, CSS, Seat(0, CR::WIRE_A | CR::WIRE_START));  // a new START is not hidden
  EXPECT_EQ(run.tracker.masked, Seat(0, CR::WIRE_A));
  run.Frame(n++, CSS);  // A released
  EXPECT_EQ(run.tracker.masked, NONE);
  run.Frame(n++, CSS, Seat(0, CR::WIRE_A));
  EXPECT_EQ(run.tracker.masked, NONE);
}

// A rollback: the session ran ahead on a guessed press, then the real pads came. Re-running from
// the tracker saved before the first wrong frame must decide what a run on the real pads alone
// decides, here a later reload.
TEST(CssReload, ARerunWithCorrectedPadsDecidesAsTheRealRun)
{
  const s64 guard_end = 100 + CR::ARM_GUARD;
  const s64 guessed = guard_end + 2;
  const s64 real = guard_end + 20;
  const auto pads_for = [](s64 n, s64 press) {
    return n == press ? Seat(1, CR::WIRE_A) : NONE;
  };

  Timeline reference;
  PlayMatch(reference);
  for (s64 n = 105; n <= real + CR::RELOAD_DELAY; ++n)
    reference.Frame(n, RESULTS, pads_for(n, real));

  Timeline run;
  PlayMatch(run);
  std::optional<CR::Tracker> before_guess;
  for (s64 n = 105; n <= guessed + CR::RELOAD_DELAY; ++n)
  {
    if (n == guessed)
      before_guess = run.tracker;
    run.Frame(n, RESULTS, pads_for(n, guessed));
  }
  ASSERT_EQ(run.reloads, (std::vector<s64>{guessed + CR::RELOAD_DELAY}));
  // Roll back to the guessed frame and re-run with the real pads.
  run.tracker = *before_guess;
  run.reloads.clear();
  for (s64 n = guessed; n <= real + CR::RELOAD_DELAY; ++n)
    run.Frame(n, RESULTS, pads_for(n, real));
  EXPECT_EQ(run.reloads, reference.reloads);
  EXPECT_EQ(run.reloads, (std::vector<s64>{real + CR::RELOAD_DELAY}));
}
