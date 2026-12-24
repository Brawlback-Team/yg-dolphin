// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// When a re-run frame skips Brawl's own scene draws (Rollback/GameplayRegions.h GuestRenderSkip).

#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"
#include "Core/HW/Memmap.h"
#include "Core/MemTools.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/GameplayRegions.h"
#include "Core/System.h"

using Rollback::GuestRenderSkip::Wanted;

TEST(GuestRenderSkip, ASnapshotNeverHoldsTheClearedDrawBits)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  auto& system = Core::System::GetInstance();
  auto& memory = system.GetMemory();
  const bool old_wii = system.IsWii();
  system.SetIsWii(false);
  memory.Init();
  EMM::InstallExceptionHandler();
  Common::ScopeGuard clean_up([&] {
    Rollback::Cow::StopTracking();
    EMM::UninstallExceptionHandler();
    memory.Shutdown();
    system.SetIsWii(old_wii);
  });

  // g_gfSceneRoot, its first layer's draw flag, and a byte on the same page that the game writes.
  constexpr u32 root = 0x00400000;
  constexpr u32 draw_flag = root + 0x399;
  constexpr u32 game_byte = root + 0x10;
  memory.Write_U32(0x80000000 | root, 0x0059FF80);
  memory.Write_U8(0x80, draw_flag);
  // Two layers copy their picture to slots 2 and 3.
  constexpr u32 copies = root + 0x4F8;
  memory.Write_U32(0x01020103, copies);
  ASSERT_TRUE(Rollback::Cow::ArmForSystem(system, &memory));

  const u64 snapshot = Rollback::Cow::Snapshot();
  Rollback::GuestRenderSkip::Suppress(system);
  EXPECT_EQ(memory.Read_U8(draw_flag), 0);
  EXPECT_EQ(memory.Read_U32(copies), 0x01FF01FFu);
  memory.Write_U8(1, game_byte);
  // Brawl changes another bit of the same byte (0x8000E590) while the draw bit is cleared.
  memory.Write_U8(0x40, draw_flag);
  memory.Write_U8(5, copies + 1);  // and gives the first layer another slot
  Rollback::GuestRenderSkip::Restore(system);
  EXPECT_EQ(memory.Read_U8(draw_flag), 0xC0);
  EXPECT_EQ(memory.Read_U32(copies), 0x01050103u);

  // A rollback to the start of the skipped frame, when the layer was on.
  ASSERT_TRUE(Rollback::Cow::Restore(snapshot, [](u32, u32, const u8*, const u8*) {}));
  EXPECT_EQ(memory.Read_U8(game_byte), 0);
  EXPECT_EQ(memory.Read_U8(draw_flag), 0x80);
}

TEST(GuestRenderSkip, SkipsOnlyThePassesItsModeCovers)
{
  // Mode 1: intermediate re-run frames only. Mode 2: every re-run frame. Never a first run.
  EXPECT_TRUE(Wanted(1, true, true, true, true));
  EXPECT_FALSE(Wanted(1, true, false, true, true));
  EXPECT_TRUE(Wanted(2, true, false, true, true));
  EXPECT_FALSE(Wanted(2, false, false, true, true));
  EXPECT_FALSE(Wanted(0, true, true, true, true));
  // A session that ended during a re-run leaves `intermediate` set.
  EXPECT_FALSE(Wanted(1, false, true, true, true));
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
