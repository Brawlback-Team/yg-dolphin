// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/HW/MMIO.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/System.h"

// The SI relatch at the frame hook (SerialInterfaceManager::RelatchInputs), seen through the
// registers the game reads.
namespace
{
using namespace SerialInterface;

constexpr u32 BASE = 0x0D006400;
constexpr u32 IN_HI_0 = BASE | 0x04;
constexpr u32 IN_LO_0 = BASE | 0x08;
constexpr u32 IN_HI_1 = BASE | 0x10;
constexpr u32 STATUS = BASE | 0x38;
constexpr u32 RDST0 = 0x20000000;
constexpr u32 RDST1 = 0x00200000;
constexpr u32 RDST2 = 0x00002000;
constexpr u32 ERRLATCH = 0x40000000;

class FakePad final : public ISIDevice
{
public:
  FakePad(Core::System& system, int channel, DataResponse response)
      : ISIDevice(system, SIDEVICE_NONE, channel), m_response(response)
  {
  }
  DataResponse GetData(u32& hi, u32& low) override
  {
    hi = buttons;
    low = sticks;
    return m_response;
  }
  void SendCommand(u32, u8) override {}

  u32 buttons = 0;
  u32 sticks = 0;

private:
  DataResponse m_response;
};

class SIRelatch : public testing::Test
{
protected:
  void SetUp() override
  {
    // Channels 0 and 1 have a controller (the two players); the others are empty.
    for (int i = 0; i < MAX_SI_CHANNELS; ++i)
    {
      auto pad = std::make_unique<FakePad>(
          m_system, i, i < 2 ? DataResponse::Success : DataResponse::ErrorNoResponse);
      if (i < 2)
        m_pads[i] = pad.get();
      m_si.AddDevice(std::move(pad));
    }
    m_si.RegisterMMIO(&m_mmio, BASE);
    // Take whatever was ready, as the game does when it reads its pads.
    Read(IN_HI_0);
    Read(IN_HI_1);
  }
  void TearDown() override
  {
    Read(IN_HI_0);
    Read(IN_HI_1);
    for (int i = 0; i < MAX_SI_CHANNELS; ++i)
      m_si.RemoveDevice(i);
  }
  u32 Read(u32 address) { return m_mmio.Read<u32>(m_system, address); }

  Core::System& m_system = Core::System::GetInstance();
  SerialInterfaceManager& m_si = m_system.GetSerialInterface();
  MMIO::Mapping m_mmio;
  FakePad* m_pads[2] = {};
};
}  // namespace

// The game reads a channel's buffer only while its RDST bit is set, else it keeps its cached pads.
// A rollback can start after a slow frame already read (and so cleared) the last poll's bit: the
// pads the hook sets must still be read.
TEST_F(SIRelatch, MarksTheNewPadsReadyAfterTheLastPollWasRead)
{
  ASSERT_EQ(Read(STATUS) & (RDST0 | RDST1), 0u);
  m_pads[0]->buttons = 0x01008080;
  m_pads[0]->sticks = 0x80801020;  // C-stick and triggers
  m_pads[1]->buttons = 0x02007F81;
  m_si.RelatchInputs();
  // Every player's pads, not only the first's.
  EXPECT_EQ(Read(STATUS) & (RDST0 | RDST1), RDST0 | RDST1);
  EXPECT_EQ(Read(IN_HI_0), 0x01008080u);
  EXPECT_EQ(Read(IN_LO_0), 0x80801020u);
  EXPECT_EQ(Read(IN_HI_1), 0x02007F81u);
  // Reading takes it, as after a poll.
  EXPECT_EQ(Read(STATUS) & (RDST0 | RDST1), 0u);
}

TEST_F(SIRelatch, LeavesAnEmptyChannelNotReady)
{
  m_si.RelatchInputs();
  EXPECT_EQ(Read(STATUS) & RDST2, 0u);
}

// The hook's pads replace the buffer, but not the error an earlier transfer left for the game.
TEST_F(SIRelatch, KeepsALatchedError)
{
  m_mmio.Write<u32>(m_system, IN_HI_0, ERRLATCH);
  m_pads[0]->buttons = 0x01008080;
  m_si.RelatchInputs();
  EXPECT_EQ(Read(IN_HI_0), ERRLATCH | 0x01008080u);
  m_mmio.Write<u32>(m_system, IN_HI_0, 0);
}
