// SPDX-License-Identifier: GPL-2.0-or-later

#include <map>
#include <optional>
#include <string>

#include <gtest/gtest.h>
#include <picojson.h>

#include "Core/Rollback/FileLoadHold.h"
#include "Core/Rollback/GameplayRegions.h"

using namespace Rollback::FileLoadHold;

namespace
{
// The block in Data/Sys/Rollback/brawl-gameplay.json.
constexpr const char* BRAWL_BLOCK = R"({
  "manager": "0x8059FFF4",
  "thread_flags": "0x98",
  "thread_may_run": "0x20",
  "pool": "0x10",
  "pool_in_use": "0x4",
  "pool_in_use_words": "0x4",
  "pool_requests": "0x8",
  "slots": 128,
  "request_size": "0xA4",
  "request_ready": "0x18",
  "request_done": "0x17",
  "request_done_bit": "0x20",
  "request_path": "0x24",
  "path_max": "0x7F",
  "wait_for_retrace": "0x801E892C"
})";

picojson::value Parse(const std::string& text)
{
  picojson::value v;
  EXPECT_TRUE(picojson::parse(v, text).empty());
  return v;
}

std::string WithField(const std::string& key, const std::string& value)
{
  picojson::value v = Parse(BRAWL_BLOCK);
  v.get<picojson::object>()[key] = picojson::value(value);
  return v.serialize();
}

std::string WithoutField(const std::string& key)
{
  picojson::value v = Parse(BRAWL_BLOCK);
  v.get<picojson::object>().erase(key);
  return v.serialize();
}

// Big-endian guest memory, one byte per address.
struct FakeRam
{
  std::map<u32, u8> bytes;
  void Write32(u32 a, u32 v)
  {
    for (int i = 0; i < 4; ++i)
      bytes[a + i] = static_cast<u8>(v >> (24 - 8 * i));
  }
  void Write8(u32 a, u8 v) { bytes[a] = v; }
  std::optional<u32> Read32(u32 a) const
  {
    u32 v = 0;
    for (int i = 0; i < 4; ++i)
    {
      const auto it = bytes.find(a + i);
      v = (v << 8) | (it == bytes.end() ? 0 : it->second);
    }
    return v;
  }
  std::optional<u8> Read8(u32 a) const
  {
    const auto it = bytes.find(a);
    return it == bytes.end() ? 0 : it->second;
  }
};

constexpr u32 MANAGER = 0x805BF2B0;
constexpr u32 POOL = 0x805C0000;
constexpr u32 IN_USE = 0x805C1000;
constexpr u32 REQUESTS = 0x805C2000;

FakeRam PoolWithRequests()
{
  FakeRam ram;
  ram.Write32(0x8059FFF4, MANAGER);
  ram.Write32(MANAGER + 0x10, POOL);
  ram.Write32(POOL + 0x4, IN_USE);
  ram.Write32(POOL + 0x8, REQUESTS);
  return ram;
}

std::optional<std::vector<u32>> Pending(const FakeRam& ram)
{
  const Layout layout = *ParseLayout(Parse(BRAWL_BLOCK));
  return PendingRequests(
      layout, [&](u32 a) { return ram.Read32(a); }, [&](u32 a) { return ram.Read8(a); });
}
}  // namespace

TEST(FileLoadHold, ParsesBrawlBlock)
{
  const auto layout = ParseLayout(Parse(BRAWL_BLOCK));
  ASSERT_TRUE(layout);
  EXPECT_EQ(layout->manager, 0x8059FFF4u);
  EXPECT_EQ(layout->thread_flags, 0x98u);
  EXPECT_EQ(layout->thread_may_run, 0x20);
  EXPECT_EQ(layout->slots, 128u);
  EXPECT_EQ(layout->request_size, 0xA4u);
  EXPECT_EQ(layout->request_done_bit, 0x20);
  EXPECT_EQ(layout->path_max, 0x7Fu);
  EXPECT_EQ(layout->wait_for_retrace, 0x801E892Cu);
}

TEST(FileLoadHold, RefusesIncompleteOrWrongBlock)
{
  EXPECT_FALSE(ParseLayout(Parse("[]")));
  EXPECT_FALSE(ParseLayout(Parse(WithoutField("wait_for_retrace"))));
  EXPECT_FALSE(ParseLayout(Parse(WithoutField("request_done_bit"))));
  EXPECT_FALSE(ParseLayout(Parse(WithField("manager", "0x1000"))));
  EXPECT_FALSE(ParseLayout(Parse(WithField("wait_for_retrace", "0x90000000"))));
  EXPECT_FALSE(ParseLayout(Parse(WithField("thread_may_run", "0x100"))));
  EXPECT_FALSE(ParseLayout(Parse(WithField("thread_may_run", "0"))));
  EXPECT_FALSE(ParseLayout(Parse(WithField("slots", "0"))));
  EXPECT_FALSE(ParseLayout(Parse(WithField("request_size", "twelve"))));
}

TEST(FileLoadHold, NoPoolMeansNotKnown)
{
  FakeRam ram;
  EXPECT_FALSE(Pending(ram));
  ram.Write32(0x8059FFF4, MANAGER);
  EXPECT_FALSE(Pending(ram));
}

TEST(FileLoadHold, FindsRequestsNotFinished)
{
  FakeRam ram = PoolWithRequests();
  ASSERT_TRUE(Pending(ram));
  EXPECT_TRUE(Pending(ram)->empty());

  // Slot 0 in use, not ready, not done: pending.
  ram.Write32(IN_USE + 4, 0x1);
  // Slot 1 free, though its words look pending.
  // Slot 2 in use and ready (bits 12..19 of +0x18 = 1).
  ram.Write32(IN_USE + 4, 0x1 | 0x4);
  ram.Write32(REQUESTS + 2 * 0xA4 + 0x18, 1u << 12);
  // Slot 33 (second word) in use, done by the thread (+0x17 & 0x20).
  ram.Write32(IN_USE + 8, 0x2);
  ram.Write8(REQUESTS + 33 * 0xA4 + 0x17, 0x20);
  // Slot 40 in use, other flags only: pending.
  ram.Write32(IN_USE + 8, 0x2 | 0x100);
  ram.Write8(REQUESTS + 40 * 0xA4 + 0x17, 0x03);

  const auto pending = Pending(ram);
  ASSERT_TRUE(pending);
  EXPECT_EQ(*pending, (std::vector<u32>{REQUESTS, REQUESTS + 40 * 0xA4}));
}

TEST(FileLoadHold, ParksInAMatchAndLetsRunAfter)
{
  Machine m(600);
  EXPECT_EQ(m.Step(false, false, false), Action::None);
  EXPECT_EQ(m.Step(true, false, false), Action::Park);
  EXPECT_EQ(m.Step(true, false, false), Action::Park);
  // Game set or the session ended: the thread runs again, once.
  EXPECT_EQ(m.Step(false, false, false), Action::Run);
  EXPECT_EQ(m.Step(false, true, false), Action::None);
}

TEST(FileLoadHold, RunsAgainWhenALoadBringsBackTheParkedThread)
{
  Machine m(600);
  EXPECT_EQ(m.Step(true, false, false), Action::Park);
  // Game set: the thread runs again. Then a rollback at the same boundary loads the frame before,
  // whose RAM still has the thread parked; the re-run's game set must let it run again.
  EXPECT_EQ(m.Step(false, false, false), Action::Run);
  m.Loaded(true);
  EXPECT_EQ(m.Step(false, false, false), Action::Run);
  EXPECT_EQ(m.Step(false, false, false), Action::None);
  // A load whose RAM has the thread free changes nothing.
  m.Loaded(false);
  EXPECT_EQ(m.Step(false, false, false), Action::None);
}

TEST(FileLoadHold, HoldsUntilEveryRequestIsDone)
{
  Machine m(600);
  EXPECT_EQ(m.Step(true, false, false), Action::Park);
  EXPECT_EQ(m.Step(true, true, false), Action::StartHold);
  EXPECT_TRUE(m.Holding());
  EXPECT_EQ(m.Step(true, true, true), Action::Wait);
  EXPECT_EQ(m.Step(true, true, true), Action::Wait);
  EXPECT_EQ(m.Step(true, false, true), Action::Release);
  EXPECT_FALSE(m.Holding());
  EXPECT_EQ(m.Waits(), 3);
  EXPECT_EQ(m.Step(true, false, false), Action::Park);
}

TEST(FileLoadHold, NeedsTheGameplaySetsPatchWords)
{
  // brawl-gameplay.json's require_words (the P+ pad patch). Without them (vanilla Brawl) the match
  // keeps whole-machine snapshots, and the hold is off (OnBoundary's `active`).
  const std::vector<std::pair<u32, u32>> words{{0x80028B20, 0x4811E060},
                                               {0x800171CC, 0x48011959}};
  FakeRam ram;
  const auto read32 = [&](u32 a) { return ram.Read32(a); };
  EXPECT_FALSE(Rollback::RequiredWordsMatch(words, read32));
  ram.Write32(0x80028B20, 0x4811E060);
  EXPECT_FALSE(Rollback::RequiredWordsMatch(words, read32));
  ram.Write32(0x800171CC, 0x48011959);
  EXPECT_TRUE(Rollback::RequiredWordsMatch(words, read32));
  // A word that cannot be read does not match.
  EXPECT_FALSE(Rollback::RequiredWordsMatch(words, [](u32) { return std::optional<u32>(); }));
  EXPECT_TRUE(Rollback::RequiredWordsMatch({}, read32));
}

TEST(FileLoadHold, MatchStartWithARequestHoldsFirst)
{
  // Entering a match while a request is pending: hold first, the thread is parked at release.
  Machine m(600);
  EXPECT_EQ(m.Step(true, true, false), Action::StartHold);
  EXPECT_EQ(m.Step(true, false, true), Action::Release);
  EXPECT_EQ(m.Step(false, false, false), Action::Run);
}

TEST(FileLoadHold, GivesUpAtTheLimitAndStaysOffForTheMatch)
{
  Machine m(3);
  EXPECT_EQ(m.Step(true, true, false), Action::StartHold);
  EXPECT_EQ(m.Step(true, true, true), Action::Wait);
  EXPECT_EQ(m.Step(true, true, true), Action::Wait);
  EXPECT_EQ(m.Step(true, true, true), Action::GiveUp);
  EXPECT_FALSE(m.Holding());
  // The rest of the match: no hold, no park.
  EXPECT_EQ(m.Step(true, true, false), Action::None);
  EXPECT_EQ(m.Step(true, false, false), Action::None);
  // The next match holds again.
  EXPECT_EQ(m.Step(false, false, false), Action::None);
  EXPECT_EQ(m.Step(true, true, false), Action::StartHold);
}

TEST(FileLoadHold, DropsAHoldWhoseWaitDidNotComeBack)
{
  Machine m(600);
  EXPECT_EQ(m.Step(true, true, false), Action::StartHold);
  // The hook fires but not from the wait (emulation restarted): a new decision, not a release.
  EXPECT_EQ(m.Step(false, false, false), Action::Run);
  EXPECT_FALSE(m.Holding());
  EXPECT_EQ(m.Step(true, true, false), Action::StartHold);
  EXPECT_EQ(m.Step(true, true, false), Action::StartHold);
}

namespace
{
constexpr u32 HEAD = 0x805A0678, TAIL = 0x805A067C, ALARM = 0x805BF420, THREAD = 0x805BF4E8;

Layout::Wake BrawlWake()
{
  picojson::value v = Parse(BRAWL_BLOCK);
  v.get<picojson::object>()["wake"] = Parse(R"({"queue_head": "0x805A0678",
    "queue_tail": "0x805A067C", "alarm": "0x805BF420", "thread": "0x805BF4E8",
    "alarm_tag": "0x4", "alarm_fire": "0x8", "alarm_prev": "0x10", "alarm_next": "0x14",
    "system_time_bias": "0x800030D8"})");
  const auto layout = ParseLayout(v);
  EXPECT_TRUE(layout && layout->wake);
  return layout && layout->wake ? *layout->wake : Layout::Wake{};
}

void PutAlarm(FakeRam& ram, u32 alarm, u32 tag, s64 fire, u32 prev, u32 next)
{
  ram.Write32(alarm + 0x4, tag);
  ram.Write32(alarm + 0x8, static_cast<u32>(static_cast<u64>(fire) >> 32));
  ram.Write32(alarm + 0xC, static_cast<u32>(fire));
  ram.Write32(alarm + 0x10, prev);
  ram.Write32(alarm + 0x14, next);
}

std::vector<u32> Queue(const FakeRam& ram)
{
  std::vector<u32> out;
  for (u32 a = *ram.Read32(HEAD); a && out.size() < 10; a = *ram.Read32(a + 0x14))
    out.push_back(a);
  return out;
}

std::optional<s64> Move(FakeRam& ram, s64 now)
{
  return MoveAlarmToNow(
      BrawlWake(), now, [&](u32 a) { return ram.Read32(a); },
      [&](u32 a, u32 v) { ram.Write32(a, v); });
}
}  // namespace

TEST(FileLoadHold, WakeMovesTheFileThreadsAlarmToNow)
{
  // Queue in fire order: A (fires 100), the file thread's alarm (fires 5000), B (fires 9000).
  constexpr u32 A = 0x805B0000, B = 0x805B1000;
  FakeRam ram;
  PutAlarm(ram, A, 0x1111, 100, 0, ALARM);
  PutAlarm(ram, ALARM, THREAD, 5000, A, B);
  PutAlarm(ram, B, 0x2222, 9000, ALARM, 0);
  ram.Write32(HEAD, A);
  ram.Write32(TAIL, B);

  // Now = 50: it moves to the head, before A.
  EXPECT_EQ(Move(ram, 50), 4950);
  EXPECT_EQ(Queue(ram), (std::vector<u32>{ALARM, A, B}));
  EXPECT_EQ(*ram.Read32(ALARM + 0x10), 0u);
  EXPECT_EQ(*ram.Read32(A + 0x10), ALARM);
  EXPECT_EQ(*ram.Read32(TAIL), B);
  EXPECT_EQ(*ram.Read32(ALARM + 0xC), 50u);

  // Now = 9500 (fire time ahead by -9450 is fine): it moves to the tail, after B.
  EXPECT_EQ(Move(ram, 9500), 50 - 9500);
  EXPECT_EQ(Queue(ram), (std::vector<u32>{A, B, ALARM}));
  EXPECT_EQ(*ram.Read32(TAIL), ALARM);
  EXPECT_EQ(*ram.Read32(ALARM + 0x10), B);
  EXPECT_EQ(*ram.Read32(B + 0x14), ALARM);

  // A negative system time (the Wii's bias makes it one) keeps the order right.
  EXPECT_EQ(Move(ram, -4294967296LL + 70), 9500 - (-4294967296LL + 70));
  EXPECT_EQ(Queue(ram), (std::vector<u32>{ALARM, A, B}));
}

TEST(FileLoadHold, WakeLeavesOtherAlarmsAlone)
{
  FakeRam ram;
  // Not queued: nothing changes.
  PutAlarm(ram, ALARM, THREAD, 5000, 0, 0);
  EXPECT_FALSE(Move(ram, 50));
  EXPECT_EQ(*ram.Read32(ALARM + 0xC), 5000u);
  // Queued, but not the file thread's sleep.
  ram.Write32(HEAD, ALARM);
  ram.Write32(TAIL, ALARM);
  ram.Write32(ALARM + 0x4, 0x805B0000);
  EXPECT_FALSE(Move(ram, 50));
  EXPECT_EQ(*ram.Read32(ALARM + 0xC), 5000u);
}
