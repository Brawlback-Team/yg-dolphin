// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <cstdio>

#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "Common/CPUDetect.h"
#include "Common/CommonTypes.h"
#include "Common/MemArena.h"
#include "Common/ScopeGuard.h"
#include "Core/Core.h"
#include "Core/MemTools.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Granules.h"
#include "Core/Rollback/Rollback.h"

namespace
{
// ---- The tracker over real shared memory and real write faults ----

// Two areas (like MEM1 and MEM2), each mapped twice like Dolphin's RAM view and a fastmem view,
// plus the tracker's private aliases.
class CowMemory
{
public:
  CowMemory()
  {
    m_page = Rollback::Cow::PageSize();
    m_sizes = {16 * m_page, 24 * m_page};
    m_arena.GrabSHMSegment(m_sizes[0] + m_sizes[1], "orca-cow-test");
    for (int a = 0; a < 2; ++a)
    {
      const s64 offset = a == 0 ? 0 : static_cast<s64>(m_sizes[0]);
      for (int v = 0; v < 3; ++v)
        m_views[a][v] = static_cast<u8*>(m_arena.CreateView(offset, m_sizes[a]));
    }
  }

  ~CowMemory()
  {
    for (int a = 0; a < 2; ++a)
    {
      for (u8* view : m_views[a])
        m_arena.ReleaseView(view, m_sizes[a]);
    }
    m_arena.ReleaseSHMSegment();
  }

  bool Arm()
  {
    const std::vector<Rollback::Cow::Area> areas{
        {m_views[0][2], 0, static_cast<u32>(m_sizes[0])},
        {m_views[1][2], 0x10000000, static_cast<u32>(m_sizes[1])}};
    std::vector<Rollback::Cow::View> views;
    for (int a = 0; a < 2; ++a)
    {
      for (int v = 0; v < 2; ++v)
        views.push_back({m_views[a][v], areas[a].physical_address, areas[a].size, true});
    }
    return Rollback::Cow::Arm(this, areas, views);
  }

  // A write through view `v` (0 or 1), as a plain store or a memcpy that may cross pages.
  void Write(std::mt19937& rng)
  {
    const int a = static_cast<int>(rng() % 2);
    const int v = static_cast<int>(rng() % 2);
    u8* const base = m_views[a][v];
    const std::size_t offset = rng() % m_sizes[a];
    if (rng() % 2)
    {
      *reinterpret_cast<volatile u8*>(base + offset) = static_cast<u8>(rng());
    }
    else
    {
      u8 buffer[300];
      for (u8& b : buffer)
        b = static_cast<u8>(rng());
      const std::size_t length = std::min(sizeof(buffer), m_sizes[a] - offset);
      std::memcpy(base + offset, buffer, length);
    }
  }

  std::vector<u8> Copy() const
  {
    std::vector<u8> copy(m_views[0][2], m_views[0][2] + m_sizes[0]);
    copy.insert(copy.end(), m_views[1][2], m_views[1][2] + m_sizes[1]);
    return copy;
  }

  u64 Hash() const
  {
    return Rollback::RamChecksum({m_views[0][2], m_sizes[0]}, {m_views[1][2], m_sizes[1]});
  }

  u8* View(int area, int view) { return m_views[area][view]; }
  std::size_t Size(int area) const { return m_sizes[area]; }
  // Where a physical address (as Arm maps the areas) sits in Copy().
  std::size_t Offset(u32 physical) const
  {
    return physical >= 0x10000000 ? m_sizes[0] + (physical - 0x10000000) : physical;
  }

private:
  Common::MemArena m_arena;
  std::size_t m_page = 0;
  std::array<std::size_t, 2> m_sizes{};
  std::array<std::array<u8*, 3>, 2> m_views{};
};

void WriteFaultsRestoreAndChecksum(bool granules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(granules);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    std::mt19937 rng(99);
    std::vector<std::pair<u64, std::vector<u8>>> ring;
    std::vector<u64> hashes;
    for (int step = 0; step < 300; ++step)
    {
      const int writes = static_cast<int>(rng() % 40);
      for (int w = 0; w < writes; ++w)
        memory.Write(rng);
      if (step % 7 == 6 && ring.size() > 1)
      {
        const std::size_t target = rng() % ring.size();
        std::size_t changed = 0;
        // Each changed granule is reported once, before it is overwritten, with both versions,
        // and every byte that changes is in one.
        const std::vector<u8> live_before = memory.Copy();
        std::vector<u8> reported(live_before.size(), 0);
        bool reported_ok = true;
        int alongside = 0;
        ASSERT_TRUE(Rollback::Cow::Restore(
            ring[target].first,
            [&](u32 physical, u32 length, const u8* live, const u8* saved) {
              changed += length;
              const std::size_t at = memory.Offset(physical);
              reported_ok &= std::memcmp(live, &live_before[at], length) == 0 &&
                             std::memcmp(saved, &ring[target].second[at], length) == 0 &&
                             std::memcmp(live, saved, length) != 0;
              for (std::size_t i = at; i < at + length; ++i)
                reported_ok &= reported[i]++ == 0;
            },
            [&] { ++alongside; }));
        EXPECT_TRUE(reported_ok) << "step " << step;
        EXPECT_EQ(alongside, 1) << "step " << step;
        for (std::size_t i = 0; i < live_before.size(); ++i)
        {
          if (live_before[i] != ring[target].second[i] && !reported[i])
          {
            ADD_FAILURE() << "step " << step << ": byte " << i << " changed unreported";
            break;
          }
        }
        ASSERT_EQ(memory.Copy(), ring[target].second) << "step " << step;
        ring.resize(target + 1);
        hashes.resize(target + 1);
        continue;
      }
      if (ring.size() == 6)
      {
        Rollback::Cow::Drop(ring.front().first);
        ring.erase(ring.begin());
        hashes.erase(hashes.begin());
      }
      ring.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
      hashes.push_back(memory.Hash());
      for (std::size_t i = 0; i < ring.size(); ++i)
        ASSERT_EQ(Rollback::Cow::Checksum(ring[i].first), hashes[i]) << "step " << step;
      // A block map leaves the checksum as it was and matches the one from a full copy.
      if (step % 10 == 0)
      {
        std::vector<u16> cow_blocks;
        std::vector<u16> copy_blocks;
        ASSERT_EQ(Rollback::Cow::Checksum(ring.back().first, &cow_blocks), hashes.back());
        ASSERT_EQ(Rollback::RamChecksum({memory.View(0, 2), memory.Size(0)},
                                        {memory.View(1, 2), memory.Size(1)}, &copy_blocks),
                  hashes.back());
        ASSERT_FALSE(cow_blocks.empty());
        ASSERT_EQ(cow_blocks, copy_blocks) << "step " << step;
      }
    }

    // A write from another thread faults on that thread (macOS: the signal fallback).
    const u64 before = Rollback::Cow::Snapshot();
    const std::vector<u8> at_before = memory.Copy();
    std::thread writer([&memory] { std::memset(memory.View(1, 0), 0x5a, 3 * 4096); });
    writer.join();
    ASSERT_EQ(memory.View(1, 1)[100], 0x5a);
    ASSERT_TRUE(Rollback::Cow::Restore(before, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_before);

    // Snapshots with nothing written let every page go cold (read-only) again.
    u64 cold = 0;
    for (int i = 0; i < 260; ++i)
      cold = Rollback::Cow::Snapshot();
    const std::vector<u8> at_cold = memory.Copy();
    // From the CPU thread, which skips the lock once every page written is open.
    Core::DeclareAsCPUThread();
    Common::ScopeGuard undeclare([] { Core::UndeclareAsCPUThread(); });
    u8* const target = memory.View(0, 0) + 10;
    const std::size_t length = 2 * Rollback::Cow::PageSize();
#ifndef _WIN32
    // A system call writing a protected page fails instead of faulting...
    std::vector<u8> source(4096, 7);
    FILE* const file = std::tmpfile();
    ASSERT_NE(file, nullptr);
    const int fd = fileno(file);
    ASSERT_EQ(pwrite(fd, source.data(), source.size(), 0), 4096);
    EXPECT_EQ(pread(fd, target, 4096, 0), -1);
    EXPECT_EQ(errno, EFAULT);
    // ...unless prepared first.
    Rollback::Cow::PrepareHostWrite(target, length);
    EXPECT_EQ(pread(fd, target, 4096, 0), 4096);
    std::fclose(file);
    EXPECT_EQ(memory.View(0, 1)[10 + 4095], 7);
#else
    Rollback::Cow::PrepareHostWrite(target, length);
#endif
    std::memset(target, 1, length);
    Rollback::Cow::PrepareHostWrite(target, length);
    std::memset(target, 2, length);
    const u64 after = Rollback::Cow::Snapshot();
    const std::vector<u8> at_after = memory.Copy();
    Rollback::Cow::PrepareHostWrite(target, length);
    std::memset(target, 3, length);
    ASSERT_TRUE(Rollback::Cow::Restore(after, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_after);
    // A store straddling a writable page and a protected one.
    const std::size_t page = Rollback::Cow::PageSize();
    memory.View(1, 1)[page - 1] = 3;
    const u8 wide[32] = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9,
                         9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9};
    std::memcpy(memory.View(1, 1) + page - 16, wide, sizeof(wide));
    EXPECT_EQ(memory.View(1, 0)[page + 15], 9);
    ASSERT_TRUE(Rollback::Cow::Restore(cold, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_cold);
    ASSERT_TRUE(Rollback::Cow::Restore(before, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_before);

    Rollback::Cow::Disarm(&memory);
    // Writable everywhere again: no fault handler involved.
    memory.View(0, 0)[0] = 1;
    memory.View(1, 1)[0] = 2;
    EXPECT_FALSE(Rollback::Cow::Has(before));
  }
  EMM::UninstallExceptionHandler();
}

// The worker checksum hashes a snapshot a few pages at a time while RAM keeps moving between its
// batches: writes on its own thread, a newer snapshot, a restore to a newer snapshot, and a drop of
// the very snapshot it hashes. It still matches that snapshot's checksum and block map, the drop
// lands when it ends, and rewinding the snapshot away abandons it.
void WorkerChecksumMatchesTheSnapshotWhileRamMoves(bool granules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(granules);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    Common::ScopeGuard unhook([] { Rollback::Cow::SetChecksumBatchForTest(0, {}); });
    std::mt19937 rng(7);
    const auto wait = [](u64 id, Rollback::Cow::ChecksumResult* result) {
      for (int i = 0; i < 10000; ++i)
      {
        const Rollback::Cow::ChecksumProgress progress = Rollback::Cow::TakeChecksum(id, result);
        if (progress != Rollback::Cow::ChecksumProgress::Running)
          return progress;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      return Rollback::Cow::ChecksumProgress::Running;
    };

    for (int w = 0; w < 60; ++w)
      memory.Write(rng);
    const u64 first = Rollback::Cow::Snapshot();
    std::vector<u16> expected_blocks;
    const u64 expected = Rollback::RamChecksum({memory.View(0, 2), memory.Size(0)},
                                               {memory.View(1, 2), memory.Size(1)},
                                               &expected_blocks);
    for (int w = 0; w < 60; ++w)
      memory.Write(rng);
    const u64 second = Rollback::Cow::Snapshot();

    int batch = 0;
    u64 third = 0;
    Rollback::Cow::SetChecksumBatchForTest(3, [&] {
      ++batch;
      for (int w = 0; w < 8; ++w)
        memory.Write(rng);
      if (batch == 2)
        Rollback::Cow::Drop(first);
      if (batch == 3)
        third = Rollback::Cow::Snapshot();
      if (batch == 5)
        ASSERT_TRUE(Rollback::Cow::Restore(second, [](u32, u32, const u8*, const u8*) {}));
    });
    ASSERT_TRUE(Rollback::Cow::StartChecksum(first));
    EXPECT_FALSE(Rollback::Cow::StartChecksum(second));  // one at a time
    Rollback::Cow::ChecksumResult result;
    ASSERT_EQ(wait(first, &result), Rollback::Cow::ChecksumProgress::Done);
    EXPECT_GT(batch, 5);
    EXPECT_NE(third, 0u);
    EXPECT_EQ(result.hash, expected);
    EXPECT_EQ(result.blocks, expected_blocks);
    // Handed out once; the drop that waited for it has landed.
    EXPECT_EQ(Rollback::Cow::TakeChecksum(first, &result), Rollback::Cow::ChecksumProgress::None);
    EXPECT_FALSE(Rollback::Cow::Has(first));
    EXPECT_TRUE(Rollback::Cow::Has(second));

    // Rewinding the hashed snapshot away abandons the checksum.
    const u64 older = Rollback::Cow::Snapshot();
    for (int w = 0; w < 20; ++w)
      memory.Write(rng);
    const u64 newer = Rollback::Cow::Snapshot();
    batch = 0;
    Rollback::Cow::SetChecksumBatchForTest(3, [&] {
      if (++batch == 2)
        ASSERT_TRUE(Rollback::Cow::Restore(older, [](u32, u32, const u8*, const u8*) {}));
    });
    ASSERT_TRUE(Rollback::Cow::StartChecksum(newer));
    EXPECT_EQ(wait(newer, &result), Rollback::Cow::ChecksumProgress::Abandoned);
    EXPECT_FALSE(Rollback::Cow::Has(newer));

    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// A restore writes and reports only the granules that differ from the target: one written and
// put back is left alone, whether a log or (with granule saves) a hot page's shadow holds its
// old bytes. A granule a log holds takes the log's bytes, not the shadow's.
void RestoreSkipsWhatAlreadyMatches(bool granules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(granules);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    constexpr std::size_t G = Rollback::Granules::SIZE;
    const std::size_t page = Rollback::Cow::PageSize();
    u8* const p = memory.View(0, 0) + 2 * page;  // MEM1 page 2
    u8* const q = memory.View(1, 1) + 5 * page;  // MEM2 page 5
    struct Report
    {
      u32 physical, length;
      std::vector<u8> saved;
    };
    std::vector<Report> reports;
    const auto restore = [&](u64 id) {
      reports.clear();
      int alongside = 0;
      EXPECT_TRUE(Rollback::Cow::Restore(
          id,
          [&](u32 physical, u32 length, const u8*, const u8* saved) {
            reports.push_back({physical, length, std::vector<u8>(saved, saved + length)});
          },
          [&] { ++alongside; }));
      EXPECT_EQ(alongside, 1);
    };

    // Logged: p's granule 0 is written and put back, q's granule 1 changes.
    const u64 first = Rollback::Cow::Snapshot();
    const std::vector<u8> at_first = memory.Copy();
    p[0] = 0x11;
    p[0] = 0;
    q[G] = 0x22;
    restore(first);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0].physical, 0x10000000u + 5 * page + G);
    EXPECT_EQ(reports[0].length, G);
    EXPECT_EQ(reports[0].saved, std::vector<u8>(G, 0));
    EXPECT_EQ(memory.Copy(), at_first);

    // p is hot now (written since a snapshot), so the next snapshot keeps it writable: with
    // granule saves its old bytes are in its shadow, not a log.
    p[0] = 0x33;
    const u64 hot = Rollback::Cow::Snapshot();
    const std::vector<u8> at_hot = memory.Copy();
    p[2 * G] = 0x44;
    p[2 * G] = 0;
    p[3 * G + 1] = 0x55;
    restore(hot);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0].physical, 2 * page + 3 * G);
    std::vector<u8> expected(at_hot.begin() + 2 * page + 3 * G,
                             at_hot.begin() + 2 * page + 4 * G);
    EXPECT_EQ(reports[0].saved, expected);
    EXPECT_EQ(memory.Copy(), at_hot);

    // A granule logged at a newer snapshot and moved again since: the oldest bytes win.
    p[4 * G] = 0x66;
    const u64 newer = Rollback::Cow::Snapshot();
    p[4 * G] = 0x77;
    p[5 * G] = 0x88;
    restore(hot);
    ASSERT_EQ(reports.size(), 2u);
    for (const Report& r : reports)
    {
      const std::size_t at = memory.Offset(r.physical);
      EXPECT_EQ(r.saved, std::vector<u8>(at_hot.begin() + at, at_hot.begin() + at + G));
    }
    EXPECT_EQ(memory.Copy(), at_hot);
    EXPECT_FALSE(Rollback::Cow::Has(newer));

    // The same again with the shadow compares shared with helper threads, when there are any.
    Rollback::Cow::SetParallelDiffPagesForTest(1);
    Common::ScopeGuard parallel_off([] { Rollback::Cow::SetParallelDiffPagesForTest(0); });
    p[6 * G] = 0x99;
    q[7] = 0x9a;
    restore(hot);
    EXPECT_EQ(reports.size(), 2u);
    EXPECT_EQ(memory.Copy(), at_hot);

    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// Restores as a rollback does when no page holds compiled code: no page is reported.
bool RestoreUnreported(u64 id, u64 live_unchanged_since = 0)
{
  return Rollback::Cow::Restore(
      id, [](u32, u32, const u8*, const u8*) { ADD_FAILURE() << "a page left out was reported"; },
      {}, [](u32) { return false; }, live_unchanged_since);
}

// Restores with every kind of page filter, with RAM changed or unchanged since the newest snapshot,
// and with only some byte ranges tracked (as gameplay-only snapshots do) or all of RAM. Tracked
// bytes go back, the others stay, and exactly the pages asked for are reported.
void FilteredRestoresMatchFullCopies(bool regions, bool parallel)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(true);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  Rollback::Cow::SetParallelDiffPagesForTest(parallel ? 1 : 0);
  Common::ScopeGuard parallel_off([] { Rollback::Cow::SetParallelDiffPagesForTest(0); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    const u32 page = static_cast<u32>(Rollback::Cow::PageSize());
    std::vector<u8> tracked(memory.Size(0) + memory.Size(1), regions ? 0 : 1);
    if (regions)
    {
      // Part of a granule, parts of two pages, whole pages, and the end of the second area.
      const std::vector<Rollback::PhysRange> include{
          {page + 5, page + 9},
          {2 * page + 10, 3 * page + 100},
          {5 * page, 9 * page},
          {0x10000000u + 4 * page + 64, 0x10000000u + 7 * page + 1},
          {0x10000000u + 20 * page, 0x10000000u + 24 * page}};
      ASSERT_TRUE(Rollback::Cow::SetTrackedRegions(&memory, include));
      ASSERT_TRUE(Rollback::Cow::HasTrackedRegions());
      for (const Rollback::PhysRange& range : include)
      {
        for (u32 at = range.phys_start; at < range.phys_end; ++at)
          tracked[memory.Offset(at)] = 1;
      }
    }

    std::mt19937 rng(23);
    std::vector<std::pair<u64, std::vector<u8>>> ring;
    int restores = 0;
    for (int step = 0; step < 600; ++step)
    {
      const int writes = static_cast<int>(rng() % 30);
      for (int w = 0; w < writes; ++w)
        memory.Write(rng);
      if (ring.size() == 6)
      {
        Rollback::Cow::Drop(ring.front().first);
        ring.erase(ring.begin());
      }
      ring.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
      if (rng() % 3 != 0)
        continue;

      const bool unchanged = rng() % 2 == 0;
      const u64 word = unchanged ? ring.back().first : 0;
      if (!unchanged)
      {
        for (int w = 0; w < 20; ++w)
          memory.Write(rng);
      }
      // Report no page, every second page, or (no filter) all of them.
      const u32 kind = rng() % 3;
      const auto wanted = [&](u32 physical) {
        return kind == 2 || (kind == 1 && (physical / page) % 2 == 1);
      };
      const std::size_t target = rng() % ring.size();
      const std::vector<u8> before = memory.Copy();
      std::vector<u8> reported(before.size(), 0);
      const auto changed = [&](u32 physical, u32 length, const u8* live, const u8* saved) {
        EXPECT_TRUE(wanted(physical)) << "step " << step;
        const std::size_t at = memory.Offset(physical);
        EXPECT_EQ(std::memcmp(live, &before[at], length), 0) << "step " << step;
        for (u32 i = 0; i < length; ++i)
        {
          EXPECT_EQ(saved[i], tracked[at + i] ? ring[target].second[at + i] : before[at + i]);
          reported[at + i] = 1;
        }
      };
      ASSERT_TRUE(Rollback::Cow::Restore(
          ring[target].first, changed, {},
          kind == 2 ? Rollback::Cow::ReportPageFilter{} : Rollback::Cow::ReportPageFilter{wanted},
          word));
      ++restores;

      std::vector<u8> expected = before;
      for (std::size_t i = 0; i < expected.size(); ++i)
      {
        if (tracked[i])
          expected[i] = ring[target].second[i];
        const u32 physical = i < memory.Size(0) ?
                                 static_cast<u32>(i) :
                                 0x10000000u + static_cast<u32>(i - memory.Size(0));
        if (expected[i] != before[i] && wanted(physical) && !reported[i])
          ADD_FAILURE() << "step " << step << ": byte " << i << " changed unreported";
      }
      ASSERT_EQ(memory.Copy(), expected) << "step " << step << " kind " << kind;
      ring.resize(target + 1);
    }
    EXPECT_GT(restores, 100);
    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// Dropping the newest snapshot leaves the one before it newest. What is saved after that (pages
// first written then, and hot pages' old bytes logged at the next snapshot) is newer than that
// snapshot's own saved pages, so a restore to it must still end with its own bytes. Also with
// every snapshot dropped, and with the shadow compares shared with helper threads.
void DropNewestKeepsRestoreOrder(bool parallel)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(true);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  Rollback::Cow::SetParallelDiffPagesForTest(parallel ? 1 : 0);
  Common::ScopeGuard parallel_off([] { Rollback::Cow::SetParallelDiffPagesForTest(0); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    const std::size_t page = Rollback::Cow::PageSize();
    u8* const p = memory.View(0, 0) + 3 * page;

    // p's first write faults, so `first` saves its whole page; `second` makes p hot (its shadow
    // holds 1). With `second` dropped, the next snapshot logs p's old byte 1, newer than `first`'s.
    const u64 first = Rollback::Cow::Snapshot();
    const std::vector<u8> at_first = memory.Copy();
    const u64 hash_first = memory.Hash();
    p[0] = 1;
    const u64 second = Rollback::Cow::Snapshot();
    Rollback::Cow::Drop(second);
    p[0] = 2;
    Rollback::Cow::Snapshot();
    p[0] = 3;
    EXPECT_EQ(Rollback::Cow::Checksum(first), hash_first);
    ASSERT_TRUE(RestoreUnreported(first));
    EXPECT_EQ(memory.Copy(), at_first);

    // Every snapshot dropped: the hot pages' shadows still follow RAM, so the next snapshot's log
    // holds the bytes of its own moment.
    Rollback::Cow::Drop(first);
    p[0] = 4;
    const u64 only = Rollback::Cow::Snapshot();
    Rollback::Cow::Drop(only);
    p[0] = 5;
    const u64 after = Rollback::Cow::Snapshot();  // no log for p's old bytes
    const std::vector<u8> at_after = memory.Copy();
    p[0] = 6;
    Rollback::Cow::Snapshot();
    ASSERT_TRUE(Rollback::Cow::Restore(after, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_after);

    // Random writes, snapshots, drops (the newest among them) and restores, against full copies.
    std::mt19937 rng(17);
    std::vector<std::pair<u64, std::vector<u8>>> ring;
    for (int step = 0; step < 400; ++step)
    {
      const int writes = static_cast<int>(rng() % 30);
      for (int w = 0; w < writes; ++w)
        memory.Write(rng);
      const u32 action = rng() % 8;
      if (action == 0 && !ring.empty())
      {
        Rollback::Cow::Drop(ring.back().first);
        ring.pop_back();
      }
      else if (action == 1 && ring.size() > 2)
      {
        const std::size_t middle = 1 + rng() % (ring.size() - 2);
        Rollback::Cow::Drop(ring[middle].first);
        ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(middle));
      }
      else if (action == 2 && !ring.empty())
      {
        const std::size_t target = rng() % ring.size();
        for (const auto& [id, copy] : ring)
          ASSERT_EQ(Rollback::Cow::Checksum(id), Rollback::RamChecksum(
                                                     {copy.data(), memory.Size(0)},
                                                     {copy.data() + memory.Size(0), memory.Size(1)}))
              << "step " << step;
        if (step % 2)
          ASSERT_TRUE(RestoreUnreported(ring[target].first));
        else
          ASSERT_TRUE(Rollback::Cow::Restore(ring[target].first,
                                             [](u32, u32, const u8*, const u8*) {}));
        ASSERT_EQ(memory.Copy(), ring[target].second) << "step " << step;
        ring.resize(target + 1);
      }
      else
      {
        if (ring.size() == 6)
        {
          Rollback::Cow::Drop(ring.front().first);
          ring.erase(ring.begin());
        }
        ring.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
      }
    }

    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// A restore skips scanning hot pages only on the caller's word that nothing wrote RAM since the
// newest snapshot. A word given for a snapshot that is no longer the newest is ignored, and so is
// one contradicted by a host write the tracker saw (here from another thread, into a page that is
// already writable).
void LiveUnchangedWordIsChecked()
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(true);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    const std::size_t page = Rollback::Cow::PageSize();
    u8* const p = memory.View(0, 0) + 5 * page;
    Rollback::Cow::Snapshot();
    p[0] = 1;  // faults; p is hot (writable, shadowed) from the next snapshot
    const u64 older = Rollback::Cow::Snapshot();
    const std::vector<u8> at_older = memory.Copy();
    const u64 newer = Rollback::Cow::Snapshot();
    // Nothing written since `newer`: the word holds.
    ASSERT_TRUE(RestoreUnreported(older, newer));
    EXPECT_EQ(memory.Copy(), at_older);

    // `older` is the newest now; a word still naming `newer` is stale.
    p[0] = 2;
    ASSERT_TRUE(RestoreUnreported(older, newer));
    EXPECT_EQ(memory.Copy(), at_older);

    // A word for the newest snapshot, but another thread prepared and made a write the caller
    // can't see.
    std::thread writer([p] {
      Rollback::Cow::PrepareHostWrite(p, 64);
      std::memset(p, 7, 64);
    });
    writer.join();
    ASSERT_TRUE(RestoreUnreported(older, older));
    EXPECT_EQ(memory.Copy(), at_older);

    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

TEST(OrcaCow, DropNewestKeepsRestoreOrder)
{
  DropNewestKeepsRestoreOrder(false);
}

TEST(OrcaCow, DropNewestKeepsRestoreOrderParallel)
{
  DropNewestKeepsRestoreOrder(true);
}

TEST(OrcaCow, FilteredRestoresMatchFullCopies)
{
  FilteredRestoresMatchFullCopies(false, false);
}

TEST(OrcaCow, FilteredRestoresMatchFullCopiesParallel)
{
  FilteredRestoresMatchFullCopies(false, true);
}

TEST(OrcaCow, TrackedRegionRestoresMatchFullCopies)
{
  FilteredRestoresMatchFullCopies(true, false);
}

TEST(OrcaCow, TrackedRegionRestoresMatchFullCopiesParallel)
{
  FilteredRestoresMatchFullCopies(true, true);
}

TEST(OrcaCow, LiveUnchangedWordIsChecked)
{
  LiveUnchangedWordIsChecked();
}

// CPUs without AVX2 compare and copy pages with other code (SSE2).
TEST(OrcaCow, WithoutAVX2)
{
  if (!cpu_info.bAVX2)
    GTEST_SKIP() << "the other tests already run without AVX2 here";
  cpu_info.bAVX2 = false;
  Common::ScopeGuard avx2_on([] { cpu_info.bAVX2 = true; });
  WriteFaultsRestoreAndChecksum(true);
  FilteredRestoresMatchFullCopies(false, false);
  FilteredRestoresMatchFullCopies(true, false);
}

TEST(OrcaCow, WriteFaultsRestoreAndChecksum)
{
  WriteFaultsRestoreAndChecksum(false);
}

TEST(OrcaCow, RestoreSkipsWhatAlreadyMatches)
{
  RestoreSkipsWhatAlreadyMatches(false);
}

TEST(OrcaCow, GranuleSavesRestoreSkipsWhatAlreadyMatches)
{
  RestoreSkipsWhatAlreadyMatches(true);
}

// Granule saves: hot pages keep shadows and log only their changed granules.
TEST(OrcaCow, GranuleSavesWriteFaultsRestoreAndChecksum)
{
  WriteFaultsRestoreAndChecksum(true);
}

TEST(OrcaCow, WorkerChecksumMatchesTheSnapshotWhileRamMoves)
{
  WorkerChecksumMatchesTheSnapshotWhileRamMoves(false);
}

TEST(OrcaCow, GranuleSavesWorkerChecksumMatchesTheSnapshotWhileRamMoves)
{
  WorkerChecksumMatchesTheSnapshotWhileRamMoves(true);
}
}  // namespace
