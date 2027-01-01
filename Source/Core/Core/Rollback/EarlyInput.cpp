// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/EarlyInput.h"

#include <cstdlib>
#include <mutex>
#include <string_view>

#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Rollback/Harness.h"

namespace Rollback::EarlyInput
{
namespace
{
struct FrameRead
{
  Source source = Source::None;
  int seat = 0;
  // Buttons the read's filters took away (the YouGame shortcut, a held Start).
  u16 cleared = 0;
};
std::mutex s_lock;
FrameRead s_read;

std::optional<GCPadStatus> Raw(Source source, int seat)
{
  switch (source)
  {
  case Source::App:
    return Orca::UX::PeekLocalPad(0);
  case Source::Script:
    return Harness::PeekClockInput(seat);
  default:
    return std::nullopt;
  }
}
}  // namespace

void NoteFrameRead(Source source, int seat, const GCPadStatus& sampled)
{
  FrameRead read{source, seat};
  const std::optional<GCPadStatus> raw = Raw(source, seat);
  constexpr Orca::Net::Pad NEUTRAL{};
  // Neutral while the controller isn't: focus is elsewhere or a screen holds the pad.
  if (!raw || (Orca::Net::EncodePad(sampled) == NEUTRAL && Orca::Net::EncodePad(*raw) != NEUTRAL))
    read.source = Source::None;
  else
    read.cleared = static_cast<u16>(raw->button & ~sampled.button);
  std::lock_guard lock(s_lock);
  s_read = read;
}

void Start(Orca::Net::Session& session)
{
  {
    std::lock_guard lock(s_lock);
    s_read = {};
  }
  const char* const off = std::getenv("YG_INPUT_SUGGEST");
  if (!off || std::string_view(off) != "0")
    session.StartSuggesting(Peek);
}

std::optional<Orca::Net::Pad> Peek()
{
  FrameRead read;
  {
    std::lock_guard lock(s_lock);
    read = s_read;
  }
  std::optional<GCPadStatus> pad = Raw(read.source, read.seat);
  if (!pad)
    return std::nullopt;
  pad->button &= static_cast<u16>(~read.cleared);
  return Orca::Net::EncodePad(*pad);
}
}  // namespace Rollback::EarlyInput
