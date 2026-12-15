// SPDX-License-Identifier: GPL-2.0-or-later

// What the shipped Brawl region set (Sys/Rollback/brawl-gameplay.json) rewinds.

#include <algorithm>
#include <string>

#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"
#include "Core/HW/Memmap.h"
#include "Core/Rollback/GameplayRegions.h"
#include "Core/System.h"

TEST(GameplayRegions, TheHomeMenuIsRewoundWithItsFileRequestAndHeap)
{
  auto& system = Core::System::GetInstance();
  auto& memory = system.GetMemory();
  const bool old_wii = system.IsWii();
  system.SetIsWii(false);
  memory.Init();
  Common::ScopeGuard clean_up([&] {
    memory.Shutdown();
    system.SetIsWii(old_wii);
  });

  // The set's "require_words", and a heap table with only the Network heap.
  memory.Write_U32(0x4811E060, 0x00028B20);
  memory.Write_U32(0x48011959, 0x000171CC);
  constexpr u32 name = 0x00001000;
  constexpr u32 network = 0x01000000;
  constexpr u32 network_size = 0x00143800;
  const std::string text = "Network";
  memory.CopyToEmu(name, text.c_str(), text.size() + 1);
  constexpr u32 entry = 0x00494958 + 16;
  memory.Write_U32(0x80000000 | name, entry);
  memory.Write_U32(0x80000000 | network, entry + 4);
  memory.Write_U32(network_size, entry + 8);

  const auto regions = Rollback::ResolveGameplayRegions(system);
  ASSERT_TRUE(regions);
  const auto rewound = [&](u32 start, u32 size) {
    return std::any_of(regions->include.begin(), regions->include.end(), [&](const auto& r) {
      return r.phys_start <= start && r.phys_end >= start + size;
    });
  };
  // The game loads the HOME menu's file at each unpause. Its request slot, the menu that holds the
  // slot and the heap the file is read into go back together: with one left out, a rollback hands
  // the menu another file's request, the menu frees the wrong buffer, and the heap fills up.
  EXPECT_TRUE(rewound(0x005BF860, 0x5760)) << "file request pool";
  EXPECT_TRUE(rewound(0x00495510, 0xC4)) << "gfHomeMenu";
  EXPECT_TRUE(rewound(network, network_size)) << "Network heap";
}
