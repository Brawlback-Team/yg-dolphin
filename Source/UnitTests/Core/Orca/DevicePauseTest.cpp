// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

// Devices stand still while a match-only rollback runs its frames again (Rollback/DevicePause.h).

#include <filesystem>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Orca/Profile.h"
#include "Core/Rollback/CssReload.h"
#include "Core/Rollback/DevicePause.h"
#include "Core/Rollback/GameplayRegions.h"

using namespace Rollback::DevicePause;

TEST(DevicePause, ProjectPlusHasItInsteadOfTheCharacterSelectReload)
{
  for (const char* const name : {"YG_GAMEPLAY_ONLY", "YG_PAUSE_DEVICES", "YG_CSS_RELOAD"})
  {
    if (!Orca::GetEnv(name).empty())
      GTEST_SKIP() << "the environment overrides the profile";
  }
  const std::string sys =
      (std::filesystem::path(__FILE__).parent_path() / "../../../../Data/Sys/").string();
  std::string error;
  auto profile = Orca::LoadProfileFrom(sys, "PPLUS321", std::nullopt, &error);
  ASSERT_TRUE(profile) << error;
  Orca::SetActiveProfile(*profile);
  EXPECT_TRUE(Enabled());
  EXPECT_FALSE(Rollback::CssReload::Reloader::Wanted());
  const std::string with = Rollback::GameplayKeyPart();
  profile->pause_devices = 0;
  Orca::SetActiveProfile(*profile);
  EXPECT_FALSE(Enabled());
  EXPECT_TRUE(Rollback::CssReload::Reloader::Wanted());
  // Players with and without it must not meet: their clocks differ.
  EXPECT_NE(Rollback::GameplayKeyPart(), with);
  Orca::SetActiveProfile(std::nullopt);
}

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

TEST(DevicePause, ALoadIsDoneInTheMiddleOfAFieldOnEveryMachine)
{
  constexpr s64 FIELD = 1000;
  // Finished just before or just after the retrace at 8000: done in the middle of field 8 on both.
  EXPECT_EQ(FileDoneAt(7, 7980, FIELD), 8500);
  EXPECT_EQ(FileDoneAt(7, 8020, FIELD), 8500);
  // A load of several fields: the first middle it fits in.
  EXPECT_EQ(FileDoneAt(7, 10100, FIELD), 10500);
  EXPECT_EQ(FileDoneAt(7, 10700, FIELD), 11500);
  // Back from the sleep a little late: on time, not another field later.
  EXPECT_EQ(FileDoneAt(7, 8503, FIELD), 8500);
}
