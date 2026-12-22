// SPDX-License-Identifier: GPL-2.0-or-later

// When a match counts as live, what the desync check sees, and what the shipped Brawl region set
// (Sys/Rollback/brawl-gameplay.json) rewinds. Guest memory is written by hand, as the game lays it
// out.

#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <utility>

#include <gtest/gtest.h>
#include <picojson.h>

#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/UX/GamePatches.h"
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

// Game set ends it, not the scene change: the game frees the match's objects in between.
TEST_F(GameplayRegions, AMatchIsLiveFromFrame30UntilGameSet)
{
  constexpr u32 scene_manager = 0x80001000;
  constexpr u32 scene = 0x80001100;
  constexpr u32 rule = 0x80001200;
  constexpr u32 frame = 0x901812A4;
  Write(0x805A0060, scene_manager);
  Write(scene_manager + 4, scene);
  Write(scene, 0x80001300);
  WriteText(0x80001300, "scMelee");
  Write(scene + 0x54, rule);
  WriteHeap(1, 0x80001400, "Fighter1Instance", 0x81000000, 0x1000);
  WriteHeap(2, 0x80001500, "StageInstance", 0x81001000, 0x1000);
  Write(scene + 0xD0, 0x04040000);  // all 4 load objects ready
  Write(frame, 29);
  EXPECT_FALSE(Rollback::IsMatchLive(m_system));
  Write(frame, 30);
  EXPECT_TRUE(Rollback::IsMatchLive(m_system));
  Write(rule + 0x74, 0x01000000);
  EXPECT_FALSE(Rollback::IsMatchLive(m_system));
  Write(rule + 0x74, 0);
  WriteText(0x80001300, "scSelctCharacter");
  EXPECT_FALSE(Rollback::IsMatchLive(m_system));
}

// B-185: while the scene still loads, its heaps exist and its frame counter runs and can pass 30
// before it starts again from 0 (a real P+ fight: game frame 41 at the end of loading). The match
// is live only once every load object is ready (scMelee +0xD0 counts them up to +0xD1).
TEST_F(GameplayRegions, AMatchStillLoadingIsNotLive)
{
  constexpr u32 scene_manager = 0x80001000;
  constexpr u32 scene = 0x80001100;
  constexpr u32 frame = 0x901812A4;
  Write(0x805A0060, scene_manager);
  Write(scene_manager + 4, scene);
  Write(scene, 0x80001300);
  WriteText(0x80001300, "scMelee");
  Write(scene + 0x54, 0x80001200);
  WriteHeap(1, 0x80001400, "Fighter1Instance", 0x81000000, 0x1000);
  WriteHeap(2, 0x80001500, "StageInstance", 0x81001000, 0x1000);
  Write(frame, 41);
  // Values read in that fight: 0004cccc while loading, 0404cccc from the start on.
  Write(scene + 0xD0, 0x0004CCCC);
  EXPECT_FALSE(Rollback::HasMatchStarted(m_system));
  EXPECT_FALSE(Rollback::IsMatchLive(m_system));
  Write(scene + 0xD0, 0x0304CCCC);
  EXPECT_FALSE(Rollback::IsMatchLive(m_system));
  Write(scene + 0xD0, 0x0404CCCC);
  EXPECT_TRUE(Rollback::HasMatchStarted(m_system));
  EXPECT_TRUE(Rollback::IsMatchLive(m_system));
  // No load objects: nothing says the scene is done, so it is not taken as started.
  Write(scene + 0xD0, 0x0000CCCC);
  EXPECT_FALSE(Rollback::IsMatchLive(m_system));
}

// The session key holds a hash of the region set file, byte for byte. With CRLF line ends in a
// Windows checkout and LF in a Linux one, the two builds made different keys and could not join
// each other, so .gitattributes gives the file LF everywhere. A checkout older than that rule keeps
// its CRLF copy until the file is checked out again: this fails there.
TEST(GameplayRegionsKey, TheShippedSetHasLfLineEnds)
{
  const auto sys = std::filesystem::path(__FILE__).parent_path() / "../../../../Data/Sys";
  for (const auto& entry : std::filesystem::directory_iterator(sys / "Rollback"))
  {
    if (entry.path().extension() != ".json")
      continue;
    std::string text;
    ASSERT_TRUE(File::ReadFileToString(entry.path().string(), text)) << entry.path();
    EXPECT_FALSE(text.empty()) << entry.path();
    EXPECT_EQ(text.find('\r'), std::string::npos) << entry.path();
  }
}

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

// A match uses these snapshots only when the set's "require_words" are in RAM. If the shipped patch
// wrote anything else there, they would never turn on, and nothing would say so.
TEST_F(GameplayRegions, TheShippedPatchWritesTheWordsTheSetRequires)
{
  const auto sys = std::filesystem::path(__FILE__).parent_path() / "../../../../Data/Sys";
  std::string text;
  ASSERT_TRUE(File::ReadFileToString((sys / "Orca/PPLUS321.patches").string(), text));
  std::string error;
  const auto patches = Orca::UX::ParseGamePatches(text, &error);
  ASSERT_TRUE(patches) << error;
  ASSERT_TRUE(File::ReadFileToString((sys / "Rollback/brawl-gameplay.json").string(), text));
  picojson::value set;
  ASSERT_TRUE(picojson::parse(set, text).empty());
  const auto& words = set.get("require_words").get<picojson::array>();
  ASSERT_FALSE(words.empty());
  for (const picojson::value& word : words)
  {
    const std::string& address = word.get(0).get<std::string>();
    const auto patch = std::ranges::find(*patches, std::stoul(address, nullptr, 16),
                                         &Orca::UX::GamePatch::address);
    ASSERT_NE(patch, patches->end()) << address;
    EXPECT_EQ(patch->value, std::stoul(word.get(1).get<std::string>(), nullptr, 16)) << address;
  }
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

// A quit from the pause menu frees the match's objects in the frame it takes effect, outside what
// a gameplay-only snapshot rewinds: a rollback over that frame ran the teardown twice and the game
// read a pointer it had already cleared. While the pause menu is open (IfMngr +0xA9, set by
// startPauseMenu and cleared by exitPauseMenu) the whole machine is saved.
TEST_F(GameplayRegions, APausedMatchDoesNotUseGameplayOnlySnapshots)
{
  constexpr u32 scene_manager = 0x80001000;
  constexpr u32 scene = 0x80001100;
  constexpr u32 file_io = 0x80001600;
  constexpr u32 requests = 0x80001700;
  constexpr u32 request_array = 0x80001800;
  constexpr u32 interface_manager = 0x80001900;
  Write(0x805A0060, scene_manager);
  Write(scene_manager + 4, scene);
  Write(scene, 0x80001300);
  WriteText(0x80001300, "scMelee");
  Write(scene + 0x54, 0x80001200);
  WriteHeap(1, 0x80001400, "Fighter1Instance", 0x81000000, 0x1000);
  WriteHeap(2, 0x80001500, "StageInstance", 0x81001000, 0x1000);
  Write(scene + 0xD0, 0x04040000);
  Write(0x901812A4, 3595);
  // No file request queued.
  Write(0x8059FFF4, file_io);
  Write(file_io + 8, requests);
  Write(requests + 0x18, request_array);
  Write(0x805A02D0, interface_manager);
  ASSERT_TRUE(Rollback::IsMatchLive(m_system));
  EXPECT_TRUE(Rollback::CanUseGameplayOnlySnapshots(m_system));
  // Values read in a P+ 3.2.1 match: 1 with the pause menu open, 0 after it closed.
  Write(interface_manager + 0xA8, 0x00010000);
  EXPECT_FALSE(Rollback::CanUseGameplayOnlySnapshots(m_system));
  Write(interface_manager + 0xA8, 0);
  EXPECT_TRUE(Rollback::CanUseGameplayOnlySnapshots(m_system));
  // No interface manager: nothing can be paused.
  Write(0x805A02D0, 0);
  EXPECT_TRUE(Rollback::CanUseGameplayOnlySnapshots(m_system));
}
