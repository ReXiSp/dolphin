// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <vector>

#include <gtest/gtest.h>

#include "Core/HW/MagCard/SanwaCardProtocol.h"

namespace
{
using namespace MagCard;

TEST(SanwaCardProtocol, BuildsKnownCommandPackets)
{
  EXPECT_EQ(BuildSanwaCommandPacket(0x10, std::array<u8, 1>{0x30}),
            (std::vector<u8>{0x02, 0x07, 0x10, 0x00, 0x00, 0x00, 0x30, 0x03, 0x24}));
  EXPECT_EQ(BuildSanwaCommandPacket(0x20),
            (std::vector<u8>{0x02, 0x06, 0x20, 0x00, 0x00, 0x00, 0x03, 0x25}));
  EXPECT_EQ(BuildSanwaCommandPacket(0x40),
            (std::vector<u8>{0x02, 0x06, 0x40, 0x00, 0x00, 0x00, 0x03, 0x45}));
  EXPECT_EQ(BuildSanwaCommandPacket(0x80),
            (std::vector<u8>{0x02, 0x06, 0x80, 0x00, 0x00, 0x00, 0x03, 0x85}));
  EXPECT_EQ(BuildSanwaCommandPacket(0xa0),
            (std::vector<u8>{0x02, 0x06, 0xa0, 0x00, 0x00, 0x00, 0x03, 0xa5}));
}

TEST(SanwaCardProtocol, ComputesChecksum)
{
  constexpr std::array<u8, 6> body{0x06, 0x20, 0x00, 0x00, 0x00, 0x03};
  EXPECT_EQ(SanwaXorChecksum(body), 0x25);
}

TEST(SanwaCardProtocol, ParsesStatusResponse)
{
  constexpr std::array<u8, 8> packet{0x02, 0x06, 0x20, 0x31, 0x30, 0x30, 0x03, 0x14};
  SanwaResponse response;
  SanwaProtocolError error = SanwaProtocolError::InvalidPacket;
  std::string message;
  ASSERT_TRUE(ParseSanwaResponsePacket(packet, &response, &error, &message));
  EXPECT_EQ(error, SanwaProtocolError::None);
  EXPECT_EQ(response.command, 0x20);
  EXPECT_EQ(response.r, 0x31);
  EXPECT_EQ(response.p, 0x30);
  EXPECT_EQ(response.s, 0x30);
  EXPECT_TRUE(response.payload.empty());
}

TEST(SanwaCardProtocol, RejectsChecksumMismatch)
{
  constexpr std::array<u8, 8> packet{0x02, 0x06, 0x20, 0x31, 0x30, 0x30, 0x03, 0x15};
  SanwaResponse response;
  SanwaProtocolError error = SanwaProtocolError::None;
  std::string message;
  EXPECT_FALSE(ParseSanwaResponsePacket(packet, &response, &error, &message));
  EXPECT_EQ(error, SanwaProtocolError::ChecksumMismatch);
}

TEST(SanwaCardProtocol, ChunksFullSizePrintImage)
{
  const std::vector<u8> image((312 / 8) * 556);
  const std::vector<std::vector<u8>> payloads =
      BuildSanwaPrintImagePayloads(image, 312, 556);

  ASSERT_EQ(payloads.size(), 92u);
  ASSERT_EQ(payloads.front().size(), SANWA_PRINT_IMAGE_HEADER_SIZE + 237);
  EXPECT_EQ(payloads.front()[2], 0x01);
  EXPECT_EQ(payloads.front()[3], 0x38);
  EXPECT_EQ(payloads.front()[4], 0x02);
  EXPECT_EQ(payloads.front()[5], 0x2c);
  EXPECT_EQ(payloads.front()[10], 1);
  EXPECT_EQ(payloads.front()[11], 92);
  ASSERT_EQ(payloads.back().size(), SANWA_PRINT_IMAGE_HEADER_SIZE + 117);
  EXPECT_EQ(payloads.back()[10], 92);
  EXPECT_EQ(payloads.back()[11], 92);
}
}  // namespace
