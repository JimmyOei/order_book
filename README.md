# Order Book

A C++20 program that parses a full trading day of raw NASDAQ TotalView-ITCH 5.0 data (8.3 GB, 268M messages) and rebuilds the limit order book for all ~8,000 symbols.

**Performance:** four optimisation rounds took the book from
98.6 to 49.6 ns per message (2× faster): identity hashing in the order table, exponential search in the price levels, and prefetching of order
lookups. See [Experiments](#experiments).

**Correctness:** checked for every symbol if the top 5 levels at 17 times of day are identical to an independent Python reference implementation. Also, Runtime audits check that the book is never crossed while trading and that the order table and price levels always agree.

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

### Benchmark

`bench/book_bench.cc` loads a slice of the file into memory, then times these layers separately:

- **Message only**: split the stream into messages (no decoding)
- **Parsing**: + decode every order message
- **Order book**: + update the order table and price levels

```sh
cmake --build --preset release --target book_bench
./build/release/book_bench data/12302019.NASDAQ_ITCH50 [runs=10] [bytes=2147483648]
```
Slice: first 2 GiB = 69,406,748 messages, 04:00 to
10:29. 10 runs each.

#### Baseline (git 9bcbd30c3f6f46aeb2e8bacf1e2dd1deede90e9a)
| Row          | median ns/msg | min    | max     | spread |
|--------------|---------------|--------|---------|--------|
| Message only | 2.80          | 2.78   | 2.93    | 5.7 %  |
| Parsing      | 9.84          | 9.79   | 10.17   | 3.9 %  |
| Order book   | 98.59         | 96.36  | 105.61  | 9.6 %  |

#### Optimisation 1: identity hash in the order table

Fibonacci hashing scattered new orders over the whole table. But refs arrive in 4 streams that each increase sequentially, so hashing with
`hash = ref & mask` puts each stream's new orders in nearby slots.

| Row        | median ns/msg | min   | max   | spread |
|------------|---------------|-------|-------|--------|
| Order book | 74.77         | 73.87 | 76.55 | 3.6 %  |

24% faster than the baseline (98.59).

#### Optimisation 2: + exponential search in price levels

Found that finding index of price level or index to insert price level at is mostly at the end, but the cases where it is deep take lots of compute time. So, changed the search to exponential search to make deeper searches cheaper, while maintaining performance for shallower searches.

| Row        | median ns/msg | min   | max   | spread |
|------------|---------------|-------|-------|--------|
| Order book | 67.80         | 66.48 | 73.92 | 11.20 %|

31% faster than the baseline (98.59).

#### Optimisation 3: + prefetching order messages

In the buffer that is parsed we can prefetch next Kth message's slot in the order book to reduce the load time from memory to the CPU cache.

| Row               | median ns/msg | min   | max   | spread   |
|-------------------|---------------|-------|-------|----------|
| Order book (K=2)  | 60.81         | 59.11 | 61.88 | 4.67 %   |
| Order book (K=4)  | 54.58         | 54.03 | 57.73 | 6.85 %   |
| Order book (K=8)  | 56.47         | 52.71 | 58.49 | 10.97 %  |
| Order book (K=16) | 56.50         | 53.91 | 64.68 | 19.80 %  |

45% faster than the baseline (98.59).

#### Optimisation 4: + prefetching Add order messages

We assumed that inserts (add order messages) came sequential, but also noticed that it came sequential in 4 interleaved streams. Prefetching these messages as well might add a performance gain since they come in different streams.

| Row               | median ns/msg | min   | max   | spread   |
|-------------------|---------------|-------|-------|----------|
| Order book (K=4)  | 49.61         | 46.77 | 50.38 | 7.72 %   |

50% faster than the baseline (98.59).

### perf stat (full day, whole program)

`perf stat -e cycles,instructions,cache-misses <tool> 12302019.NASDAQ_ITCH50 [AAPL]`

| Tool                   | cycles | instructions | IPC  | cache-misses |
|------------------------|--------|--------------|------|--------------|
| `counter`              | 8.5 B  | 11.1 B       | 1.30 | 25 M         |
| `orderbook AAPL`       | 122.5 B| 69.8 B       | 0.57 | 1.79 B       |
| difference (book only) | 114.0 B| 58.7 B       | 0.51 | 1.76 B       |

#### perf stat on optimizations
| Tool                        | cycles        | instructions  | IPC         | cache-misses  |
|-----------------------------|---------------|---------------|-------------|---------------|
| baseline `orderbook AAPL`   | 122.5 B       | 69.8 B        | 0.57        | 1.79 B        |
| opt. 1 (identity hash)      | 94.3 B (-23%) | 68.9 B (-1%)  | 0.73 (+28%) | 1.45 B (-19%) |
| opt. 2 (exponential search) | 89.9 B (-27%) | 62.6 B (-10%) | 0.70 (+23%) | 1.52 B (-15%) |
| opt. 3 (prefetch, K=4)      | 79.7 B (-35%) | 68.6 B (-2%)  | 0.86 (+51%) | 1.46 B (-18%) |
| opt. 4 (+ prefetch A/F)     | 66.0 B (-46%) | 69.8 B (0%)   | 1.06 (+86%) | 1.47 B (-18%) | 