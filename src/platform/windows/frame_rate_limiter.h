/**
 * @file src/platform/windows/frame_rate_limiter.h
 * @brief Declarations for the arrival-driven capture rate limiter.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <optional>

namespace platf::dxgi {
  /**
   * @brief How much earlier than its slot the limiter accepts a frame.
   *
   * @details One display tick, so that a frame composed on the tick before its slot still goes
   * out. When the timestamps are the ticks themselves and the display rate is a multiple of the
   * client rate (a 120 Hz display streamed at 60 fps), every other frame lands exactly one tick
   * before its slot and timestamp jitter decides whether it is taken: the stream alternates
   * between odd and even frames and the motion stutters. Half a tick keeps that choice away from
   * the boundary. Never more than half a client period, so the cap still holds.
   *
   * @param tick Display refresh interval.
   * @param period Client frame period.
   * @param on_ticks Frame timestamps are the display ticks the frames were presented on.
   * @return Early-arrival tolerance for frame_rate_limiter_t.
   */
  inline std::chrono::nanoseconds arrival_tolerance(std::chrono::nanoseconds tick, std::chrono::nanoseconds period, bool on_ticks) {
    return std::min(on_ticks ? tick / 2 : tick, period / 2);
  }

  /**
   * @brief Whether capture should send frames as they arrive instead of on a client-rate grid.
   *
   * @details A grid over a faster display loses the cadence: at 90 fps over 120 Hz it sends runs
   * of consecutive frames and then skips, where three frames out of four in a steady 1-1-2
   * pattern are expected. With timestamps on the display ticks the limiter keeps that pattern at
   * any rate clearly above the client's; a display at the client rate stays on the grid, where
   * every frame already has its own slot. Composed timestamps (Desktop Duplication of an RDP
   * session) switch only well above the client rate, as before.
   *
   * @param display_rate Display refresh rate in Hz.
   * @param client_rate Client frame rate in frames per second.
   * @param on_ticks Frame timestamps are the display ticks the frames were presented on.
   * @return True to use frame_rate_limiter_t.
   */
  inline bool use_arrival_pacing(double display_rate, double client_rate, bool on_ticks) {
    return display_rate >= client_rate * (on_ticks ? 1.1 : 1.5);
  }

  /**
   * @brief Passes captured frames as they arrive while capping their average rate.
   *
   * @details When the display composes much faster than the client frame rate, sampling it on a
   * fixed client-rate grid loses frames: content updates land on display ticks, so a grid slot can
   * fall just before the next update and come back empty. This limiter instead accepts each new
   * frame when it arrives, as long as it is not earlier than its slot minus a tolerance of one
   * display tick. Slots advance by one client frame period per accepted frame, so the long-run
   * rate never exceeds the client frame rate. After a stall longer than one period the schedule is
   * re-anchored on the next frame.
   */
  class frame_rate_limiter_t {
  public:
    using clock = std::chrono::steady_clock;  ///< Clock used for frame timestamps.

    /**
     * @brief Create a limiter.
     *
     * @param period Client frame period: the minimum average spacing between accepted frames.
     * @param tolerance How much earlier than its slot a frame may still be accepted.
     */
    frame_rate_limiter_t(std::chrono::nanoseconds period, std::chrono::nanoseconds tolerance):
        period_ {period},
        tolerance_ {tolerance} {
    }

    /**
     * @brief Decide whether a frame that became available at @p timestamp should be sent.
     *
     * @param timestamp Time the frame was composed.
     * @return True when the frame should be sent; the next slot is then advanced.
     */
    bool accept(clock::time_point timestamp) {
      if (!next_slot_ || timestamp > *next_slot_ + period_) {
        next_slot_ = timestamp + period_;
        return true;
      }
      if (timestamp + tolerance_ >= *next_slot_) {
        *next_slot_ += period_;
        return true;
      }
      return false;
    }

    /**
     * @brief Time from which the next frame will be accepted.
     *
     * @return The earliest accepted timestamp, or no value before the first frame.
     */
    [[nodiscard]] std::optional<clock::time_point> next_accept_time() const {
      if (!next_slot_) {
        return std::nullopt;
      }
      return *next_slot_ - tolerance_;
    }

    /**
     * @brief Forget the schedule; the next frame is accepted and re-anchors it.
     */
    void reset() {
      next_slot_.reset();
    }

  private:
    std::chrono::nanoseconds period_;  ///< Client frame period.
    std::chrono::nanoseconds tolerance_;  ///< Early-arrival tolerance.
    std::optional<clock::time_point> next_slot_;  ///< Slot of the next frame to send.
  };
}  // namespace platf::dxgi
