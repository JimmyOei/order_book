#!/usr/bin/env python3
"""Independent reference order book for NASDAQ TotalView-ITCH 5.0.

Rebuilds every stock's book from a raw ITCH file using plain dicts, decoding
the messages straight from the spec and prints the top levels of every stock at fixed times of day.

The output format matches `booksnapshot`, so the two can be compared with diff:

    python3 scripts/reference_book.py data/12302019.NASDAQ_ITCH50 > ref.txt
    build/release/booksnapshot data/12302019.NASDAQ_ITCH50 > cpp.txt
    diff ref.txt cpp.txt

Line format, one per level, best level first (rank 1):

    <HH:MM:SS or END> <stock locate> <B|S> <rank> <price> <shares>

A snapshot labelled T is taken just before the first order message with
timestamp >= T.

Slow on purpose, but serves as a reference to compare C++ code with
"""

import mmap
import struct
import sys

LEVELS = 5

# Same times as booksnapshot (seconds since midnight, New York time).
SNAPSHOT_TIMES = [h * 3600 for h in range(4, 21)] + [9 * 3600 + 1800]
SNAPSHOT_TIMES = sorted(set(SNAPSHOT_TIMES))

# Message type -> (body length) for every ITCH 5.0 type, used to validate.
LENGTHS = {
    b"S"[0]: 12, b"R"[0]: 39, b"H"[0]: 25, b"Y"[0]: 20, b"L"[0]: 26,
    b"V"[0]: 35, b"W"[0]: 12, b"K"[0]: 28, b"J"[0]: 35, b"h"[0]: 21,
    b"A"[0]: 36, b"F"[0]: 40, b"E"[0]: 31, b"C"[0]: 36, b"X"[0]: 23,
    b"D"[0]: 19, b"U"[0]: 35, b"P"[0]: 44, b"Q"[0]: 40, b"B"[0]: 19,
    b"I"[0]: 50, b"N"[0]: 20,
}

U16 = struct.Struct(">H")
U32 = struct.Struct(">I")
U64 = struct.Struct(">Q")


def ts48(m, off):
    """48-bit big-endian timestamp at body offset 5 (body starts at off)."""
    hi, lo = struct.unpack_from(">HI", m, off + 5)
    return (hi << 32) | lo


def fmt_time(seconds):
    return f"{seconds // 3600:02d}:{seconds // 60 % 60:02d}:{seconds % 60:02d}"


def print_snapshot(label, books, out):
    for locate in sorted(books):
        bids, asks = books[locate]
        for side, levels, best_first in (("B", bids, True), ("S", asks, False)):
            prices = sorted((p for p, s in levels.items() if s), reverse=best_first)
            for rank, price in enumerate(prices[:LEVELS], start=1):
                out.write(f"{label} {locate} {side} {rank} {price} {levels[price]}\n")


def main():
    if len(sys.argv) < 2:
        sys.exit("usage: reference_book.py <raw ITCH 5.0 file>")

    # ref -> [locate, is_buy, price, shares]
    orders = {}
    # locate -> (bids {price: shares}, asks {price: shares})
    books = {}
    out = sys.stdout
    next_snap = 0
    nanos_per_second = 1_000_000_000

    def book_side(locate, is_buy):
        book = books.get(locate)
        if book is None:
            book = books[locate] = ({}, {})
        return book[0] if is_buy else book[1]

    def add(ref, locate, is_buy, price, shares):
        if ref in orders:
            raise ValueError(f"duplicate order ref {ref}")
        orders[ref] = [locate, is_buy, price, shares]
        levels = book_side(locate, is_buy)
        levels[price] = levels.get(price, 0) + shares

    def remove(ref, locate, shares):
        """Removes shares (None = all) from an order and its level."""
        order = orders[ref]
        if order[0] != locate:
            raise ValueError(f"ref {ref}: locate {locate} != stored {order[0]}")
        if shares is None:
            shares = order[3]
        if shares > order[3]:
            raise ValueError(f"ref {ref}: removing {shares} > {order[3]} shares")
        order[3] -= shares
        levels = book_side(locate, order[1])
        levels[order[2]] -= shares
        if levels[order[2]] == 0:
            del levels[order[2]]
        if order[3] == 0:
            del orders[ref]
        return order

    with open(sys.argv[1], "rb") as f:
        m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        size = len(m)
        off = 0
        while off < size:
            if off + 2 > size:
                raise ValueError("truncated length prefix")
            length = U16.unpack_from(m, off)[0]
            off += 2
            if off + length > size:
                raise ValueError("truncated message")
            mtype = m[off]
            if LENGTHS.get(mtype) != length:
                raise ValueError(f"bad length {length} for type {chr(mtype)}")

            if mtype in b"AFECXDU":
                ts = ts48(m, off)
                while (next_snap < len(SNAPSHOT_TIMES)
                       and ts >= SNAPSHOT_TIMES[next_snap] * nanos_per_second):
                    print_snapshot(fmt_time(SNAPSHOT_TIMES[next_snap]), books, out)
                    next_snap += 1

                locate = U16.unpack_from(m, off + 1)[0]
                if mtype == 0x41 or mtype == 0x46:  # A, F
                    ref = U64.unpack_from(m, off + 11)[0]
                    side = m[off + 19]
                    if side not in b"BS":
                        raise ValueError(f"bad side {side}")
                    shares = U32.unpack_from(m, off + 20)[0]
                    price = U32.unpack_from(m, off + 32)[0]
                    add(ref, locate, side == 0x42, price, shares)
                elif mtype == 0x45 or mtype == 0x43 or mtype == 0x58:  # E, C, X
                    ref = U64.unpack_from(m, off + 11)[0]
                    shares = U32.unpack_from(m, off + 19)[0]
                    remove(ref, locate, shares)
                elif mtype == 0x44:  # D
                    ref = U64.unpack_from(m, off + 11)[0]
                    remove(ref, locate, None)
                else:  # U: new order keeps the old order's side and stock
                    old_ref = U64.unpack_from(m, off + 11)[0]
                    new_ref = U64.unpack_from(m, off + 19)[0]
                    shares = U32.unpack_from(m, off + 27)[0]
                    price = U32.unpack_from(m, off + 31)[0]
                    old = remove(old_ref, locate, None)
                    add(new_ref, locate, old[1], price, shares)

            off += length

    print_snapshot("END", books, out)


if __name__ == "__main__":
    main()
