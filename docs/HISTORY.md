# Historical Nasdaq ITCH replay

`hft_history` reads one Nasdaq TotalView-ITCH 5.0 session in BinaryFILE
framing. Each record consists of a two-byte big-endian length and that
many message bytes. A gzip stream is detected by its magic bytes when
zlib was available at configuration time. The raw reader works without
zlib. The input must be a stable file that can be opened twice.

The [Nasdaq historical archive](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/)
contains example sessions. Use the [ITCH specification](https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf)
for price units and message definitions.

```sh
./build/hft_history --input session.itch --limit 1000000
./build/hft_history --input session.itch.gz --symbol AAPL --symbol MSFT --depth 10
./build/hft_history --input session.itch --capacity 32768 > session.json
```

## Input and subscriptions

Start at the beginning of a session. Stock Directory records (`R`) bind
tickers to the session's locate codes. The default subscribes to all
instruments. Repeat `--symbol` for an exact, case-sensitive selection.
Unknown requested tickers, conflicting mappings and Adds that disagree
with the directory fail the run. A ticker listed in the directory with
no book mutations has no entry in the output book array.

`--limit N` stops after at most N raw records, including directory,
informational and filtered messages. A prefix run does not certify
the remainder of the file or the gzip trailer. An archive record number
is a one-based file ordinal. The file has no packet boundaries, A/B
markers or transport sequence numbers.

The reader checks framing and passes messages through the existing
ITCH parser. The selected books apply A, F, E, C, X, D and U. The reader
validates market status and directory mappings for all instruments.
Filtered order messages undergo wire checks only. A malformed message or invalid
selected transition stops replay with exit status 2. Report output
begins only after the consistency checks below succeed.

## Resource planning and replay

1. A sizing pass grows each active book geometrically, recording its
   maximum live order count and verification digests. `--capacity N`
   sets a per-instrument ceiling, from 1 through 999999. The default
   is 999999. The reader buffers one MiB of uncompressed data at a time.
2. Each selected book is reconstructed empty with its own observed peak
   capacity. A second pass runs unpaced on one thread. All order pools
   and ID tables have fixed capacity during this pass.
3. Replay checks the record count, directory, final market state, update counts, individual
   peaks, BBO stream digests and final FIFO digests against the sizing
   pass. Both passes share the same implementation. An independent
   reference can compare the emitted states and digests separately.

Sizing uses information from the requested file prefix. To provision a
live book, allow additional capacity for other sessions and market regimes.

## Interpreting the JSON report

| Field | Meaning |
|---|---|
| `messages` | All input records scanned in one pass, including skipped records |
| `updates` | Applied book mutations over selected instruments |
| `directory_symbols` | Unique tickers in the scanned directory |
| `order_slots` | Sum of per-instrument peak capacities, which can occur at different times |
| `peak_rss_kib` | Process peak resident KiB through replay verification, including sizing |
| `elapsed_ns` | Steady-clock interval for the second scan |
| `messages_per_second` | All scanned records divided by the second scan duration in seconds |
| `books` | Active instruments sorted by locate, including books that finished empty |
| `inactive_markets` | Selected instruments with status updates but no orders during the scan |

The interval covers file reads, decompression when needed, framing,
directory verification, parsing, routing, book mutation and the per-update
stream digest. Opening the file, sizing, preallocating books, exporting
the final FIFO, checking the result and writing JSON fall outside this
interval. File pages may already be cached from sizing. Compare runs on
the same session, prefix, compression format, subscription set and host.
Report the update count alongside the record rate. Network latency,
physical FPGA timing and per-event latency distributions require
separate experiments.

Each book reports `symbol`, `locate`, `updates`, `peak` live orders,
final `orders`, and aggregate `bid` and `ask` objects with integer
`price` and `quantity`. Empty sides are JSON null.

Both arrays retain the latest Stock Trading Action (`H`) as
`trading_state` and `reason`, and the latest Operational Halt (`h`)
per market in `operational` (`Q`, `B`, `X`). Missing fields are null.
These messages never change the book or contribute to `updates`.

Use `--depth 10` to add `bids` and `asks` to each final book, best
price first. Each row contains `price`, aggregate remaining `quantity`
and the number of live `orders` at that price. Empty sides are empty
arrays. Depth is read after the timed scan.

## Reading market depth from C++

`hft::OrderBook::top10()` and `hft::FeedBook::top10()` return a
`hft::BookDepth` value. Call on the book's owner thread between updates.
The result is independent of future mutations.

```cpp
const auto depth = book.top10();
for (std::size_t i = 0; i < depth.bid_count; ++i) {
    const auto& bid = depth.bids[i];
    consume(bid.price, bid.qty, bid.orders);
}
```

Use `ask_count` and `asks` for the other side. Each side holds up to
ten rows, with a 32-bit price and order count and a 64-bit quantity.
The reader visits occupied ticks in price order and stops at the tenth
level on each side. It allocates no heap storage. Counting orders walks
only the selected queues, so the cost depends on the number of orders
at those prices. For price and aggregate quantity alone, use
`best_bid()` and `best_ask()`.

## Comparing independent replays

For independent checks, initialise each per-instrument digest with
14695981039346656037. For each unsigned word x apply
`h = ((h XOR x) * 1099511628211) mod 2^64`. Each word is mixed once.
Results are 16-digit hexadecimal strings.

* `stream_checksum` folds the original record ordinal followed by
  bid and ask after every applied mutation, including unchanged quotes.
  Each side contributes presence (0 or 1), price and quantity. An
  empty side contributes three zeroes.
* `fifo_checksum` visits final orders by increasing price, bids first
  at equal prices, then FIFO within a side. Each order contributes ID,
  price, remaining quantity, buy flag, attribution flag and the MPID
  packed as a big-endian unsigned word. The flags are zero or one.
