/**
 * @file tests/unit/platform/windows/test_misc.cpp
 * @brief Tests for Windows thread priority mapping and QPC time conversion.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <array>
  #include <chrono>
  #include <utility>

  // platform includes
  #include <Windows.h>

  // local includes
  #include <src/platform/common.h>
  #include <src/platform/windows/misc.h>
  #include <src/utility.h>

using namespace std::chrono_literals;

/**
 * @brief A QPC difference of one frequency's worth of ticks is one second, and so on.
 */
TEST(WindowsQpcTest, ConvertsTickDifferencesToNanoseconds) {
  LARGE_INTEGER frequency;
  ASSERT_TRUE(QueryPerformanceFrequency(&frequency));
  const int64_t base = 1'000'000;
  EXPECT_EQ(platf::qpc_time_difference(base + frequency.QuadPart, base), 1s);
  // A millisecond is not a whole number of ticks on every counter.
  EXPECT_NEAR(static_cast<double>(platf::qpc_time_difference(base + frequency.QuadPart / 1000, base).count()), 1e6, 1e3);
  EXPECT_EQ(platf::qpc_time_difference(base, base + frequency.QuadPart), -1s);
  // An hour of ticks, beyond what ticks * 1e9 can hold in int64 at 10 MHz.
  EXPECT_EQ(platf::qpc_time_difference(base + frequency.QuadPart * 3600, base), 3600s);
}

/**
 * @brief A timestamp rebuilt from a QPC reading lands where steady_clock was at that reading.
 */
TEST(WindowsQpcTest, RebuildsPastTimestamps) {
  const auto then_qpc = platf::qpc_counter();
  const auto then = std::chrono::steady_clock::now();
  Sleep(20);
  const auto rebuilt = std::chrono::steady_clock::now() - platf::qpc_time_difference(platf::qpc_counter(), then_qpc);
  EXPECT_LT(std::chrono::abs(rebuilt - then), 1ms);
}

TEST(WindowsThreadPriorityTest, MapsEveryPriorityAndIgnoresUnknownValues) {
  using enum platf::thread_priority_e;
  const auto thread = GetCurrentThread();
  const auto original_priority = GetThreadPriority(thread);
  ASSERT_NE(original_priority, THREAD_PRIORITY_ERROR_RETURN);
  const auto restore_priority = util::fail_guard([thread, original_priority]() {
    EXPECT_TRUE(SetThreadPriority(thread, original_priority));
  });
  const std::array cases {
    std::pair {low, THREAD_PRIORITY_BELOW_NORMAL},
    std::pair {normal, THREAD_PRIORITY_NORMAL},
    std::pair {high, THREAD_PRIORITY_ABOVE_NORMAL},
    std::pair {critical, THREAD_PRIORITY_HIGHEST},
  };
  for (const auto &[priority, expected] : cases) {
    platf::adjust_thread_priority(priority);
    EXPECT_EQ(GetThreadPriority(thread), expected);
  }
  platf::adjust_thread_priority(static_cast<platf::thread_priority_e>(-1));
  EXPECT_EQ(GetThreadPriority(thread), THREAD_PRIORITY_HIGHEST);
}
#endif
