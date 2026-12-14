// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// When a re-run frame skips Brawl's own scene draws (Rollback/GameplayRegions.h GuestRenderSkip).

#include <gtest/gtest.h>

#include "Core/Rollback/GameplayRegions.h"

using Rollback::GuestRenderSkip::Wanted;

TEST(GuestRenderSkip, SkipsOnlyThePassesItsModeCovers)
{
  // Mode 1: intermediate re-run frames only. Mode 2: every re-run frame. Never a first run.
  EXPECT_TRUE(Wanted(1, true, true, true, true));
  EXPECT_FALSE(Wanted(1, true, false, true, true));
  EXPECT_TRUE(Wanted(2, true, false, true, true));
  EXPECT_FALSE(Wanted(2, false, false, true, true));
  EXPECT_FALSE(Wanted(0, true, true, true, true));
}

TEST(GuestRenderSkip, NotWhileChecksCompareAllOfRam)
{
  EXPECT_FALSE(Wanted(1, true, true, false, true));
  EXPECT_FALSE(Wanted(2, true, false, false, true));
}

TEST(GuestRenderSkip, NotWhileWholeMachineSnapshotsAreInUse)
{
  // On the first frame of a match the gameplay checksum gate reads true from a stale frame
  // counter while the ring still holds whole-machine snapshots. A re-run that skipped draws
  // there would end with other RAM and CPU time than the first run, and the peers desync.
  EXPECT_FALSE(Wanted(1, true, true, true, false));
  EXPECT_FALSE(Wanted(2, true, false, true, false));
}
