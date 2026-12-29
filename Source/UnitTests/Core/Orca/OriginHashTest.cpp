// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Keyframe.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/Rollback.h"

namespace
{
constexpr int ORIGIN_FRAME = 229;

std::shared_ptr<const Rollback::MachineImage> Origin()
{
  auto image = std::make_shared<Rollback::MachineImage>();
  image->mem1.assign(32u << 20, 1);
  image->mem2.assign(64u << 20, 2);
  image->layout.disc = "disc";
  return image;
}

// The hash a match computes in a private doubles room whose welcome has this `stateFriends` field.
std::optional<std::string> HashInRoom(const std::shared_ptr<const Rollback::MachineImage>& origin,
                                      const std::string& state_friends)
{
  using Orca::Net::RoomTestStep;
  Orca::Net::RoomOptions options;
  options.room_code = "roomtest";
  options.compatibility = "test";
  options.joining = true;
  options.pplus = true;
  const std::string welcome = fmt::format(
      R"({{"t":"welcome","me":"me","host":"a","lifecycle":"game",{}
          "room":{{"queue":"private","doubles":true,"size":4}},
          "players":[{{"id":"a"}},{{"id":"me"}}],
          "participants":[{{"id":"a","connectionId":"a","slot":0}},
                          {{"id":"me","connectionId":"me","slot":1}}]}})",
      state_friends);
  std::optional<std::string> hash;
  Orca::Net::TraceRoomForTest(options, {{RoomTestStep::Kind::Message, 0, welcome}},
                              [&](Orca::Net::YouGameRoom& room) {
    hash = Rollback::OnlineMatch::PumpOriginHashForTest(origin, ORIGIN_FRAME, &room);
  });
  return hash;
}
}  // namespace

TEST(OrcaOriginHash, OnlyARoomWithStateJoinsHashesTheOrigin)
{
  if (Orca::Net::StateBuild().empty())
    GTEST_SKIP() << "this build has no state joins";
  Orca::Profile profile;
  profile.game_id = "RSBE01";
  Orca::SetActiveProfile(profile);
  const Common::ScopeGuard cleanup([] { Orca::SetActiveProfile(std::nullopt); });
  const auto origin = Origin();

  EXPECT_FALSE(Rollback::OnlineMatch::PumpOriginHashForTest(origin, ORIGIN_FRAME, nullptr));
  EXPECT_FALSE(HashInRoom(origin, ""));
  EXPECT_FALSE(HashInRoom(origin, R"("stateFriends":false,)"));

  const Orca::Net::JoinStateOrigin expected(origin, ORIGIN_FRAME, "RSBE01");
  ASSERT_FALSE(expected.Digest().empty());
  EXPECT_EQ(HashInRoom(origin, R"("stateFriends":true,)"), expected.Digest());
}
