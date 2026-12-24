// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <tuple>

#include <gtest/gtest.h>

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Orca/Engine/Module.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/Games/Brawl/OnlineRules.h"
#include "Core/Orca/JitWarm.h"
#include "Core/Orca/Launch.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Orca/UX/UX.h"
#include "Core/Rollback/GameplayRegions.h"

namespace
{
const std::string SYS =
    (std::filesystem::path(__FILE__).parent_path() / "../../../../Data/Sys/").string();

void SetEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  if (value.empty())
    unsetenv(name);
  else
    setenv(name, value.c_str(), 1);
#endif
}

class OrcaPPlus321 : public testing::Test
{
protected:
  void SetUp() override
  {
    old_user = File::GetUserPath(D_USER_IDX);
    directory = File::CreateTempDir();
    File::SetUserPath(D_USER_IDX, directory + DIR_SEP);
    Config::Init();
    SConfig::Init();
    old_ux = Orca::Events::UXCompatVersion();
    Orca::Events::SetUXCompatVersion(Orca::UX::kCompatVersion);
    Orca::Engine::SetModule(&Orca::UX::Builtin());
    old = Orca::LoadProfileFrom(SYS, "PPLUS32", std::nullopt, &error);
    next = Orca::LoadProfileFrom(SYS, "PPLUS321", std::nullopt, &error);
    ASSERT_TRUE(old) << error;
    ASSERT_TRUE(next) << error;
  }

  void TearDown() override
  {
    Orca::SetActiveProfile(std::nullopt);
    Orca::Engine::SetModule(nullptr);
    Orca::Events::SetUXCompatVersion(old_ux);
    SConfig::Shutdown();
    Config::Shutdown();
    File::SetUserPath(D_USER_IDX, old_user);
    File::DeleteDirRecursively(directory);
  }

  std::string old_user, directory, error;
  int old_ux = 0;
  std::optional<Orca::Profile> old, next;
};
}  // namespace

TEST_F(OrcaPPlus321, ReleasePinsAndForcedMachine)
{
  EXPECT_TRUE(next->IsLauncher());
  EXPECT_EQ(next->disc, "RSBE01");
  EXPECT_EQ(next->revision, 2);
  EXPECT_EQ(next->launcher_hash, "1e45a9a7ce1b8837020d15bc1379c21e");
  EXPECT_EQ(next->launcher_hash, old->launcher_hash);
  EXPECT_EQ(next->sd_image, "sd.raw");
  EXPECT_EQ(next->sd_image_hash, "5a9d851ea39afcbe15a1d17e8e42cf5d");
  EXPECT_NE(next->sd_image_hash, old->sd_image_hash);
  EXPECT_EQ(old->sd_image_hash, "5293a846d4de6139fd3ccd61faa9ac8d");
  EXPECT_EQ(next->forced, old->forced);
  EXPECT_EQ(next->save_title, old->save_title);
  EXPECT_EQ(next->kept_code, old->kept_code);
  EXPECT_EQ(next->jit_clear_frame, 2u);
  EXPECT_EQ(next->frame_hook, 0x80017504u);
  EXPECT_EQ(next->frame_hook_word, 0x90170100u);
  EXPECT_EQ(next->boot_nand_frame, 600u);
  EXPECT_EQ(next->min_delay, 4u);
  EXPECT_EQ(old->min_delay, 1u);
  Config::AddLayer(Orca::GenerateConfigLoader(*next));
  EXPECT_TRUE(Config::Get(Config::MAIN_WII_SD_CARD));
  EXPECT_FALSE(Config::Get(Config::MAIN_ALLOW_SD_WRITES));
}

TEST_F(OrcaPPlus321, RollbackModesComeFromTheProfileUnlessTheEnvironmentSays)
{
  const auto modes = [] {
    return std::tuple(Rollback::GameplayOnlyEnabled(), Rollback::GuestRenderSkip::Mode());
  };
  constexpr std::array VARIABLES{"YG_GAMEPLAY_ONLY", "YG_SKIP_GUEST_RENDER"};
  std::array<std::string, 2> before;
  for (std::size_t i = 0; i < VARIABLES.size(); ++i)
  {
    before[i] = Orca::GetEnv(VARIABLES[i]);
    SetEnv(VARIABLES[i], "");
  }
  Orca::SetActiveProfile(std::nullopt);
  EXPECT_EQ(modes(), std::tuple(false, 0));
  Orca::SetActiveProfile(old);  // 3.2 says nothing about them
  EXPECT_EQ(modes(), std::tuple(false, 0));
  Orca::SetActiveProfile(next);
  EXPECT_EQ(modes(), std::tuple(true, 1));
  const std::string key = Rollback::GameplayKeyPart();
  EXPECT_TRUE(key.starts_with("|gameplay=")) << key;
  EXPECT_FALSE(key.starts_with("|gameplay=-")) << key;
  for (const char* variable : VARIABLES)
    SetEnv(variable, "0");
  EXPECT_EQ(modes(), std::tuple(false, 0));
  EXPECT_EQ(Rollback::GameplayKeyPart(), "");
  Orca::SetActiveProfile(old);
  for (const char* variable : VARIABLES)
    SetEnv(variable, "1");
  EXPECT_EQ(modes(), std::tuple(true, 1));
  for (std::size_t i = 0; i < VARIABLES.size(); ++i)
    SetEnv(VARIABLES[i], before[i]);
  Orca::SetActiveProfile(std::nullopt);
}

TEST(OrcaHeldDelay, TheEnvironmentTakesOneToSixFrames)
{
  const std::string before = Orca::GetEnv("ORCA_DELAY");
  for (const char* value : {"", "0", "7", "auto", "1 ", "12", "-1"})
  {
    SetEnv("ORCA_DELAY", value);
    EXPECT_EQ(Orca::Online::DelayFromEnvironment(), std::nullopt) << value;
  }
  SetEnv("ORCA_DELAY", "1");
  EXPECT_EQ(Orca::Online::DelayFromEnvironment(), 1);
  SetEnv("ORCA_DELAY", "6");
  EXPECT_EQ(Orca::Online::DelayFromEnvironment(), 6);
  SetEnv("ORCA_DELAY", before);
}

TEST_F(OrcaPPlus321, TheSdImageMayLieInAnotherFolder)
{
  const std::string before = Orca::GetEnv("ORCA_SD_IMAGE");
  SetEnv("ORCA_SD_IMAGE", "");
  EXPECT_EQ(Orca::LauncherSdImage(*next, "C:/P+/Launcher/Launcher.dol"), "C:/P+/Launcher/sd.raw");
  SetEnv("ORCA_SD_IMAGE", "D:/P+/Wii/card.raw");
  EXPECT_EQ(Orca::LauncherSdImage(*next, "C:/P+/Launcher/Launcher.dol"), "D:/P+/Wii/card.raw");
  SetEnv("ORCA_SD_IMAGE", before);
}

TEST_F(OrcaPPlus321, BothReleasesUseProjectPlusRules)
{
  for (const auto* profile : {&*old, &*next})
  {
    SCOPED_TRACE(profile->game_id);
    Orca::SetActiveProfile(*profile);
    EXPECT_EQ(Orca::UX::Rules::ProfileRuleset(), Orca::Engine::Ruleset::PPlus);
    const auto game = Orca::UX::BrawlGame::Identify(profile);
    EXPECT_EQ(game.id, Orca::UX::BrawlGame::BRAWL_REV2_PPLUS);
    EXPECT_EQ(game.compat, Orca::UX::BrawlGame::BRAWL_REV2_PPLUS_COMPAT);
    EXPECT_TRUE(game.results);
    EXPECT_TRUE(game.music);
    auto wrong = *profile;
    wrong.revision = 1;
    EXPECT_TRUE(Orca::UX::BrawlGame::Identify(&wrong).id.empty());
    wrong = *profile;
    wrong.disc = "RSBP01";
    EXPECT_TRUE(Orca::UX::BrawlGame::Identify(&wrong).id.empty());
  }
}

TEST_F(OrcaPPlus321, CompatibilityKeysSeparateReleasesAndPreserve320)
{
  const auto key = [](const Orca::Profile& profile) {
    Orca::SetActiveProfile(profile);
    Config::AddLayer(Orca::GenerateConfigLoader(profile));
    return Orca::Online::CompatibilityKey();
  };
  const std::string before = key(*old);
  const std::string updated = key(*next);
  EXPECT_NE(before, updated);
  EXPECT_EQ(before, key(*old));
  RecordProperty("PPLUS32", before);
  RecordProperty("PPLUS321", updated);
  // Even a mislabelled card cannot merge the two launcher identities.
  auto same_card = *next;
  same_card.sd_image_hash = old->sd_image_hash;
  EXPECT_NE(before, key(same_card));
}

TEST_F(OrcaPPlus321, LegacyFilesArePinned)
{
  EXPECT_EQ(Orca::HashFile(SYS + "Orca/PPLUS32.ini"), "ea7ba547b132f2957e109c4620160f97");
  EXPECT_EQ(Orca::HashFile(SYS + "Orca/PPLUS32.patches"), "bfdb708c5a14d121be807650893f2d46");
  EXPECT_EQ(Orca::HashFile(SYS + "Orca/PPLUS32.jitwarm"), "8878e3439e5b4db1e44b4e81c28a2dc1");
}

TEST_F(OrcaPPlus321, OnlyBootToCssBodyMovesInGuardedPatches)
{
  std::string a, b;
  ASSERT_TRUE(File::ReadFileToString(SYS + "Orca/PPLUS32.patches", a));
  ASSERT_TRUE(File::ReadFileToString(SYS + "Orca/PPLUS321.patches", b));
  const auto original = Orca::UX::ParseGamePatches(a, &error);
  auto updated = Orca::UX::ParseGamePatches(b, &error);
  ASSERT_TRUE(original) << error;
  ASSERT_TRUE(updated) << error;
  // PPLUS321 adds the new menu song after a match: its code (28 words), its request word and the
  // hook in muSelCharTask::processDefault, with their guards.
  const auto menu_song = [](const Orca::UX::GamePatch& p) {
    return p.original.has_value() && ((p.address >= 0x806F7E00 && p.address < 0x806F7E70) ||
                                      (p.address >= 0x806F7E80 && p.address < 0x806F7E88) ||
                                      (p.address >= 0x806876D4 && p.address < 0x806876E0));
  };
  ASSERT_EQ(std::erase_if(*updated, menu_song), 33u);
  // And the pause menu's photo turned off (4 words, 1 changed).
  const auto photo = [](const Orca::UX::GamePatch& p) {
    return p.original.has_value() && p.address >= 0x800F10DC && p.address < 0x800F10EC;
  };
  ASSERT_EQ(std::erase_if(*updated, photo), 4u);
  // PPLUS321 adds two groups at the end: pads read on the main thread (16 words) and Project+'s
  // light press made to work there (10 words).
  ASSERT_EQ(original->size() + 26, updated->size());
  for (size_t i = original->size(); i < updated->size(); ++i)
  {
    const auto& extra = (*updated)[i];
    EXPECT_TRUE(extra.original.has_value());
    EXPECT_TRUE((extra.address >= 0x80028B20 && extra.address <= 0x80028B58) ||
                extra.address == 0x800171CC || extra.address == 0x80575AEC ||
                extra.address == 0x80575B24 ||
                (extra.address >= 0x806F2674 && extra.address <= 0x806F2690));
  }
  unsigned moved = 0;
  for (size_t i = 0; i < original->size(); ++i)
  {
    const auto& from = (*original)[i];
    const auto& to = (*updated)[i];
    const bool boot = from.address >= 0x80559C20 && from.address <= 0x80559C2C;
    EXPECT_EQ(to.address, from.address - (boot ? 0x18u : 0u));
    EXPECT_EQ(to.original, from.original);
    EXPECT_EQ(to.value, from.value);
    EXPECT_EQ(to.when, from.when);
    EXPECT_EQ(to.joins_previous, from.joins_previous);
    EXPECT_TRUE(to.original.has_value());
    moved += boot;
  }
  EXPECT_EQ(moved, 4u);
}

// Project+'s light press (a trigger past 45 sets the digital L or R bit, unless that port's trigger
// is set to shield) reads the port's setting relative to updateLow's stack, which only lands on
// the settings when the pad thread runs it. With the pads read on the main thread, the patched
// hooks must reach each port's own setting from any stack. This runs the patched instructions,
// from Project+'s hook to the branch back, with a main-thread stack pointer.
TEST_F(OrcaPPlus321, LightPressReadsEachPortsSettingOnAnyThread)
{
  std::string text;
  ASSERT_TRUE(File::ReadFileToString(SYS + "Orca/PPLUS321.patches", text));
  const auto patches = Orca::UX::ParseGamePatches(text, &error);
  ASSERT_TRUE(patches) << error;
  const auto word = [&](u32 address) -> std::optional<u32> {
    for (const auto& patch : *patches)
      if (patch.address == address)
        return patch.value;
    return std::nullopt;
  };
  constexpr u32 SETTINGS = 0x805B7480;  // 12 bytes a port: +0 L, +1 R
  constexpr u32 MAIN_STACK = 0x8048F000;  // any stack but the pad thread's
  for (const auto& [hook, back, field] : {std::tuple{0x80575AECu, 0x80575AF0u, 0u},
                                          std::tuple{0x80575B24u, 0x80575B28u, 1u}})
  {
    for (u32 port = 0; port < 4; ++port)
    {
      std::array<u32, 32> gpr{};
      gpr[1] = MAIN_STACK - 0x530;            // updateLow's frame
      gpr[6] = gpr[1] + 8 + 12 * port;        // its read buffer, this port's row
      u32 pc = hook;
      std::optional<u32> loaded;
      for (int steps = 0; steps < 8 && pc != back; ++steps)
      {
        const auto w = word(pc);
        ASSERT_TRUE(w) << std::hex << pc << " is not patched";
        const u32 op = *w >> 26, d = (*w >> 21) & 31, a = (*w >> 16) & 31, b = (*w >> 11) & 31;
        const u32 imm = *w & 0xFFFF;
        if (op == 18)  // b
        {
          const u32 li = *w & 0x03FFFFFC;
          pc += (li & 0x02000000) ? li - 0x04000000 : li;
          continue;
        }
        if (op == 31 && ((*w >> 1) & 0x3FF) == 40)  // subf
          gpr[d] = gpr[b] - gpr[a];
        else if (op == 15)  // addis
          gpr[d] = (a ? gpr[a] : 0) + (imm << 16);
        else if (op == 34)  // lbz r0
          loaded = (a ? gpr[a] : 0) + static_cast<u32>(static_cast<s32>(static_cast<s16>(imm)));
        else
          FAIL() << std::hex << pc << ": unexpected instruction " << *w;
        pc += 4;
      }
      EXPECT_EQ(pc, back) << std::hex << hook;
      ASSERT_TRUE(loaded) << std::hex << hook;
      EXPECT_EQ(*loaded, SETTINGS + 12 * port + field) << "port " << port << " field " << field;
    }
  }
}

TEST(OrcaPPlus321Launch, EightCharacterProfileName)
{
  std::string error;
  const auto launch = Orca::ParseLaunchIni(
      "[Launch]\nProfile = PPLUS321\nExecutable = Project+ Netplay Launcher.dol\n", &error);
  ASSERT_TRUE(launch) << error;
  EXPECT_EQ(launch->profile, "PPLUS321");
}

TEST(OrcaPPlus321Seed, RecordedForTheNewCard)
{
  std::string bytes;
  ASSERT_TRUE(File::ReadFileToString(SYS + "Orca/PPLUS321.jitwarm", bytes));
  const auto blocks = Orca::JitWarm::Decode(
      std::span(reinterpret_cast<const u8*>(bytes.data()), bytes.size()));
  ASSERT_TRUE(blocks);
  EXPECT_GT(blocks->size(), 20'000u);
  EXPECT_LE(blocks->size(), Orca::JitWarm::MAX_BLOCKS);
  bool early = false;
  for (const auto& block : *blocks)
    early = early || block.when < 30;
  EXPECT_TRUE(early);
  EXPECT_NE(Orca::HashFile(SYS + "Orca/PPLUS321.jitwarm"),
            Orca::HashFile(SYS + "Orca/PPLUS32.jitwarm"));
}
