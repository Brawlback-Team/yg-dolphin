// Copyright 2026 Brawlback Team
// SPDX-License-Identifier: GPL-2.0-or-later

// Direct pads (Rollback/GameplayRegions.h): the host decode of a GameCube pad into one of Brawl's
// 64-byte gfPadStatus slots.

#include <array>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Rollback/GameplayRegions.h"
#include "InputCommon/GCPadStatus.h"

using Rollback::DirectPads::HostDecodePadSlot;

namespace
{
GCPadStatus Neutral()
{
  GCPadStatus pad;
  pad.button = 0;
  pad.stickX = pad.stickY = pad.substickX = pad.substickY = 128;
  pad.triggerLeft = pad.triggerRight = 0;
  pad.isConnected = true;
  return pad;
}

std::array<u8, 0x40> Decode(const GCPadStatus& pad, u16 light = 0)
{
  std::array<u8, 0x40> slot;
  slot.fill(0xCC);
  HostDecodePadSlot(pad, light, slot.data());
  return slot;
}
}  // namespace

TEST(OrcaDirectPads, NeutralPadIsAllZeroAndConnected)
{
  const auto slot = Decode(Neutral());
  for (size_t i = 0; i < slot.size(); ++i)
    EXPECT_EQ(slot[i], 0) << "byte " << i;
}

TEST(OrcaDirectPads, ButtonsAreBigEndianTwiceWithoutOriginBits)
{
  GCPadStatus pad = Neutral();
  pad.button = PAD_BUTTON_A | PAD_BUTTON_START | PAD_USE_ORIGIN | PAD_GET_ORIGIN;
  const auto slot = Decode(pad);
  const u16 expected = PAD_BUTTON_A | PAD_BUTTON_START;
  EXPECT_EQ(slot[2], expected >> 8);
  EXPECT_EQ(slot[3], expected & 0xFF);
  EXPECT_EQ(slot[6], slot[2]);
  EXPECT_EQ(slot[7], slot[3]);
}

TEST(OrcaDirectPads, SticksAreRecenteredToSigned)
{
  GCPadStatus pad = Neutral();
  pad.stickX = 255;
  pad.stickY = 0;
  pad.substickX = 129;
  pad.substickY = 127;
  const auto slot = Decode(pad);
  EXPECT_EQ(static_cast<s8>(slot[0x30]), 127);
  EXPECT_EQ(static_cast<s8>(slot[0x31]), -128);
  EXPECT_EQ(static_cast<s8>(slot[0x32]), 1);
  EXPECT_EQ(static_cast<s8>(slot[0x33]), -1);
}

TEST(OrcaDirectPads, LightPressSetsTheDigitalBitFromTheThreshold)
{
  GCPadStatus pad = Neutral();
  pad.triggerLeft = 44;
  pad.triggerRight = 45;
  const u16 light = PAD_TRIGGER_L | PAD_TRIGGER_R;
  const auto slot = Decode(pad, light);
  EXPECT_EQ(slot[0x34], 44);
  EXPECT_EQ(slot[0x35], 45);
  EXPECT_EQ(slot[3] & PAD_TRIGGER_L, 0);
  EXPECT_EQ(slot[3] & PAD_TRIGGER_R, PAD_TRIGGER_R);
  EXPECT_EQ(slot[7], slot[3]);

  // Without the P+ light-press hook, the analog value alone sets no bit.
  const auto plain = Decode(pad, 0);
  EXPECT_EQ(plain[3] & (PAD_TRIGGER_L | PAD_TRIGGER_R), 0);
}

TEST(OrcaDirectPads, UnpluggedPadReportsAnErrorAndNoLightPress)
{
  GCPadStatus pad = Neutral();
  pad.isConnected = false;
  pad.triggerRight = 200;
  const auto slot = Decode(pad, PAD_TRIGGER_R);
  EXPECT_EQ(slot[0x38], 0xFF);
  EXPECT_EQ(slot[3] & PAD_TRIGGER_R, 0);
}
