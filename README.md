# Order Book

This is a personal project on learning how to work with NASDAQ TotalView ITCH 5.0 market data feed, parse its binary files, and rebuild the full limit order book.

## Tools

Each tool is a small executable in `src/tools/` built on the shared ITCH parser
in `src/itch/`. All tools take the path to a raw (decompressed) ITCH 5.0 file
as their first argument.

| Tool        | Source                         | What it does                                                                                               |
|-------------|--------------------------------|------------------------------------------------------------------------------------------------------------|
| `counter`   | `src/tools/message_counter.cc` | Prints how many messages of each type were in the binary. |
| `orderbook` | `src/tools/order_book.cc`      | Builds the book for every symbol and prints the top 5 levels of one ticker (second argument, e.g. `AAPL`) at fixed times of day. |
| `bookcheck` | `src/tools/book_check.cc`      | Replays the whole day and checks book invariants: no crossed book lasting over 100 ms while trading and order table == price levels. Exits 1 on any violation. |
| `booksnapshot` | `src/tools/book_snapshot.cc` | Prints the top 5 levels of every stock, hourly 04:00–20:00, at 09:30 and at end of file. Same format as `scripts/reference_book.py`, so the two can be diffed. |

`scripts/reference_book.py` is an independent, deliberately simple Python
reference book to compare with the C++ code.

```sh
python3 scripts/reference_book.py data/12302019.NASDAQ_ITCH50 > ref.txt
./build/release/booksnapshot data/12302019.NASDAQ_ITCH50 > cpp.txt
diff ref.txt cpp.txt && echo identical
```

## Prerequisites

Developed on Ubuntu 24.04 (WSL2).

```sh
sudo apt install g++ gdb cmake ninja-build clang clang-format clang-tidy
```

Requires CMake ≥ 3.25 and a C++20 compiler (tested with GCC 13 and Clang 18).

## Data

The tools read raw NASDAQ TotalView-ITCH 5.0 files. The sample day used during
development is `12302019.NASDAQ_ITCH50.gz` from
<https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/> (~3.5 GB compressed, ~8.3 GB raw).

```sh
mkdir -p data
# download 12302019.NASDAQ_ITCH50.gz into data/, then:
gunzip -k data/12302019.NASDAQ_ITCH50.gz
```

## Build

Builds are driven by CMake presets; each preset gets its own directory under
`build/<preset>/`.

| Preset        | Build type     | Purpose                                                   |
|---------------|----------------|-----------------------------------------------------------|
| `debug`       | Debug          | Day-to-day development, with AddressSanitizer + UBSan      |
| `debug-clang` | Debug          | Same as `debug`, compiled with Clang                       |
| `release`     | Release        | `-O3 -march=native`; use for timings and benchmarks        |
| `profile`     | RelWithDebInfo | Optimised + debug info + frame pointers, for `perf record` |

```sh
cmake --preset debug           # configure (once, or after editing CMakeLists.txt)
cmake --build --preset debug   # compile
ctest --preset debug           # run tests
```

## Run

To run a tool, run the built executable followed by the path to the NASDAQ ITCH binary. Use time to time the execution. Example:

```sh
./build/debug/counter data/12302019.NASDAQ_ITCH50
time ./build/release/counter data/12302019.NASDAQ_ITCH50
```

## Formatting and linting

Code follows the [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html),
with one deliberate deviation: exceptions are used for unrecoverable input errors.

Formatting is configured in `.clang-format`:

```sh
clang-format -i src/**/*.h src/**/*.cc        # format in place
clang-format --dry-run --Werror src/**/*.h src/**/*.cc   # check only
```

Static analysis and naming rules are configured in `.clang-tidy`. It needs the
`compile_commands.json` that the build generates, so configure a preset first:

```sh
clang-tidy -p build/debug src/tools/*.cc
```

To suppress a single finding, put a justification comment and
`// NOLINTNEXTLINE(<check-name>)` on the line above it.

## Experiments

The sample `12302019.NASDAQ_ITCH50` has 268,744,780 messages.

### Timing Message Counter

| Command                           | real   | user   | sys   | ns/msg (user) |
|-----------------------------------|--------|--------|-------|---------------|
| `counter 12302019.NASDAQ_ITCH50` (run 1)                 | 10.3 s | 2.5 s  | 4.8 s | 9.3           |
| `counter 12302019.NASDAQ_ITCH50` (run 2)                 | 9.2 s  | 2.4 s  | 3.7 s | 8.9           |

### Timing all-symbols Order Book

| Command                           | real   | user   | sys   | ns/msg (user) |
|-----------------------------------|--------|--------|-------|---------------|
| `orderbook 12302019.NASDAQ_ITCH50 AAPL`              | 38.9 s | 32.7 s | 5.9 s | 121.7         |
| `orderbook 12302019.NASDAQ_ITCH50 MSFT`              | 41.1 s | 35.8 s | 5.3 s | 133.2         |

### perf stat

`perf stat -e cycles,instructions,cache-misses <tool> 12302019.NASDAQ_ITCH50 [AAPL]`

| Tool                   | cycles | instructions | IPC  | cache-misses |
|------------------------|--------|--------------|------|--------------|
| `counter`              | 8.5 B  | 11.1 B       | 1.30 | 25 M         |
| `orderbook AAPL`       | 122.5 B| 69.8 B       | 0.57 | 1.79 B       |
| difference (book only) | 114.0 B| 58.7 B       | 0.51 | 1.76 B       |
