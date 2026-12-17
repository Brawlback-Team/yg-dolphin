// SPDX-License-Identifier: GPL-2.0-or-later

// What the desync check sees in a match, and what the shipped Brawl region set
// (Sys/Rollback/brawl-gameplay.json) rewinds. Guest memory is written by hand, as the game lays it
// out.

#include <algorithm>
#include <initializer_list>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/HW/Memmap.h"
#include "Core/Rollback/GameplayRegions.h"
#include "Core/System.h"

namespace
{
class GameplayRegions : public testing::Test
{
protected:
  void SetUp() override
  {
    m_system.SetIsWii(true);
    m_memory.Init();
  }
  void TearDown() override
  {
    m_memory.Shutdown();
    m_system.SetIsWii(m_was_wii);
  }
  // `address` as the game sees it: 0x80000000.. or 0x90000000..
  void Write(u32 address, u32 value) { m_memory.Write_U32(value, address & 0x3FFFFFFF); }
  void WriteText(u32 address, const std::string& text)
  {
    m_memory.CopyToEmu(address & 0x3FFFFFFF, text.c_str(), text.size() + 1);
  }
  void WriteHeap(u32 index, u32 name_at, const std::string& name, u32 start, u32 size)
  {
    WriteText(name_at, name);
    Write(0x80494958 + 16 * index, name_at);
    Write(0x80494958 + 16 * index + 4, start);
    Write(0x80494958 + 16 * index + 8, size);
  }

  Core::System& m_system = Core::System::GetInstance();
  Memory::MemoryManager& m_memory = m_system.GetMemory();
  const bool m_was_wii = m_system.IsWii();
};
}  // namespace

// The desync check in a match: a difference in any of these must change the hash.
TEST_F(GameplayRegions, TheStateHashSeesEveryPartOfTheMatch)
{
  constexpr u32 entries = 0x80002000;
  constexpr u32 owner = 0x80003000;
  constexpr u32 owner_data = 0x80003100;
  constexpr u32 fighter = 0x80004000;
  constexpr u32 modules = 0x80004100;
  constexpr u32 module_list = 0x80004200;
  constexpr u32 posture = 0x80004300;
  constexpr u32 status = 0x80004400;
  constexpr u32 second = 0x244;  // the second player's entry
  Write(0x80624780, entries);
  Write(entries + second, 1);
  Write(entries + second + 0x28, owner);
  Write(owner, owner_data);
  Write(entries + second + 0x34, fighter);
  Write(fighter + 0x60, modules);
  Write(modules + 0xD8, module_list);
  Write(module_list + 0x0C, posture);
  Write(modules + 0x70, status);

  const u64 before = Rollback::GameplayStateHash(m_system);
  for (const auto& [what, address] :
       std::initializer_list<std::pair<const char*, u32>>{{"frame", 0x901812A4},
                                                          {"random seed", 0x805A00BC},
                                                          {"other random seed", 0x805A0424},
                                                          {"library random seed", 0x8059FF58},
                                                          {"damage", owner_data + 0x24},
                                                          {"stocks", owner_data + 0x34},
                                                          {"x position", posture + 0x0C},
                                                          {"y position", posture + 0x10},
                                                          {"action", status + 0x34}})
  {
    Write(address, 5);
    EXPECT_NE(Rollback::GameplayStateHash(m_system), before) << what;
    Write(address, 0);
  }
  EXPECT_EQ(Rollback::GameplayStateHash(m_system), before);
}

TEST_F(GameplayRegions, TheHomeMenuIsRewoundWithItsFileRequestAndHeap)
{
  // The set's "require_words", and a heap table with only the Network heap.
  Write(0x80028B20, 0x4811E060);
  Write(0x800171CC, 0x48011959);
  constexpr u32 network = 0x01000000;
  constexpr u32 network_size = 0x00143800;
  WriteHeap(1, 0x80001000, "Network", 0x80000000 | network, network_size);

  const auto regions = Rollback::ResolveGameplayRegions(m_system);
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
