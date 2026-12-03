# OoOobookCPP

A deterministic limit order book matching engine written in C++20, modelled
after an out-of-order CPU pipeline.

The engine decomposes every inbound order into progressively smaller internal
operations:

```text
OP (one client order) -> mOP (one price-level action) -> uOP (one 16-slot line action)
```

This design keeps the matching work predictable and cache-friendly, and it maps
naturally to an FPGA/SystemVerilog pipeline. The repository is a manual C++
port and redesign of an earlier Rust prototype; the Rust tree is not part of
this submission.


## 1. Application Overview

OoOobookCPP is a complete batch matcher: it loads an order stream from a CSV
file, matches orders against a persistent limit order book, and writes two
output streams:

- `trades.csv`: every execution, including taker/maker identities, price and
  quantity.
- `ticks.csv`: one market summary row per input operation, including a
  multi-level book snapshot, last trade and cumulative trade counters.

The core supports:

- GTC limit orders with price-time FIFO priority;
- market orders (sweep the opposite side, discard any unfilled remainder);
- cancel operations resolved through `(account_id, client_order_id)`;
- multi-level book snapshots and per-operation market ticks;
- a tested pre-trade checker module (cash, base position, position limit,
  duplicate id); integration into the interactive CLI is planned;
- deterministic tests and CSV-driven regression runs.

An interactive terminal visualiser is planned for the demonstration build: live
order flow, an N-level order book ladder, a trade tape, playback of recorded
book frames, and an optional user account for manual trading. The current
submission path is the batch CLI described below.

## 2. Quick Start

### Requirements

- Linux (tested on Fedora; the target environment is the CS Academy Ubuntu
  server)
- `g++` with C++20 support
- GNU `make`
- Python 3 (only for the AgentVenue order converter)
- `libs/doctest` and `libs/FTXUI` git submodules (initialise with
  `git submodule update --init --recursive`)

### Build

```bash
make
```

This builds the test runner, `build/csvmain`, the FTXUI replay visualiser
`build/viz`, and the live simulator `build/live`.

```bash
make test       # build and run the doctest suite
make core       # build only build/csvmain
make viz        # build only the replay visualiser
make live       # build only the live simulator (FTXUI + Checker)
make clean
```

### Run a batch match

```bash
./build/csvmain orders.csv trades.csv ticks.csv
```

The three arguments are input orders, output trades and output ticks. If they
are omitted, the program uses `build/orders.csv`, `build/trades.csv` and
`build/ticks.csv`.

The final CS Academy build uses:

```bash
g++ -std=c++20 -pedantic-errors -I. -Isrc -Ilibs -Ilibs/doctest src/cli/CSVmain.cpp -o main
```

### Replay visualiser

`build/viz` reads an existing `ticks.csv` and `trades.csv` and opens a
replay-only FTXUI dashboard:

```bash
./build/viz --ticks tmp/ticks_v0.csv --trades tmp/trades_v0.csv --tps 1000
```

If the arguments are omitted, it uses `build/ticks.csv` and
`build/trades.csv`, falling back to the AgentVenue `tmp/ticks_v0.csv` /
`tmp/trades_v0.csv` pair, then the older `cpp_*` files. The replay
clock is driven by the trade stream: one frame per trade, mapped to the last
tick with `seq <= trade.seq`. The top-left panel renders OHLC candles from
tick mids (green = up, red = down) with a small left-side price axis. The depth panel uses a central axis: ask
bars grow left above it, bid bars grow right below it; quantity removals leave
a short yellow ghost segment.

Controls: `SPACE` play/pause, `r` rewind one trade, `R` rewind ten trades,
`q`/`Escape` quit. The bottom-right panel also provides clickable rewind,
play/pause, and a logarithmic TPS slider: one notch doubles (or halves) the
effective TPS, up to 1,048,576. The bottom-left user-order panel is
intentionally read-only in replay mode.

### Live simulator

The live simulator feeds a converted AgentVenue venue-0 order log into an
in-process matcher, while the user submits manual orders through the Checker.
All agent accounts are registered with unlimited cash/base; only the user
account has finite cash, base, and position-limit checks.

Convert an AgentVenue log first:

```bash
python3 tools/agent_orders_to_core.py tmp/agent_orders.csv \
    build/orders_v0.csv --venue 0
```

Then launch the live UI:

```bash
make live
./build/live --orders build/orders_v0.csv --tps 1000 \
    --user-id 9000000 --cash 1000000 --base 100 --limit 200
```

The bottom-left panel shows the user's cash, locked balances, base position,
position limit, open orders, last fill and pre-trade rejection messages. It also
contains the order-entry form (side, type, price, qty, submit) and a cancel
field. The bottom-right panel controls the logarithmic agent-order feed speed
(one notch doubles the TPS, up to 1,048,576) and play/pause/step; live mode has
no rewind. `--market-cap` (default `20000`)
sets the sweep cap used for the user's market buys so the finite-cash Checker
does not reserve `Price_max * qty`. By default the whole order stream is fed;
`--max-orders N` is available for a shorter demo. Press `q` or `Escape` to
quit.

## 3. CSV Formats

### Input: `orders.csv`

```csv
seq,op,order_id,user_id,contract_id,side,price,qty,order_type
1,N,1,1001,1,buy,10000,7,limit
2,N,2,1002,1,sell,10002,5,limit
3,C,1,1001,1,,,,
```

Supported aliases and defaults are implemented in
`src/io/csvloader.hpp`:

- `op`: `N`/`new`/`add`/`insert`/`0`, `C`/`cancel`/`delete`/`remove`/`1`;
- `order_id`: `order_id`, `client_order_id`, `cl_ord_id`, `id`;
- `user_id`: `user_id`, `account_id`, `account`, `uid`;
- `contract_id`: `contract_id`, `contract`, `instrument_id`, `symbol_id`, `symbol`;
- `side`: `buy`/`bid`/`b`/`1`, `sell`/`ask`/`s`/`2`/`-1`;
- `qty`: `qty`, `quantity`, `size`, `amount`;
- `order_type`: `limit` (default), `market`/`m`/`2`.

Missing optional columns fall back to the old Rust defaults: `seq` is the data
row number, `user_id` is `0`, `order_id` is the data row number, `contract_id`
is `1`, and `order_type` is `limit`.

Market buys use an internal limit of `Price_max`; market sells use `0`. Any
unfilled market remainder is reported as `discarded_qty` and is not inserted
into the book. Malformed rows, unknown operations, invalid sides and values
that do not fit the 28-bit price / 32-bit quantity fields are rejected at load
time with a file line number.

### Output: `trades.csv`

```csv
seq,trade_idx,taker_order_id,maker_order_id,taker_side,price,qty
2,1,2,1,S,9982,1700
```

The trade price is the resting (maker) order price.

### Output: `ticks.csv`

```csv
seq,bid5,bid_qty5,bid4,bid_qty4,bid3,bid_qty3,bid2,bid_qty2,bid1,bid_qty1,ask1,ask_qty1,ask2,ask_qty2,ask3,ask_qty3,ask4,ask_qty4,ask5,ask_qty5,last_price,last_qty,trade_count,volume
1,0,0,0,0,0,0,0,0,9982,1700,0,0,0,0,0,0,0,0,0,0,0,0,0
```

Bid levels are emitted from the deepest level down to the best bid, then ask
levels from the best ask upward. A zero price means that level is empty.
`trade_count` and `volume` are cumulative across the run.

## 4. Architecture

```text
orders.csv
    |
    v
InstructionsFromCSV
    |
    v
engine_top
  OPQueue  -- decode -->  MopQueue  -- decode -->  UopQueue
     |                       |                        |
     |                       |                        +--> TakeLine / InsertSlot / CancelSlot
     |                       |                                 |
     v                       v                                 v
  resting_index          mOP stream                     IdVolMap
  IDallocator                                          (RAM + sums + meta)
                                                              |
                                                              v
                                                        router
                                                       /    |    \
                                                trades  ticks  replies
                                                       |
                                                       v
                                          TradeStreamToCSV / TickStreamToCSV
```

The current C++ source is a single-tick functional substitution of the target
multi-cycle pipeline described in `docs/ISA.md`. It keeps the same address
layout, OP/mOP/uOP decomposition, line-sum/level-sum caches, and event
interfaces, while executing the wave in one deterministic tick. `docs/ISA.md`
is the reference for the longer-term vector/OoO schedule.

### Module map

| Area | Files | Responsibility |
| --- | --- | --- |
| Types and addressing | `src/core/types.hpp`, `src/core/addr.hpp` | fixed-width ids, 64-bit canonical address, id-vol/line-sum/level-sum indexing |
| Hardware primitives | `src/core/registers.hpp`, `src/core/wire.hpp`, `src/core/RAM.hpp`, `src/core/phase.hpp` | three-phase `prepare/comb/commit` model, double-buffered registers, multi-port RAM, wires |
| Book metadata | `src/core/pricemeta.hpp`, `src/core/sumcache.hpp` | active-price summaries, best bid/ask, line-sum and level-sum maps |
| Order book | `src/core/idvol.hpp` | sparse id-vol RAM, line totals, level totals, tail positions, multi-level snapshots |
| Instruction model | `src/core/instructions.hpp`, `src/core/events.hpp` | OP/mOP/uOP records, result bundles, tagged event payloads |
| Pipeline | `src/core/op.hpp`, `src/core/mop.hpp`, `src/core/uop.hpp` | OP decode, mOP decode, uOP execution and canonical mutation |
| Composition | `src/core/top.hpp`, `src/engine_top.hpp` | pipeline-only top and full top with id allocation/router |
| Bookkeeping | `src/bookkeeping/IDallocator.hpp`, `src/bookkeeping/router.hpp`, `src/bookkeeping/checker.hpp` | external/internal id mapping, event routing, and a tested pre-trade checker module |
| File I/O | `src/io/csvloader.hpp`, `src/io/csvrecorder.hpp` | orders parser and buffered trade/tick writers |
| CLI | `src/cli/CSVmain.cpp` | master `main`, tick handshake and output lifecycle |
| Tests | `test/` | 181 doctest cases covering all modules |
| ISA reference | `docs/ISA.md` | address layout and target instruction semantics |

## 5. Mandatory Requirement Mapping

| Requirement | Implementation |
| --- | --- |
| Non-syllabus C++ topic | `std::optional` and `std::variant` are used throughout the public interfaces; template-based hardware primitives (`wire<T>`, `DoubleBufferRegister<T>`, `RAM<T,P,D>`) model RTL registers/RAM. See `LEARNING_MATERIALS.md`. |
| Structured data organisation | `std::array` for fixed-width cache lines and ROB slots; `std::unordered_map` for sparse id-vol lines, line sums, level sums and price metadata; `std::queue` for mOP/uOP waves; `std::map` for external-to-internal id mapping. |
| Dynamic memory management | Dynamic storage is owned through RAII containers (`std::vector`, `std::unordered_map`, `std::queue`, `std::string`), so allocation and release are automatic. The planned visualiser frame cache will make this explicit with `std::unique_ptr<BookFrame[]>`. |
| File I/O and persistence | `InstructionsFromCSV` loads orders with `std::ifstream`; `TradeStreamToCSV` and `TickStreamToCSV` write buffered output with `std::ofstream` and flush on `finish()`. |
| Multi-file architecture | The code is split into logical modules under `src/core`, `src/bookkeeping`, `src/io` and `src/cli`, with `src/cli/CSVmain.cpp` as the master translation unit. |
| Modular functions and modes | The pipeline is split into independent `reset/prepare/commit/comb` modules. The batch CLI supports a configurable input/output path triple; an interactive visualiser with batch/replay/live modes is planned. |
| Testability | All input is CSV-driven; the matching core has no random behaviour. Tests use fixed seeds for randomised data-structure checks and cover malformed input, boundary values, BBO, trades, cancels and persistent output. |

## 6. Chosen Non-Syllabus Topic

The primary self-learned topic is **modern C++ algebraic data types and
type-safe error handling**:

- `std::optional` replaces sentinel values for missing prices, optional
  account limits, missing CSV columns and failed id lookups.
- `std::variant` with `std::monostate` represents an event payload that can be
  one of several unrelated result types without an unsafe C union or a large
  class hierarchy.
- Template-based hardware primitives demonstrate compile-time configuration
  and zero-overhead abstraction.

`LEARNING_MATERIALS.md` contains the concept notes, project snippets, design
trade-offs and exercises for this topic.

## 7. Testing

```bash
make test
```

Current result:

```text
[doctest] test cases:   181 |   181 passed | 0 failed | 0 skipped
[doctest] assertions: 78480 | 78480 passed | 0 failed
[doctest] Status: SUCCESS!
```

Coverage areas include:

- address pack/unpack and cache indexing;
- id-vol RAM, line sums, level sums, tails and active-price summaries;
- multi-level snapshots and FIFO take semantics;
- OP/mOP/uOP decoding and event ordering;
- CSV loading with aliases, defaults and malformed input;
- CSV output formatting and stream lifecycle errors;
- id allocation, cancel resolution, router replies and checker accounting;
- randomised reference-model comparisons with fixed seeds.

`libs/doctest/doctest.h` is the only third-party library used by the test
target (doctest 2.4.11, MIT, header-only). The matching runtime itself has no
external dependencies.

## 8. Development Roadmap

The following items are part of the final demonstration build and are not yet
implemented in this initial documentation snapshot:

- interactive FTXUI terminal dashboard with an N-level order book ladder;
- frame recorder/replay (`book_frames.csv`) for pause/rewind/playback;
- optional user account with manual orders through the existing `Checker`;
- split of non-template implementations into `.cpp` translation units;
- final CS Academy Makefile (`-std=c++20 -pedantic-errors`, `build/main`).

## 9. Documents

- [Instruction and address specification](docs/ISA.md)
- [Self-learned topic notes](LEARNING_MATERIALS.md)
- Testing report: `TESTING_REPORT.md` (to be added)
- AI usage log: `AI_USAGE.md` (to be added)

## 10. Video Demonstration

Video link: `[TODO: add the online video URL before Moodle submission]`

The final video will show:

1. a clean build and the batch CSV run;
2. the interactive order book and trade tape;
3. a limit order resting, a crossing trade, a cancel and a market sweep;
4. playback of recorded book frames and save/load persistence;
5. the non-syllabus C++ features in the source.

## 11. Provenance

This repository is a C++ migration of an earlier Rust matching-engine
prototype by the same author. The Rust version established the pipeline and
address-layout ideas; the C++ version rewrites the core modules by hand and
adds a new doctest suite. The legacy Rust tree is not part of this submission.
