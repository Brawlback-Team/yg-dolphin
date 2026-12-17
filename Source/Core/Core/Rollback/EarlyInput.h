// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include "Core/Orca/Session/Session.h"
#include "InputCommon/GCPadStatus.h"

// Early input: tells the other players about a pad change when it happens rather than at the next
// frame (Orca::Net::Suggestion). This is the local pad's side of it: the frame read says where its
// pad came from and what its filters did, and Peek gives what the next frame read would return.
// Dolphin's own devices are polled only at the frame read, so a pad from them is never peeked.
//
// The idea comes from Brawl Online's input suggestions, which credit Arte's "subframe rollback" and
// Slippi (https://github.com/sarahkittyy/brawlonline.net). The code here is our own.
//
//   YG_INPUT_SUGGEST=0   send none (those received are still used)
namespace Rollback::EarlyInput
{
enum class Source
{
  None,
  App,     // the app's controllers or the GameCube adapter (Orca::UX::PeekLocalPad)
  Script,  // a test script running on the clock (Harness::PeekClockInput)
};

// Emulator thread: the first local player's pad for a frame, as sampled.
void NoteFrameRead(Source source, int seat, const GCPadStatus& sampled);
// Starts sending for a new session, unless switched off.
void Start(Orca::Net::Session& session);
// Any thread. nullopt: nothing to say (no such source, or a gate holds the pad neutral).
std::optional<Orca::Net::Pad> Peek();
}  // namespace Rollback::EarlyInput
