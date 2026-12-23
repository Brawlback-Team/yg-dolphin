// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

// Devices stand still while a rollback to a gameplay-only snapshot runs its frames again.
//
// Such a snapshot holds the match's memory, not the devices (video, sound, disc, IOS), so those are
// not rewound. Left running, they move on by one video frame for every frame that is run again, and
// two machines with different rollbacks drift apart: after the match a file is ready a frame
// earlier on one of them, and clock reads differ. So the load sets the devices' events aside, the
// re-run frames do not wait for the video retrace, and the end puts the clocks and the events back
// as they were before the load.
//
// Every machine of a session must have the same setting (GameplayKeyPart).

#pragma once

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}  // namespace Core

namespace Rollback::DevicePause
{
// PauseDevices in the profile or YG_PAUSE_DEVICES=1, with gameplay-only snapshots and a region set
// that names the game's VIWaitForRetrace.
bool Enabled();

// At every frame boundary, after a file load held there: hooks the game's VIWaitForRetrace once the
// game is in RAM, and gives a re-run frame the clock its first run had.
void OnBoundary(const Core::CPUThreadGuard& guard);
// Where a file request that the file thread began in video field `start_field` and finished at
// `now` (device ticks) is reported as finished: in the middle of the first later field it fits in.
// The work inside a frame differs a little between machines after a match with rollbacks; a load
// that ended near a retrace could otherwise end a frame apart on two of them.
s64 FileDoneAt(s64 start_field, s64 now, s64 field);
// The hooks at both ends of the file thread's work on a request (FileLoadHold::Layout::Finish).
void OnFileStart(const Core::CPUThreadGuard& guard);
void OnFileDone(const Core::CPUThreadGuard& guard);
// The hook. During a pause no retrace comes, so the wait returns at once.
void OnRetraceWait(const Core::CPUThreadGuard& guard);

// A gameplay-only load of `frame` is about to set the time base back. During a pause: it goes on.
void Begin(Core::System& system, s64 frame);
// `frame` is about to be saved or to run. On its first run, notes the clock it starts on.
void NoteFrame(Core::System& system, s64 frame);
// The re-run has caught up (or cannot go on without the devices: `why`). No-op without a pause.
void End(Core::System& system, const char* why = nullptr);
// Whether a pause is under way.
bool Active();
// A whole-machine load has replaced the clocks and the events.
void Forget(Core::System& system);
// The emulated machine is gone: nothing here is for the next one (CoreTiming::Shutdown).
void Reset();
// A frame has run far longer than any does (called by CoreTiming).
void OnStuck(Core::System& system);

// A file load holds the game (FileLoadHold.h). In a re-run the devices run until it is released.
void HoldStarted(Core::System& system);
void HoldReleased(Core::System& system);

// The re-run took the pads' "new data" bits and no poll sets them again: true at the boundaries
// that have to.
bool TakePadsDue();

// `ticks` without its whole video fields, to the nearest: from -field / 2 to field / 2.
s64 WithoutWholeFields(s64 ticks, s64 field);
// Whether an event of this type goes on during a pause: the emulated GPU's, which the game's frame
// waits for (GXDrawDone).
bool RunsDuringPause(const char* event_name);
}  // namespace Rollback::DevicePause
