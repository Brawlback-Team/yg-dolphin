// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

// Devices stand still while a match-only rollback runs its frames again (Rollback/DevicePause.h).

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Rollback/DevicePause.h"

using namespace Rollback::DevicePause;

TEST(DevicePause, OnlyTheEmulatedGpuRunsOn)
{
  // GXDrawDone waits for these.
  EXPECT_TRUE(RunsDuringPause("SyncGPUCallback"));
  EXPECT_TRUE(RunsDuringPause("SetTokenFinish"));
  EXPECT_TRUE(RunsDuringPause("CPInterrupt"));
  for (const char* const device : {"VICallback", "DSPCallback", "AudioDMACallback", "DecCallback",
                                   "IPC_HLE_UpdateCallback", "FinishReadDVDThread", "IPCEvent"})
  {
    EXPECT_FALSE(RunsDuringPause(device)) << device;
  }
}

TEST(DevicePause, AFileLoadKeepsItsPlaceInTheVideoField)
{
  constexpr s64 FIELD = 12'162'150;
  EXPECT_EQ(WithoutWholeFields(0, FIELD), 0);
  EXPECT_EQ(WithoutWholeFields(2 * FIELD, FIELD), 0);
  EXPECT_EQ(WithoutWholeFields(2 * FIELD + 700, FIELD), 700);
  // Slightly less than two fields is two fields and a little early, not one and a lot late.
  EXPECT_EQ(WithoutWholeFields(2 * FIELD - 700, FIELD), -700);
  // Before the video interface is set up.
  EXPECT_EQ(WithoutWholeFields(5, 0), 5);
}
