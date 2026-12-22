/**
 * book_check.cc
 *
 * Replays a full TotalView-ITCH 5.0 file through the order book and checks
 * book invariants while it runs:
 *   - after every order message for a stock in trading state T: whether its
 *     book is crossed (or locked). A crossed episode that resolves within
 *     kMaxCrossedNanos is expected (a halt/pause reopening cross executes
 *     over ~1 ms after the stock switches to T); one that lasts longer, or is
 *     still open at end of file, is a violation
 *   - every audit_interval order messages (optional second argument, default
 *     kDefaultAuditInterval) and at end of file: the order
 *     table and the price levels agree
 *
 * Exits 0 only if no invariant was violated.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "book/order_book_handler.h"
#include "itch/messages.h"
#include "itch/parser.h"

namespace {

// Order messages between two full audits, unless given on the command line.
constexpr uint64_t kDefaultAuditInterval = 250'000;

// Longest a crossed book may stay crossed before it counts as a bug. The
// worst legitimate reopening on 12302019 took 1.2 ms.
constexpr uint64_t kMaxCrossedNanos = 100'000'000;  // 100 ms

// Wrapper around the order book handler: forwards every order message, then
// runs the invariant checks.
class InvariantChecker {
 public:
  InvariantChecker(book::OrderBookHandler& order_book, uint64_t audit_interval)
      : order_book_(order_book), audit_interval_(audit_interval) {}

  void OnPrefetchOrder(uint64_t reference_number) {
    order_book_.OnPrefetchOrder(reference_number);
  }

  void OnAddOrderMessage(const itch::AddOrderMessage& message) {
    order_book_.OnAddOrderMessage(message);
    AfterMessage(message.stock_locate, message.timestamp);
  }

  void OnExecuteOrderMessage(const itch::ExecuteOrderMessage& message) {
    order_book_.OnExecuteOrderMessage(message);
    AfterMessage(message.stock_locate, message.timestamp);
  }

  void OnCancelOrderMessage(const itch::CancelOrderMessage& message) {
    order_book_.OnCancelOrderMessage(message);
    AfterMessage(message.stock_locate, message.timestamp);
  }

  void OnDeleteOrderMessage(const itch::DeleteOrderMessage& message) {
    order_book_.OnDeleteOrderMessage(message);
    AfterMessage(message.stock_locate, message.timestamp);
  }

  void OnReplaceOrderMessage(const itch::ReplaceOrderMessage& message) {
    order_book_.OnReplaceOrderMessage(message);
    AfterMessage(message.stock_locate, message.timestamp);
  }

  // Only state T matches orders. In H (halted), P (paused) and Q (quotation
  // only) a crossed book is legitimate, so the crossed check is skipped.
  void OnTradingActionMessage(const itch::TradingActionMessage& message) {
    is_trading_[message.stock_locate] =
        message.state == itch::TradingState::kTrading;
    if (!is_trading_[message.stock_locate]) {
      EndEpisode(message.stock_locate, message.timestamp);
    }
  }

  // Runs the final audit and prints the summary. Returns true if clean.
  bool Finish() {
    Audit();
    for (uint32_t locate = 0; locate <= UINT16_MAX; ++locate) {
      const CrossedEpisode& episode = episodes_[locate];
      if (episode.open && !episode.reported) {
        ++long_episode_count_;
        ReportLongEpisode(static_cast<uint16_t>(locate), episode,
                          "still crossed at end of file");
      }
    }
    std::cout
        << "Order messages:    " << message_count_ << '\n'
        << "Crossed episodes:  " << short_episode_count_ + long_episode_count_
        << " (" << short_episode_count_ << " resolved within "
        << static_cast<double>(kMaxCrossedNanos) / 1e6 << " ms, longest "
        << static_cast<double>(longest_short_episode_) / 1e6 << " ms; "
        << long_episode_count_ << " violations)\n"
        << "Audits run:        " << audit_count_ << '\n'
        << "Audit mismatches:  " << audit_mismatch_count_ << '\n'
        << "Avg audit time:    "
        << std::chrono::duration<double, std::milli>(audit_time_).count() /
               static_cast<double>(audit_count_)
        << " ms\n";
    return long_episode_count_ == 0 && audit_mismatch_count_ == 0;
  }

 private:
  // A stretch of consecutive messages during which a stock's book is crossed.
  struct CrossedEpisode {
    bool open = false;
    bool reported = false;  // already counted as a violation
    uint64_t start_timestamp = 0;
    uint64_t start_message = 0;
    uint64_t messages = 0;
    uint32_t first_bid = 0;  // bid/ask when it became crossed
    uint32_t first_ask = 0;
  };

  book::OrderBookHandler& order_book_;
  uint64_t audit_interval_;
  uint64_t message_count_ = 0;
  uint64_t audit_count_ = 0;
  uint64_t short_episode_count_ = 0;
  uint64_t long_episode_count_ = 0;
  uint64_t longest_short_episode_ = 0;  // nanoseconds
  std::vector<CrossedEpisode> episodes_ =
      std::vector<CrossedEpisode>(UINT16_MAX + 1);
  uint64_t audit_mismatch_count_ = 0;
  // Indexed by stock locate. Starts false: a stock counts as trading only
  // after an H message says T (NASDAQ sends one per stock before the open).
  std::vector<bool> is_trading_ = std::vector<bool>(UINT16_MAX + 1);
  std::unordered_map<uint64_t, uint64_t> order_sums_;
  std::chrono::steady_clock::duration audit_time_{};

  void AfterMessage(uint16_t stock_locate, uint64_t timestamp) {
    ++message_count_;
    if (is_trading_[stock_locate]) {
      CheckNotCrossed(stock_locate, timestamp);
    }

    if (message_count_ % audit_interval_ == 0) {
      Audit();
    }
  }

  void CheckNotCrossed(uint16_t stock_locate, uint64_t timestamp) {
    std::optional<book::PriceLevel> top_ask = order_book_.BestAsk(stock_locate);
    std::optional<book::PriceLevel> top_bid = order_book_.BestBid(stock_locate);
    const bool crossed = top_ask.has_value() && top_bid.has_value() &&
                         top_ask->price <= top_bid->price;
    if (!crossed) {
      EndEpisode(stock_locate, timestamp);
      return;
    }

    CrossedEpisode& episode = episodes_[stock_locate];
    if (!episode.open) {
      episode = CrossedEpisode{.open = true,
                               .start_timestamp = timestamp,
                               .start_message = message_count_,
                               .first_bid = top_bid->price,
                               .first_ask = top_ask->price};
    }
    ++episode.messages;
    if (!episode.reported &&
        timestamp - episode.start_timestamp > kMaxCrossedNanos) {
      episode.reported = true;
      ++long_episode_count_;
      ReportLongEpisode(stock_locate, episode, "crossed for too long");
    }
  }

  // Closes the stock's open episode, if any, at the given time.
  void EndEpisode(uint16_t stock_locate, uint64_t timestamp) {
    CrossedEpisode& episode = episodes_[stock_locate];
    if (!episode.open) {
      return;
    }
    if (!episode.reported) {
      ++short_episode_count_;
      longest_short_episode_ =
          std::max(longest_short_episode_, timestamp - episode.start_timestamp);
    }
    episode.open = false;
  }

  void ReportLongEpisode(uint16_t stock_locate, const CrossedEpisode& episode,
                         const char* reason) {
    std::cout << "CROSSED " << reason << ": locate=" << stock_locate
              << " since msg #" << episode.start_message
              << " t=" << episode.start_timestamp
              << " bid=" << episode.first_bid << " ask=" << episode.first_ask
              << " (" << episode.messages << " messages so far)\n";
  }

  // One key per (stock, side, price): locate in bits 33-48, side in bit 32,
  // price in bits 0-31.
  static uint64_t LevelKey(uint16_t stock_locate, itch::BuySellIndicator side,
                           uint32_t price) {
    const uint64_t is_sell = side == itch::BuySellIndicator::kSell ? 1 : 0;
    return (uint64_t{stock_locate} << 33) | (is_sell << 32) | price;
  }

  void ReportAuditMismatch(uint16_t stock_locate, itch::BuySellIndicator side,
                           uint32_t price, uint64_t level_shares,
                           uint64_t order_shares) {
    ++audit_mismatch_count_;
    std::cout << "AUDIT msg #" << message_count_ << " locate=" << stock_locate
              << " side=" << static_cast<char>(side) << " price=" << price
              << " level_shares=" << level_shares
              << " order_shares=" << order_shares << '\n';
  }

  // Compares one side of one stock's levels against the order sums, erasing
  // each matched sum so that leftovers are orders without a level.
  void CompareSide(uint16_t stock_locate, itch::BuySellIndicator side,
                   const std::vector<book::PriceLevel>& levels) {
    for (const book::PriceLevel& level : levels) {
      const auto it =
          order_sums_.find(LevelKey(stock_locate, side, level.price));
      const uint64_t order_shares = it == order_sums_.end() ? 0 : it->second;
      if (order_shares != level.shares) {
        ReportAuditMismatch(stock_locate, side, level.price, level.shares,
                            order_shares);
      }
      if (it != order_sums_.end()) {
        order_sums_.erase(it);
      }
    }
  }

  // Full audit: sums shares of every live order per (stock, side, price), then
  // checks both directions: every level matches its orders' sum, and every
  // sum has a level.
  void Audit() {
    const auto start = std::chrono::steady_clock::now();
    ++audit_count_;

    order_sums_.clear();
    order_book_.ForEachOrder([this](const book::OrderEntry& order) {
      order_sums_[LevelKey(order.stock_locate, order.buy_sell_indicator,
                           order.price)] += order.shares;
    });

    constexpr std::size_t kAllLevels = std::numeric_limits<std::size_t>::max();
    for (uint32_t locate = 0; locate <= UINT16_MAX; ++locate) {
      const auto stock_locate = static_cast<uint16_t>(locate);
      CompareSide(stock_locate, itch::BuySellIndicator::kBuy,
                  order_book_.TopNBid(stock_locate, kAllLevels));
      CompareSide(stock_locate, itch::BuySellIndicator::kSell,
                  order_book_.TopNAsk(stock_locate, kAllLevels));
    }

    // Whatever is left has orders but no level.
    for (const auto& [key, order_shares] : order_sums_) {
      const auto side = ((key >> 32) & 1) != 0 ? itch::BuySellIndicator::kSell
                                               : itch::BuySellIndicator::kBuy;
      ReportAuditMismatch(static_cast<uint16_t>(key >> 33), side,
                          static_cast<uint32_t>(key), 0, order_shares);
    }

    audit_time_ += std::chrono::steady_clock::now() - start;
  }
};

}  // namespace

int main(int argc, char* argv[]) {
  if (argc < 2) {
    std::cerr << "Please provide the binary ITCH data file as argument."
              << '\n';
    return 1;
  }

  try {
    book::OrderBookHandler order_book;
    const uint64_t audit_interval =
        argc >= 3 ? std::stoull(argv[2]) : kDefaultAuditInterval;
    if (audit_interval == 0) {
      throw std::runtime_error("Audit interval must be at least 1.");
    }
    InvariantChecker checker{order_book, audit_interval};
    itch::Parser<InvariantChecker> parser{checker};
    std::ifstream ifile(argv[1], std::ifstream::binary);

    if (!ifile.is_open()) {
      throw std::runtime_error("Couldn't open file.");
    }

    constexpr std::size_t kBufSize = 65536;  // 64 KiB
    std::array<unsigned char, kBufSize> buf;
    // char may alias any object's bytes, so viewing buf as char* is safe.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    char* raw_buf = reinterpret_cast<char*>(buf.data());
    while (ifile) {
      ifile.read(raw_buf, kBufSize);
      parser.Parse(buf.data(), static_cast<std::size_t>(ifile.gcount()));
    }

    if (ifile.bad()) {
      throw std::runtime_error("Error occured while reading file.");
    }

    if (parser.HasPendingBytes()) {
      throw std::runtime_error("File is truncated, expected more data.");
    }

    return checker.Finish() ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
