/**
 * @file tests/unit/webrtc/test_webrtc_link_pacing.cpp
 * @brief Tests for fitting the TV stream to the TV's network link.
 */
// lib includes
#include <gtest/gtest.h>

// local includes
#include "src/webrtc/link_pacing.h"

using namespace webrtc_stream::link_pacing;
using namespace std::chrono_literals;

TEST(WebrtcLinkPacingTest, PacesAtTheGameStreamRateWithoutAReportedLink) {
  EXPECT_EQ(paced_kbps(0), 800'000);
  EXPECT_EQ(stream_bitrate_kbps(80'000, 0), 80'000);
  EXPECT_EQ(max_fragment_size("unknown"), std::nullopt);
}

TEST(WebrtcLinkPacingTest, FitsAHundredMegabitPort) {
  EXPECT_EQ(paced_kbps(100'000), 90'000);
  EXPECT_EQ(stream_bitrate_kbps(80'000, 100'000), 60'000);
  EXPECT_EQ(stream_bitrate_kbps(40'000, 100'000), 40'000);
}

TEST(WebrtcLinkPacingTest, NeverPacesFasterThanTheGameStreamRate) {
  EXPECT_EQ(paced_kbps(1'000'000), 800'000);
  EXPECT_EQ(paced_kbps(10'000'000), 800'000);
}

TEST(WebrtcLinkPacingTest, UsesFullSizePacketsOnTheLocalNetwork) {
  EXPECT_EQ(max_fragment_size("ethernet"), LAN_MAX_FRAGMENT_SIZE);
  EXPECT_EQ(max_fragment_size("wifi"), LAN_MAX_FRAGMENT_SIZE);
  // IPv6 + UDP + SRTP tag + RTP header + extensions must still fit a 1500-byte frame.
  EXPECT_LE(LAN_MAX_FRAGMENT_SIZE + 40 + 8 + 10 + 12 + 40, 1500u);
}

TEST(WebrtcLinkPacingTest, SendsABurstThenWaitsForTheLinkToClear) {
  pacing_clock_t pacer {90'000};
  ASSERT_EQ(pacer.bytes_per_ms(), 11'250);
  const auto start = std::chrono::steady_clock::time_point {} + 1s;

  // A millisecond's worth leaves at once.
  int sent_at_once = 0;
  while (!pacer.admit(1'250, start)) {
    ++sent_at_once;
  }
  EXPECT_EQ(sent_at_once, 10);
}

TEST(WebrtcLinkPacingTest, HoldsAFrameToThePacedRate) {
  pacing_clock_t pacer {90'000};
  auto now = std::chrono::steady_clock::time_point {} + 1s;
  const auto start = now;
  // 1 MB, the size of a 4K keyframe, at 90 Mbps.
  for (int packet = 0; packet < 800; ++packet) {
    if (const auto due = pacer.admit(1'250, now)) {
      ASSERT_GE(*due, now);
      now = *due;
    }
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - start);
  EXPECT_GT(elapsed, 86ms);
  EXPECT_LT(elapsed, 90ms);
}

TEST(WebrtcLinkPacingTest, EarnsNoCreditWhileIdle) {
  pacing_clock_t pacer {90'000};
  const auto start = std::chrono::steady_clock::time_point {} + 1s;
  EXPECT_EQ(pacer.admit(1'250, start), std::nullopt);

  // A second later the link has long been clear, but only a burst leaves at once again.
  int sent_at_once = 0;
  while (!pacer.admit(1'250, start + 1s)) {
    ++sent_at_once;
  }
  EXPECT_EQ(sent_at_once, 10);
}

TEST(WebrtcLinkPacingTest, ChargesRetransmissionsToTheLink) {
  pacing_clock_t pacer {90'000};
  const auto start = std::chrono::steady_clock::time_point {} + 1s;
  // 112 500 bytes resent while the pacer was not looking: ten milliseconds of link.
  EXPECT_EQ(pacer.admit(112'500, start), std::nullopt);
  const auto due = pacer.admit(1'250, start);
  ASSERT_TRUE(due);
  EXPECT_EQ(*due - start, 10ms);
}

TEST(WebrtcLinkPacingTest, AnswersRepeatedRequestsWithOneKeyframe) {
  keyframe_gate_t gate;
  const auto start = std::chrono::steady_clock::time_point {} + 1s;
  EXPECT_TRUE(gate.request(start));
  // The TV asks again with every frame until the keyframe arrives.
  EXPECT_FALSE(gate.request(start + 16ms));
  EXPECT_FALSE(gate.request(start + 100ms));
  gate.sent(start + 150ms);
  // Requests that crossed it on the way are not answered with another.
  EXPECT_FALSE(gate.request(start + 200ms));
  EXPECT_FALSE(gate.request(start + 150ms + KEYFRAME_SETTLE - 1ms));
  // A TV still asking after that did not get it.
  EXPECT_TRUE(gate.request(start + 150ms + KEYFRAME_SETTLE));
}

TEST(WebrtcLinkPacingTest, RequestsAgainWhenAKeyframeNeverLeaves) {
  keyframe_gate_t gate;
  const auto start = std::chrono::steady_clock::time_point {} + 1s;
  EXPECT_TRUE(gate.request(start));
  EXPECT_FALSE(gate.request(start + KEYFRAME_PENDING_TIMEOUT - 1ms));
  EXPECT_TRUE(gate.request(start + KEYFRAME_PENDING_TIMEOUT));
}

TEST(WebrtcLinkPacingTest, SettlesAfterKeyframesTheEncoderSentOnItsOwn) {
  keyframe_gate_t gate;
  const auto start = std::chrono::steady_clock::time_point {} + 1s;
  // The stream's first frame is a keyframe nobody asked for.
  gate.sent(start);
  EXPECT_FALSE(gate.request(start + 50ms));
  EXPECT_TRUE(gate.request(start + KEYFRAME_SETTLE));
}
