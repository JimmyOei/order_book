/**
 * book_snapshot.cc
 *
 * Keeps an order book for all stocks from the TotalView-ITCH 5.0 binary file
 * and prints the top levels of every stock at fixed times of day, in the same
 * format as scripts/reference_book.py so the two can be diffed:
 *
 *   <HH:MM:SS or END> <stock locate> <B|S> <rank> <price> <shares>
 *
 * A snapshot labelled T is taken just before the first order message with
 * timestamp >= T.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "book/order_book_handler.h"
#include "itch/messages.h"
#include "itch/parser.h"

namespace {

constexpr std::size_t kLevelsToPrint = 5;
constexpr uint64_t kNanosPerSecond = 1'000'000'000ULL;

// Every hour from 04:00 to 20:00, plus the 09:30 open; seconds since midnight.
std::vector<uint64_t> SnapshotTimes() {
  std::vector<uint64_t> times;
  for (uint64_t hour = 4; hour <= 20; ++hour) {
    times.push_back(hour * 3600);
    if (hour == 9) {
      times.push_back(9 * 3600 + 30 * 60);
    }
  }
  return times;
}

std::string FormatTime(uint64_t seconds) {
  std::ostringstream out;
  out << std::setfill('0') << std::setw(2) << seconds / 3600 << ':'
      << std::setw(2) << seconds / 60 % 60 << ':' << std::setw(2)
      << seconds % 60;
  return out.str();
}

void PrintSide(std::ostream& out, const std::string& label,
               uint16_t stock_locate, char side,
               const std::vector<book::PriceLevel>& levels) {
  for (std::size_t i = 0; i < levels.size(); ++i) {
    out << label << ' ' << stock_locate << ' ' << side << ' ' << i + 1 << ' '
        << levels[i].price << ' ' << levels[i].shares << '\n';
  }
}

void PrintAllBooks(std::ostream& out, const book::OrderBookHandler& order_book,
                   const std::string& label) {
  for (uint32_t locate = 0; locate <= UINT16_MAX; ++locate) {
    const auto stock_locate = static_cast<uint16_t>(locate);
    PrintSide(out, label, stock_locate, 'B',
              order_book.TopNBid(stock_locate, kLevelsToPrint));
    PrintSide(out, label, stock_locate, 'S',
              order_book.TopNAsk(stock_locate, kLevelsToPrint));
  }
}

// Wrapper around the order book handler that prints every stock's book
// just before the first order message at or after each snapshot time.
class AllBooksPrinter {
 public:
  explicit AllBooksPrinter(book::OrderBookHandler& order_book)
      : order_book_(order_book), times_(SnapshotTimes()) {}

  void OnPrefetchOrder(uint64_t reference_number) {
    order_book_.OnPrefetchOrder(reference_number);
  }

  void OnAddOrderMessage(const itch::AddOrderMessage& message) {
    BeforeMessage(message.timestamp);
    order_book_.OnAddOrderMessage(message);
  }

  void OnExecuteOrderMessage(const itch::ExecuteOrderMessage& message) {
    BeforeMessage(message.timestamp);
    order_book_.OnExecuteOrderMessage(message);
  }

  void OnCancelOrderMessage(const itch::CancelOrderMessage& message) {
    BeforeMessage(message.timestamp);
    order_book_.OnCancelOrderMessage(message);
  }

  void OnDeleteOrderMessage(const itch::DeleteOrderMessage& message) {
    BeforeMessage(message.timestamp);
    order_book_.OnDeleteOrderMessage(message);
  }

  void OnReplaceOrderMessage(const itch::ReplaceOrderMessage& message) {
    BeforeMessage(message.timestamp);
    order_book_.OnReplaceOrderMessage(message);
  }

  void Finish() { PrintAllBooks(std::cout, order_book_, "END"); }

 private:
  book::OrderBookHandler& order_book_;
  std::vector<uint64_t> times_;
  std::size_t next_ = 0;

  void BeforeMessage(uint64_t timestamp) {
    while (next_ < times_.size() &&
           timestamp >= times_[next_] * kNanosPerSecond) {
      PrintAllBooks(std::cout, order_book_, FormatTime(times_[next_]));
      ++next_;
    }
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
    AllBooksPrinter printer{order_book};
    itch::Parser<AllBooksPrinter> parser{printer};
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

    printer.Finish();
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
  return 0;
}
