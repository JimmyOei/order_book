/**
 * book_bench.cc
 *
 * Benchmarks sections of the order book program:
 * Message only, Parsing only, parsing + building book
 */

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "book/order_book_handler.h"
#include "itch/parser.h"

namespace {

// Writes to a volatile can't be optimised away
volatile std::uint64_t g_sink = 0;

template <class Handler>
std::int64_t RunOnce(unsigned char* buffer, const std::size_t size,
                     const uint64_t message_count) {
  Handler handler;
  itch::Parser<Handler> parser{handler};

  const auto start = std::chrono::steady_clock::now();
  parser.Parse(buffer, size);
  const auto end = std::chrono::steady_clock::now();
  const auto elapsed_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
  if constexpr (requires { handler.GetChecksum(); }) {
    g_sink = g_sink + handler.GetChecksum();
  }
  if constexpr (requires { handler.GetTotalMessages(); }) {
    if (handler.GetTotalMessages() != message_count) {
      throw std::runtime_error(
          "Handler's message count does not equal benchmark data's message "
          "count.");
    }
  }
  return elapsed_ns.count();
}

template <class Handler>
std::vector<std::int64_t> RunMany(unsigned char* buffer, const std::size_t size,
                                  const std::size_t n,
                                  const uint64_t message_count) {
  std::vector<std::int64_t> times;
  times.reserve(n);
  for (std::size_t i = 0; i < n; i++) {
    times.push_back(RunOnce<Handler>(buffer, size, message_count));
  }
  return times;
}

void PrintResult(std::string_view name, std::vector<std::int64_t> times,
                 std::uint64_t message_count) {
  if (times.empty() || message_count == 0) {
    std::cout << name << ": no runs or no messages\n";
    return;
  }

  std::ranges::sort(times);
  const std::size_t n = times.size();
  const double median_ns = n % 2 == 1 ? static_cast<double>(times[n / 2])
                                      : (static_cast<double>(times[n / 2 - 1]) +
                                         static_cast<double>(times[n / 2])) /
                                            2.0;
  const auto per_msg = [message_count](double ns) {
    return ns / static_cast<double>(message_count);
  };

  std::cout << std::fixed << std::setprecision(2) << name << " (" << n
            << " runs, " << message_count << " msgs)\n"
            << "  median: " << std::setw(8) << per_msg(median_ns) << " ns/msg\n"
            << "  min:    " << std::setw(8)
            << per_msg(static_cast<double>(times.front())) << " ns/msg\n"
            << "  max:    " << std::setw(8)
            << per_msg(static_cast<double>(times.back())) << " ns/msg\n"
            << "  spread: " << std::setw(8)
            << 100.0 * static_cast<double>(times.back() - times.front()) /
                   static_cast<double>(times.front())
            << " %\n\n";
}

class MessageOnlyHandler {
 public:
  MessageOnlyHandler() = default;

  void OnMessage(unsigned char /*message_type*/) { total_count_++; };

  [[nodiscard]] std::uint64_t GetTotalMessages() const { return total_count_; };

 private:
  std::uint64_t total_count_{};
};

class ParsingOnlyHandler {
 public:
  ParsingOnlyHandler() = default;

  void OnMessage(unsigned char /*message_type*/) { total_count_++; };

  [[nodiscard]] std::uint64_t GetTotalMessages() const { return total_count_; };

  // Sum of every decoded field, so the decoding can't be optimised away.
  [[nodiscard]] std::uint64_t GetChecksum() const { return checksum_; }

  void OnAddOrderMessage(const itch::AddOrderMessage& message) {
    AddToChecksum(message.timestamp, message.stock_locate,
                  message.reference_number, message.price, message.shares,
                  static_cast<std::uint64_t>(message.buy_sell_indicator));
  }

  void OnCancelOrderMessage(const itch::CancelOrderMessage& message) {
    AddToChecksum(message.timestamp, message.stock_locate,
                  message.reference_number, message.shares);
  }

  void OnExecuteOrderMessage(const itch::ExecuteOrderMessage& message) {
    AddToChecksum(message.timestamp, message.stock_locate,
                  message.reference_number, message.shares);
  }

  void OnDeleteOrderMessage(const itch::DeleteOrderMessage& message) {
    AddToChecksum(message.timestamp, message.stock_locate,
                  message.reference_number);
  }

  void OnReplaceOrderMessage(const itch::ReplaceOrderMessage& message) {
    AddToChecksum(message.timestamp, message.stock_locate,
                  message.original_reference_number,
                  message.new_reference_number, message.price, message.shares);
  }

 private:
  std::uint64_t total_count_{};
  std::uint64_t checksum_{};

  template <typename... Fields>
  void AddToChecksum(Fields... fields) {
    checksum_ += (static_cast<std::uint64_t>(fields) + ...);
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
    std::size_t n = 10;
    if (argc >= 3) {
      const std::int64_t parsed = std::stoll(argv[2]);
      if (parsed <= 0) {
        throw std::runtime_error("Number of runs must be positive.");
      }
      n = static_cast<std::size_t>(parsed);
    }

    std::int64_t buf_size = 2147483648;  // 2 GiB
    if (argc >= 4) {
      buf_size = std::stoll(argv[3]);
      if (buf_size <= 0) {
        throw std::runtime_error("Data size must be positive.");
      }
    }

    std::ifstream ifile(argv[1], std::ifstream::binary);

    if (!ifile.is_open()) {
      throw std::runtime_error("Couldn't open file.");
    }

    std::vector<unsigned char> buf;
    buf.resize(static_cast<std::size_t>(buf_size));
    // char may alias any object's bytes, so viewing buf as char* is safe.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    char* raw_buf = reinterpret_cast<char*>(buf.data());
    if (ifile) {
      ifile.read(raw_buf, buf_size);
    }
    auto size_read = static_cast<std::size_t>(ifile.gcount());
    if (size_read == 0) {
      throw std::runtime_error("Nothing is read from file");
    }

    std::uint64_t message_count = 0;
    {
      MessageOnlyHandler message_counter;
      itch::Parser<MessageOnlyHandler> parser{message_counter};
      parser.Parse(buf.data(), size_read);
      message_count = message_counter.GetTotalMessages();
    }

    constexpr std::string_view kMessageOnly = "Message Only";
    PrintResult(
        kMessageOnly,
        RunMany<MessageOnlyHandler>(buf.data(), size_read, n, message_count),
        message_count);

    constexpr std::string_view kParsingOnly = "Parsing Only";
    PrintResult(
        kParsingOnly,
        RunMany<ParsingOnlyHandler>(buf.data(), size_read, n, message_count),
        message_count);

    constexpr std::string_view kOrderBook = "Order Book";
    PrintResult(kOrderBook,
                RunMany<book::OrderBookHandler>(buf.data(), size_read, n,
                                                message_count),
                message_count);

  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
  return 0;
}
