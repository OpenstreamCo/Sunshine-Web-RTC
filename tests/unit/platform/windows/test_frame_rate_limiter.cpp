/**
 * @file tests/unit/platform/windows/test_frame_rate_limiter.cpp
 * @brief Test the arrival-driven capture rate limiter.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <chrono>
  #include <cmath>
  #include <vector>

  // local includes
  #include <src/platform/windows/frame_rate_limiter.h>

using namespace std::chrono_literals;
using limiter_t = platf::dxgi::frame_rate_limiter_t;

namespace {
  constexpr std::chrono::nanoseconds period_60 {16'666'667};
  constexpr std::chrono::nanoseconds tick_125 {8'000'000};
  constexpr std::chrono::nanoseconds tick_120 {8'333'333};

  /**
   * @brief Indices of the frames a limiter accepts from a display at twice the client rate that
   * presents on every tick, with timestamps a few microseconds off the tick.
   */
  std::vector<int> accepted_on_double_rate_display(std::chrono::nanoseconds tolerance) {
    limiter_t limiter {period_60, tolerance};
    const auto origin = limiter_t::clock::time_point {} + 1h;
    std::vector<int> accepted;
    for (int i = 0; i < 600; ++i) {
      const std::chrono::microseconds jitter {(i * 7919) % 41 - 20};
      if (limiter.accept(origin + tick_120 * i + jitter)) {
        accepted.push_back(i);
      }
    }
    return accepted;
  }

  /**
   * @brief Count the frames a limiter accepts when content is presented at @p content_period and
   * composed on a @p tick grid, over @p duration.
   */
  int accepted_frames(std::chrono::nanoseconds content_period, std::chrono::nanoseconds tick, std::chrono::nanoseconds duration) {
    limiter_t limiter {period_60, tick};
    const auto origin = limiter_t::clock::time_point {} + 1h;
    int accepted = 0;
    for (std::chrono::nanoseconds present {0}; present < duration; present += content_period) {
      const auto ticks = (present.count() + tick.count() - 1) / tick.count();
      if (limiter.accept(origin + tick * ticks)) {
        ++accepted;
      }
    }
    return accepted;
  }
}  // namespace

/**
 * @brief The first frame is always accepted.
 */
TEST(FrameRateLimiterTests, AcceptsFirstFrame) {
  limiter_t limiter {period_60, tick_125};
  EXPECT_FALSE(limiter.next_accept_time());
  EXPECT_TRUE(limiter.accept(limiter_t::clock::now()));
  EXPECT_TRUE(limiter.next_accept_time());
}

/**
 * @brief A frame earlier than its slot minus the tolerance is rejected, and one inside it is not.
 */
TEST(FrameRateLimiterTests, RejectsFramesBeforeTheirSlot) {
  limiter_t limiter {period_60, tick_125};
  const auto start = limiter_t::clock::now();
  ASSERT_TRUE(limiter.accept(start));
  EXPECT_EQ(*limiter.next_accept_time(), start + period_60 - tick_125);
  EXPECT_FALSE(limiter.accept(start + 8ms));
  EXPECT_TRUE(limiter.accept(start + 9ms));
}

/**
 * @brief After a stall longer than one period the schedule restarts at the next frame.
 */
TEST(FrameRateLimiterTests, ReanchorsAfterStall) {
  limiter_t limiter {period_60, tick_125};
  const auto start = limiter_t::clock::now();
  ASSERT_TRUE(limiter.accept(start));
  const auto late = start + 100ms;
  EXPECT_TRUE(limiter.accept(late));
  EXPECT_EQ(*limiter.next_accept_time(), late + period_60 - tick_125);
}

/**
 * @brief Reset forgets the schedule.
 */
TEST(FrameRateLimiterTests, ResetForgetsSchedule) {
  limiter_t limiter {period_60, tick_125};
  const auto start = limiter_t::clock::now();
  ASSERT_TRUE(limiter.accept(start));
  limiter.reset();
  EXPECT_FALSE(limiter.next_accept_time());
  EXPECT_TRUE(limiter.accept(start + 1ms));
}

/**
 * @brief Content capped at 60 fps and composed at 125 Hz passes every frame.
 */
TEST(FrameRateLimiterTests, PassesCappedContentOn125HzComposition) {
  EXPECT_EQ(accepted_frames(period_60, tick_125, 10s), 600);
}

/**
 * @brief Content at 62.5 fps composed at 125 Hz is held to about 60 frames per second.
 */
TEST(FrameRateLimiterTests, CapsFasterContentToClientRate) {
  const int accepted = accepted_frames(16ms, tick_125, 10s);
  EXPECT_LE(accepted, 601);
  EXPECT_GE(accepted, 595);
}

/**
 * @brief Content slower than the client rate passes unchanged.
 */
TEST(FrameRateLimiterTests, PassesSlowerContent) {
  EXPECT_EQ(accepted_frames(20ms, tick_125, 10s), 500);
}

/**
 * @brief Composed frames may arrive one display tick before their slot.
 */
TEST(FrameRateLimiterTests, ToleratesOneTickForComposedFrames) {
  EXPECT_EQ(platf::dxgi::arrival_tolerance(tick_125, period_60, false), tick_125);
}

/**
 * @brief Timestamps on the display ticks get half a tick.
 */
TEST(FrameRateLimiterTests, ToleratesHalfATickForTimestampsOnTicks) {
  EXPECT_EQ(platf::dxgi::arrival_tolerance(tick_120, period_60, true), tick_120 / 2);
}

/**
 * @brief The tolerance never exceeds half a client period, or the cap would not hold.
 */
TEST(FrameRateLimiterTests, ToleranceNeverExceedsHalfAPeriod) {
  EXPECT_EQ(platf::dxgi::arrival_tolerance(20ms, period_60, false), period_60 / 2);
  EXPECT_EQ(platf::dxgi::arrival_tolerance(40ms, period_60, true), period_60 / 2);
}

/**
 * @brief Composed timestamps switch to arrival pacing only well above the client rate.
 */
TEST(FrameRateLimiterTests, PacesComposedFramesByArrivalOnlyWellAboveClientRate) {
  EXPECT_TRUE(platf::dxgi::use_arrival_pacing(250, 60, false));
  EXPECT_TRUE(platf::dxgi::use_arrival_pacing(120, 60, false));
  EXPECT_FALSE(platf::dxgi::use_arrival_pacing(120, 90, false));
  EXPECT_FALSE(platf::dxgi::use_arrival_pacing(60, 60, false));
}

/**
 * @brief Timestamps on the display ticks switch as soon as the display is clearly faster.
 */
TEST(FrameRateLimiterTests, PacesTickedFramesByArrivalWhenDisplayIsFaster) {
  EXPECT_TRUE(platf::dxgi::use_arrival_pacing(120, 60, true));
  EXPECT_TRUE(platf::dxgi::use_arrival_pacing(120, 90, true));
  EXPECT_TRUE(platf::dxgi::use_arrival_pacing(144, 120, true));
  EXPECT_FALSE(platf::dxgi::use_arrival_pacing(120, 120, true));
  EXPECT_FALSE(platf::dxgi::use_arrival_pacing(60, 59.94, true));
}

/**
 * @brief A 120 Hz display streamed at 60 fps gives every other frame, never two in a row.
 */
TEST(FrameRateLimiterTests, TakesEveryOtherFrameOfADoubleRateDisplay) {
  const auto accepted = accepted_on_double_rate_display(platf::dxgi::arrival_tolerance(tick_120, period_60, true));
  ASSERT_EQ(accepted.size(), 300u);
  for (size_t i = 1; i < accepted.size(); ++i) {
    EXPECT_EQ(accepted[i] - accepted[i - 1], 2) << "frame " << accepted[i];
  }
}
#endif
