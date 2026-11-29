/**
 * @file src/webrtc/link_pacing.h
 * @brief Declarations for fitting the TV stream to the TV's network link.
 *
 * A TV on a 100 Mbps port cannot take what a PC on a gigabit port can send. Video sent faster
 * than the TV's link overflows the switch in front of it, the TV asks for the lost packets and
 * for a new keyframe, and every keyframe is many times the size of an ordinary frame, so it
 * overflows the link again: a picture that stays black for seconds while the PC sends more than
 * ever. Everything here keeps the stream inside the link instead: the rate packets leave at,
 * the bitrate the encoder targets, and how often a keyframe may be sent.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace webrtc_stream::link_pacing {

  /**
   * @brief Rate video is paced at when the TV does not report its link: 80% of 1 Gbps, the
   * GameStream sender's rate.
   */
  constexpr int DEFAULT_PACED_KBPS = 800'000;

  /**
   * @brief Share of a reported link the paced video may fill. The rest is Ethernet, IP, UDP and
   * SRTP overhead, audio and input.
   */
  constexpr int LINK_PACING_PERCENT = 90;

  /**
   * @brief Share of a reported link the stream's bitrate may use.
   *
   * A keyframe is ten or twenty times an average frame. The difference between the paced rate and
   * the bitrate is what carries it, and what lets the frames queued behind it catch up, in a
   * fraction of a second rather than several.
   */
  constexpr int LINK_STREAM_PERCENT = 60;

  constexpr int MIN_LINK_KBPS = 10'000;  ///< Slowest link a TV may report.
  constexpr int MAX_LINK_KBPS = 100'000'000;  ///< Fastest link a TV may report.

  /**
   * @brief Packets kept to answer the TV's retransmission requests.
   *
   * A 4K keyframe is up to a few thousand packets. With fewer kept, a packet lost at the start
   * of one can no longer be resent by the time the TV asks for it, and the TV asks for a whole
   * new keyframe instead.
   */
  constexpr std::size_t NACK_HISTORY_PACKETS = 4096;

  /**
   * @brief RTP payload per packet when the TV is on the local network.
   *
   * Room is left in a 1500-byte frame for IPv6, UDP, the SRTP tag, the RTP header and its
   * extensions. libdatachannel's default of 1220 assumes a 1280-byte path, which a LAN is not,
   * and costs the TV one packet in eight more to receive and decrypt.
   */
  constexpr std::size_t LAN_MAX_FRAGMENT_SIZE = 1380;

  /**
   * @brief How long after a keyframe has gone out further requests are taken as having crossed it.
   *
   * The TV keeps asking until a keyframe arrives, several times per frame while one is on its way.
   * Encoding one per request sent a dozen multi-megabyte keyframes a second, which is what kept
   * the link overflowing.
   */
  constexpr std::chrono::milliseconds KEYFRAME_SETTLE {250};

  /**
   * @brief How long a requested keyframe may take to be encoded and sent before a new request
   * is honoured anyway.
   */
  constexpr std::chrono::milliseconds KEYFRAME_PENDING_TIMEOUT {1000};

  /**
   * @brief Data sent ahead of the paced rate at most, as one burst.
   */
  constexpr std::chrono::microseconds PACING_BURST {1000};

  /**
   * @brief Rate to pace video at.
   * @param link_kbps The TV's link in kilobits per second, or 0 when it is unknown.
   * @return Kilobits per second.
   */
  constexpr int paced_kbps(int link_kbps) {
    return link_kbps > 0 ? std::min(DEFAULT_PACED_KBPS, link_kbps / 100 * LINK_PACING_PERCENT) : DEFAULT_PACED_KBPS;
  }

  /**
   * @brief Total stream bitrate, limited to what the TV's link can carry with keyframes.
   * @param requested_kbps Bitrate the TV asked for.
   * @param link_kbps The TV's link in kilobits per second, or 0 when it is unknown.
   * @return Kilobits per second.
   */
  constexpr int stream_bitrate_kbps(int requested_kbps, int link_kbps) {
    return link_kbps > 0 ? std::min(requested_kbps, link_kbps / 100 * LINK_STREAM_PERCENT) : requested_kbps;
  }

  /**
   * @brief Largest RTP payload for a TV.
   * @param network_type How the TV is connected: "ethernet", "wifi" or "unknown".
   * @return The payload size, or nothing to keep libdatachannel's default.
   */
  constexpr std::optional<std::size_t> max_fragment_size(std::string_view network_type) {
    if (network_type == "ethernet" || network_type == "wifi") {
      return LAN_MAX_FRAGMENT_SIZE;
    }
    return std::nullopt;
  }

  /**
   * @brief Releases packets at a fixed rate, in bursts of at most @ref PACING_BURST.
   *
   * It tracks when the link will have sent everything handed to it so far. A packet leaves at once
   * while that is less than a burst away; otherwise it waits until the link is clear. An idle link
   * earns no credit: what was not sent while it was idle is not sent later as one large burst.
   */
  class pacing_clock_t {
  public:
    /**
     * @brief Pace at the given rate.
     * @param kbps Kilobits per second.
     */
    explicit pacing_clock_t(int kbps):
        _bytes_per_ms {std::max<std::int64_t>(1, std::int64_t {kbps} / 8)} {
    }

    /**
     * @brief Account for bytes about to be sent and say whether to wait first.
     * @param bytes The packet's bytes, plus any the link carried meanwhile outside the pacer.
     * @param now Current time.
     * @return When the packet may leave, or nothing when it may leave now.
     */
    std::optional<std::chrono::steady_clock::time_point> admit(std::size_t bytes, std::chrono::steady_clock::time_point now) {
      if (_link_clear_at < now) {
        _link_clear_at = now;
      }
      std::optional<std::chrono::steady_clock::time_point> due;
      if (_link_clear_at - now > PACING_BURST) {
        due = _link_clear_at;
      }
      _link_clear_at += duration(bytes);
      return due;
    }

    /**
     * @brief Time the given bytes take at the paced rate.
     * @param bytes Bytes.
     * @return Duration.
     */
    std::chrono::nanoseconds duration(std::size_t bytes) const {
      return std::chrono::nanoseconds {static_cast<std::int64_t>(bytes) * 1'000'000 / _bytes_per_ms};
    }

    /**
     * @brief Bytes the paced rate sends per millisecond.
     * @return Bytes.
     */
    std::int64_t bytes_per_ms() const {
      return _bytes_per_ms;
    }

  private:
    std::int64_t _bytes_per_ms;  ///< Paced rate.
    std::chrono::steady_clock::time_point _link_clear_at {};  ///< When the link will have sent everything admitted so far.
  };

  /**
   * @brief Lets one keyframe be on its way at a time.
   */
  class keyframe_gate_t {
  public:
    /**
     * @brief Decide whether a keyframe request should make the encoder send one.
     * @param now Current time.
     * @return True when a keyframe should be encoded.
     */
    bool request(std::chrono::steady_clock::time_point now) {
      if (_pending && now - _requested_at < KEYFRAME_PENDING_TIMEOUT) {
        return false;
      }
      if (_sent_at && now - *_sent_at < KEYFRAME_SETTLE) {
        return false;
      }
      _pending = true;
      _requested_at = now;
      return true;
    }

    /**
     * @brief Note that a keyframe has gone out in full, requested or not.
     * @param now Current time.
     */
    void sent(std::chrono::steady_clock::time_point now) {
      _pending = false;
      _sent_at = now;
    }

  private:
    bool _pending = false;  ///< A keyframe has been asked of the encoder and not sent yet.
    std::chrono::steady_clock::time_point _requested_at {};  ///< When it was asked for.
    std::optional<std::chrono::steady_clock::time_point> _sent_at;  ///< When the last keyframe went out.
  };
}  // namespace webrtc_stream::link_pacing
