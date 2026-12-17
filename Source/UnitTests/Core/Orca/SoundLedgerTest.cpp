// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

// Sounds across a gameplay-only rollback (Rollback/SoundLedger.h).

#include <optional>
#include <set>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Rollback/SoundLedger.h"

using Rollback::SoundLedger;

namespace
{
constexpr SoundLedger::Request CHARGE{0x1717, 0x54};
constexpr SoundLedger::Request HIT{0x129f, 0x5a};

// The game's side: its sound table goes on through a rollback and gives every start a new number.
struct Game
{
  SoundLedger ledger{8};
  std::set<u32> playing;
  u32 next = 0x100;

  u32 Play(const SoundLedger::Request& request)
  {
    if (const auto number =
            ledger.Reuse(request, [this](u32 n) { return playing.contains(n); }))
    {
      return *number;
    }
    const u32 number = next;
    next += 0x100;
    playing.insert(number);
    ledger.Started(request, number);
    return number;
  }
  void Stop(u32 number) { playing.erase(number); }
  void Begin(int frame)
  {
    ledger.BeginFrame(frame);
    while (const auto number = ledger.TakeStop())
      Stop(*number);
  }
};
}  // namespace

TEST(OrcaSoundLedger, AReRunKeepsOneCopyThatTheGameCanStop)
{
  Game game;
  game.Begin(10);
  const u32 first = game.Play(CHARGE);
  game.Begin(11);
  game.Begin(12);
  // Back to the start of frame 10: the fighter forgets its number, the sound plays on.
  game.Begin(10);
  const u32 again = game.Play(CHARGE);
  EXPECT_EQ(again, first);
  EXPECT_EQ(game.playing.size(), 1u);
  game.Begin(11);
  game.Begin(12);
  game.Begin(13);
  game.Stop(again);
  EXPECT_TRUE(game.playing.empty());
}

TEST(OrcaSoundLedger, AReRunThatStartsNoSoundStopsTheOldOne)
{
  Game game;
  game.Begin(10);
  game.Play(CHARGE);
  const u32 hit = game.Play(HIT);
  game.Begin(11);
  game.Begin(10);
  EXPECT_EQ(game.Play(HIT), hit);
  EXPECT_EQ(game.playing.size(), 2u);  // not before the frame has run
  game.Begin(11);
  EXPECT_EQ(game.playing, std::set<u32>{hit});
  EXPECT_EQ(game.ledger.Stopped(), 1);
}

TEST(OrcaSoundLedger, ASoundOfALaterFrameIsLeftUntilThatFrameReRuns)
{
  Game game;
  game.Begin(10);
  game.Begin(11);
  const u32 charge = game.Play(CHARGE);
  game.Begin(12);
  game.Begin(10);
  EXPECT_TRUE(game.playing.contains(charge));
  game.Begin(11);
  EXPECT_EQ(game.Play(CHARGE), charge);
  game.Begin(12);
  EXPECT_EQ(game.playing, std::set<u32>{charge});
}

TEST(OrcaSoundLedger, SurvivesRollbackAfterRollback)
{
  Game game;
  game.Begin(10);
  const u32 first = game.Play(CHARGE);
  for (int i = 0; i < 5; ++i)
  {
    game.Begin(11);
    game.Begin(10);
    EXPECT_EQ(game.Play(CHARGE), first);
  }
  game.Begin(11);
  EXPECT_EQ(game.playing, std::set<u32>{first});
}

TEST(OrcaSoundLedger, TwoOfTheSameSoundInOneFrameStayTwo)
{
  Game game;
  game.Begin(10);
  const u32 a = game.Play(HIT);
  const u32 b = game.Play(HIT);
  ASSERT_NE(a, b);
  game.Begin(10);
  EXPECT_EQ(game.Play(HIT), a);
  EXPECT_EQ(game.Play(HIT), b);
  game.Begin(11);
  EXPECT_EQ(game.playing.size(), 2u);
}

TEST(OrcaSoundLedger, AnotherOwnersSoundIsNotReused)
{
  Game game;
  game.Begin(10);
  const u32 mine = game.Play(CHARGE);
  game.Begin(10);
  const u32 theirs = game.Play({CHARGE.id, CHARGE.owner + 1});
  EXPECT_NE(mine, theirs);
  game.Begin(11);
  EXPECT_EQ(game.playing, std::set<u32>{theirs});
}

TEST(OrcaSoundLedger, ASoundTheGameHasStoppedStartsAgain)
{
  Game game;
  game.Begin(10);
  const u32 first = game.Play(CHARGE);
  game.Begin(11);
  game.Stop(first);
  game.Begin(10);
  EXPECT_NE(game.Play(CHARGE), first);
  game.Begin(11);
  EXPECT_EQ(game.playing.size(), 1u);
}

TEST(OrcaSoundLedger, AFrameRunForTheFirstTimeNeverReuses)
{
  Game game;
  game.Begin(10);
  const u32 a = game.Play(HIT);
  game.Begin(11);
  EXPECT_NE(game.Play(HIT), a);
  EXPECT_EQ(game.ledger.Reused(), 0);
}

TEST(OrcaSoundLedger, AWholeMachineLoadLeavesNothingToReuseOrStop)
{
  Game game;
  game.Begin(9);
  const u32 before = game.Play(HIT);
  game.Begin(10);
  game.Play(CHARGE);
  game.Begin(11);
  game.playing = {before};  // the load puts the sound system back too
  game.ledger.SoundRewound(10);
  game.Begin(10);
  game.Play(CHARGE);
  EXPECT_EQ(game.ledger.Reused(), 0);
  game.Begin(11);
  EXPECT_EQ(game.ledger.Stopped(), 0);
  EXPECT_EQ(game.playing.size(), 2u);
}

// A number waiting to be stopped may belong to another sound after either.
TEST(OrcaSoundLedger, ClearAndAWholeMachineLoadForgetStopsToo)
{
  for (const bool clear : {true, false})
  {
    SoundLedger ledger{8};
    ledger.BeginFrame(10);
    ledger.Started(CHARGE, 0x100);
    ledger.BeginFrame(10);
    ledger.BeginFrame(11);
    if (clear)
      ledger.Clear();
    else
      ledger.SoundRewound(10);
    EXPECT_EQ(ledger.TakeStop(), std::nullopt) << clear;
  }
}

TEST(OrcaSoundLedger, AFrameNoLoadCanReachIsForgotten)
{
  Game game;
  for (int frame = 10; frame < 20; ++frame)
  {
    game.Begin(frame);
    if (frame == 10)
      game.Play(HIT);
  }
  game.Begin(10);
  game.Play(HIT);
  EXPECT_EQ(game.ledger.Reused(), 0);
}
