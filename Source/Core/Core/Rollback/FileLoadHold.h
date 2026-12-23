// SPDX-License-Identifier: GPL-2.0-or-later

// Brawl / Project+ file loads inside a match with gameplay-only snapshots. The game's file thread
// (gfFileIOThread) works in memory those snapshots do not hold, so a rollback across a half-done
// read leaves the game and the thread out of step (crash or desync). In a match the thread is kept
// asleep. When the game asks for a file, the frame boundary holds the game there: the main thread
// waits in the game's own VIWaitForRetrace, one video frame at a time, while the file thread does
// the whole read; then the thread is put back to sleep and the boundary goes on (rollback, save).
// No game frame runs during a hold, so every load is done at the start of the frame after the one
// that asked for it, on every pass and on every machine, and no snapshot holds a read in progress.

#pragma once

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <picojson.h>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}  // namespace Core

namespace Rollback::FileLoadHold
{
// Where the game keeps its file requests: the region set file's "file_load_hold" block.
struct Layout
{
  // The address holding the gfFileIOManager pointer.
  u32 manager = 0;
  // A byte in the manager and its bit: the file thread takes a request only while it is set.
  u32 thread_flags = 0;
  u8 thread_may_run = 0;
  // The manager's request pool pointer; in the pool, the in-use bit set pointer (its words start at
  // pool_in_use_words) and the request array pointer.
  u32 pool = 0;
  u32 pool_in_use = 0;
  u32 pool_in_use_words = 0;
  u32 pool_requests = 0;
  u32 slots = 0;
  u32 request_size = 0;
  // A request is finished when bits 12..19 of the word at request_ready are 1 (handed back to the
  // game), or when the byte at request_done has request_done_bit (the thread is done with it).
  u32 request_ready = 0;
  u32 request_done = 0;
  u8 request_done_bit = 0;
  // The request's path (inline, NUL-terminated), for the log.
  u32 request_path = 0;
  u32 path_max = 0;
  // VIWaitForRetrace: the main thread waits here during a hold, one video frame at a time.
  u32 wait_for_retrace = 0;

  // Optional ("wake" block): the file thread sleeps between polls (OSSleepTicks) on an OS alarm in
  // memory gameplay-only snapshots do not hold. After a rollback that alarm can lie well ahead of
  // the rewound clock, and the thread wakes only when the clock catches up, which makes the hold
  // last that long. A hold moves the alarm to fire now.
  struct Wake
  {
    // The OS alarm queue's head and tail pointers.
    u32 queue_head = 0;
    u32 queue_tail = 0;
    // The file thread's alarm and the thread (the alarm's tag when the thread sleeps on it).
    u32 alarm = 0;
    u32 thread = 0;
    // OSAlarm fields: tag (u32), fire time (s64, OS system time), previous and next alarm.
    u32 alarm_tag = 0;
    u32 alarm_fire = 0;
    u32 alarm_prev = 0;
    u32 alarm_next = 0;
    // The s64 added to the time base to give OS system time.
    u32 system_time_bias = 0;
  };
  std::optional<Wake> wake;

  // Optional ("finish" block, needed by DevicePause): the file thread's code around one request.
  struct Finish
  {
    // Where it begins (the request in r4) and where the request is done (in r31), and the code
    // words there.
    u32 start = 0;
    u32 start_word = 0;
    u32 done = 0;
    u32 done_word = 0;
    // OSSleepTicks.
    u32 sleep = 0;
    // A byte of the request the game leaves alone (DevicePause::OnFileStart).
    u32 mark = 0;
  };
  std::optional<Finish> finish;
};

// Parses a "file_load_hold" block; nullopt if a field is missing or out of range.
std::optional<Layout> ParseLayout(const picojson::value& block);

using Read32 = std::function<std::optional<u32>(u32 address)>;
using Read8 = std::function<std::optional<u8>(u32 address)>;

// The addresses of the requests in use that are not finished. nullopt when the manager or its pool
// is not there (not a match the layout knows).
std::optional<std::vector<u32>> PendingRequests(const Layout& layout, const Read32& read32,
                                                const Read8& read8);

using Write32 = std::function<void(u32 address, u32 value)>;

// Moves the file thread's alarm to fire at `now` (OS system time): out of the alarm queue, then
// back in fire order. Returns how far ahead it was set, or nullopt when the alarm is not queued
// for the thread (the thread is not sleeping on it) and nothing was changed.
std::optional<s64> MoveAlarmToNow(const Layout::Wake& wake, s64 now, const Read32& read32,
                                  const Write32& write32);

// What the frame boundary does on one call of the frame hook.
enum class Action
{
  // Nothing to do; run the boundary.
  None,
  // Put the file thread to sleep (if it is not), then run the boundary.
  Park,
  // Let the file thread run again (the match is over, or the hold gave up), then run the boundary.
  Run,
  // A request is pending: keep the registers, wake the thread, wait one video frame. Not a frame.
  StartHold,
  // Back from a wait with a request still pending: wait one more video frame. Not a frame.
  Wait,
  // Back from a wait with every request done: park the thread, put the registers back, run the
  // boundary.
  Release,
  // Held too long: put the registers back, end the session, let the thread run; S stays off until
  // the match is over.
  GiveUp,
};

// The hold's state, apart from the emulator so it can be tested.
class Machine
{
public:
  explicit Machine(int limit_waits, bool fixed_lengths = false)
      : m_limit(limit_waits), m_fixed_lengths(fixed_lengths)
  {
  }
  void SetFixedLengths(bool on) { m_fixed_lengths = on; }
  // `active`: S applies at this boundary (a live match with gameplay-only snapshots). `pending`: a
  // request is not finished. `back_from_wait`: this hook call is a held wait returning.
  Action Step(bool active, bool pending, bool back_from_wait);
  // A snapshot was loaded. `parked_in_ram`: its RAM has the thread parked by this machine (a live
  // match, the run bit clear). This record is not in the snapshot, so RAM's word wins.
  void Loaded(bool parked_in_ram);
  bool Holding() const { return m_holding; }
  int Waits() const { return m_waits; }

private:
  int m_limit;
  bool m_fixed_lengths;
  bool m_holding = false;
  int m_waits = 0;
  // This machine put the thread to sleep and has not let it run since.
  bool m_parked = false;
  bool m_given_up = false;
};

// Video frames a hold may last (10 s of emulated time) before it gives up.
constexpr int HOLD_LIMIT_WAITS = 600;
// With DevicePause a hold ends only after one of these numbers of waits (past the last: at any).
// The same load can finish on either side of a retrace on two machines, and both must wait as long.
constexpr std::array<int, 5> HOLD_LENGTHS{2, 4, 8, 16, 48};
bool MayEndHold(int waits);

// The hold is configured: gameplay-only snapshots on, the region set has a "file_load_hold" block,
// the profile has a frame hook, and the kill switch YG_FILE_HOLD=0 is not set. Peers must agree
// (see GameplayKeyPart).
bool Enabled();

// Call first at the frame hook, once the game's frame loop is running. True while the game is
// held: the hook then returns at once, since this call is not a new frame.
bool OnBoundary(const Core::CPUThreadGuard& guard);

// Call after a snapshot load: the machine's record of a parked thread is not in the snapshot.
void OnLoaded(Core::System& system);

// True while a hold runs. The speed limit is off then (CoreTiming), so a hold costs only the time
// it takes to emulate.
bool Holding();

// Forgets a hold the game was stopped in: it would leave the next game in this process without a
// speed limit. At a frame boundary no hold is running, so this changes nothing there.
void DropHold();

// The error of a hold that gave up, once; the session step ends the session with it.
std::optional<std::string> TakeFailure();
}  // namespace Rollback::FileLoadHold
