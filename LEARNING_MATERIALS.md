# Learning Materials: Modern C++ Algebraic Data Types and Template-Based Hardware Models

This document is the self-study notes for the non-syllabus C++ topic used in
OoOobookCPP. It explains the concepts, shows where they appear in the project,
and records the design trade-offs and verification work behind the
implementation.

## 1. Why This Topic

The COMP2113 syllabus covers classes, inheritance, standard containers, file
I/O and dynamic memory at an introductory level. This project needed three
additional C++ ideas that are not part of the basic syllabus:

1. **`std::optional`** for values that may legitimately be absent, without
   inventing sentinel values such as `-1`, `0`, or a null pointer.
2. **`std::variant`** for a type-safe tagged union, used to carry one of
   several unrelated event payloads.
3. **Template-based hardware primitives** for zero-overhead, compile-time
   parameterised registers, wires and RAM arrays.

The project does not attempt to use every modern C++ feature. These three were
chosen because they solve real problems in the matching-engine interfaces and
can be explained and tested independently.

## 2. `std::optional`: A Value That May Be Absent

### 2.1 Concept

`std::optional<T>` stores either a value of type `T` or the special state
`std::nullopt`. It is a value type, not a pointer, so it does not allocate for
small `T` and does not require the caller to manage a lifetime manually.

Typical API:

```cpp
std::optional<Price_t> best = book.best_bid();

if (best.has_value()) {
    std::cout << "best bid = " << *best << '\n';
}

Price_t fallback = book.best_ask().value_or(Price_max);
```

Important operations:

| Operation | Meaning |
| --- | --- |
| `has_value()` | true when a value is stored |
| `operator bool` | same as `has_value()` |
| `*opt` | access the stored value; undefined if empty |
| `opt.value()` | access the stored value; throws `std::bad_optional_access` if empty |
| `opt.value_or(x)` | return the stored value, or `x` if empty |
| `opt.reset()` | make the optional empty |

### 2.2 Why Not a Sentinel?

Before `std::optional`, a common approach is to use `0` or `-1` to mean
"missing". That is dangerous in this project:

- price `0` is a valid price level;
- quantity `0` is a valid empty slot;
- an account can have *infinite* cash, meaning "no limit", which is different
  from "cash = 0".

`std::optional` lets the type system distinguish "absent" from "a real zero".

### 2.3 Project Use: Best Bid and Best Ask

`SideMeta` stores the current best active price as an optional, and `BookMeta`
exposes one optional per side:

```cpp
struct SideMeta {
    std::unordered_map<Price_t, PriceMeta> PriceMetaRAM;
    std::unordered_map<Price_t, uint16_t>  row_masks;
    std::unordered_map<Price_t, uint64_t>  block_masks;
    std::array<uint64_t, 4096>              super_masks;
    size_t                                  active_levels;
    std::optional<Price_t>                  best;
};

struct BookMeta {
    SideMeta sides[2];

    std::optional<Price_t> best_ask() { return sides[Side_t::Sell].best; }
    std::optional<Price_t> best_bid() { return sides[Side_t::Buy ].best; }
};
```

Why this matters:

- the empty book is represented as `std::nullopt`, not as price `0`;
- code that asks for the next active price can propagate "no price exists"
  without a special integer;
- the snapshot code can write `0` to the CSV only at the output boundary,
  where the file format requires an integer.

The BBO snapshot type itself also uses optional prices:

```cpp
struct CanonicalBookSnapshot {
    std::optional<Price_t> bid_price;
    std::optional<Price_t> ask_price;
    QtySum_t               bid_qty;
    QtySum_t               ask_qty;
};
```

### 2.4 Project Use: Optional Account Limits

The risk checker distinguishes "unlimited" from "zero balance":

```cpp
struct AccountState {
    std::optional<uint64_t> cash;            // nullopt = infinite money
    uint64_t cash_locked;
    std::optional<uint64_t> base;            // nullopt = infinite base
    uint64_t base_locked;
    std::optional<uint64_t> position_limit;  // nullopt = no upper limit
};
```

This is a natural fit: a strategy test can use infinite balances, while a
realistic user account can set finite values and receive
`InsufficientFunds` / `InsufficientBase` / `PositionLimit` rejections.

### 2.5 Project Use: Optional CSV Columns

The loader accepts several column aliases and optional columns. The lookup
returns `std::optional<std::size_t>`:

```cpp
const auto find_column = [&](std::initializer_list<const char*> names)
    -> std::optional<std::size_t> {
    for (const char* name : names) {
        const auto it = column.find(csvio::normalize(name));
        if (it != column.end()) return it->second;
    }
    return std::nullopt;
};
```

Then a missing column is handled once, without a separate boolean:

```cpp
ctx.Seq = seq_col
    ? csvio::parse_u64(field(seq_col), "seq", line_no)
    : static_cast<std::uint64_t>(row_index);
```

### 2.6 Verification

`test/test_pricemeta.cpp` checks both empty and non-empty states, including:

- an empty book returns `std::nullopt` for best bid/ask;
- `next_ask_after` / `next_bid_below` return `std::nullopt` at the limit;
- removing the last active level clears the best price;
- `value_or` fallbacks are only used at output boundaries.

`test/test_checker.cpp` tests infinite and finite accounts, including
insufficient cash/base and position-limit rejections.

### 2.7 Common Pitfalls

- Calling `value()` without checking can throw. Prefer `value_or` only when a
  real fallback is meaningful.
- `optional<T>` does not make an invalid `T` valid; a stored price must still
  be range-checked.
- Do not use `optional<bool>` when a plain `bool` expresses the state; use it
  when "unknown" is a third state.

## 3. `std::variant`: A Type-Safe Tagged Union

### 3.1 Concept

`std::variant<A, B, C>` stores exactly one value from the listed alternatives.
It is a type-safe replacement for a C `union` plus a separate tag enum.
`std::monostate` is an empty alternative used when "no payload" is needed.

Typical API:

```cpp
using Payload = std::variant<std::monostate, TakeLineResult, CancelResult>;

Payload p = TakeLineResult{};
if (std::holds_alternative<TakeLineResult>(p)) {
    const auto& r = std::get<TakeLineResult>(p);
}
```

`std::get<T>` throws `std::bad_variant_access` if the active alternative is
different. The usual pattern is to keep an explicit discriminant (such as
`UopKind`) and access the matching alternative only after checking it.

### 3.2 Project Use: Canonical Event Payload

The core emits one event record per completed uOP. Different uOP kinds carry
different result types:

```cpp
struct CanonicalEvent {
    UopKind kind;
    OrderID_t id;
    OpSeq op_seq;
    bool op_end;
    std::variant<std::monostate,
                 TakeLineResult,
                 InsertLineResult,
                 CancelResult,
                 OPIssue> payload;
    std::optional<CanonicalBookSnapshot> snapshot;
};
```

The `kind` field is the runtime tag. Access is always guarded by the matching
kind:

```cpp
if (i.kind == UopKind::TakeLine) {
    const auto result = std::get<TakeLineResult>(i.payload);
    // use result.trade_id_vec / trade_vol_vec / trade_complete_vec
} else if (i.kind == UopKind::CancelSlot) {
    const auto result = std::get<CancelResult>(i.payload);
    // use result.found / order_id / volume_removed
} else if (i.kind == UopKind::End) {
    const auto issue = std::get<OPIssue>(i.payload);
    // rejection reason, or OPIssue::Default
}
```

This code appears in `src/bookkeeping/router.hpp` and
`src/core/events.hpp`.

### 3.3 Why Not Inheritance?

An alternative design is a base class with virtual functions:

```cpp
struct EventBase { virtual ~EventBase() = default; };
struct TakeEvent : EventBase { ... };
struct CancelEvent : EventBase { ... };
```

That works, but it introduces:

- heap allocation per event (unless using a custom allocator);
- a vtable pointer per object;
- the need to manage ownership through pointers;
- indirect dispatch.

The matching pipeline is intentionally a small, fixed set of payload types.
A variant keeps events as values, avoids per-event heap allocation, and makes
the alternatives visible in the type. The trade-off is that every new payload
type requires updating the variant and any exhaustive visitor.

### 3.4 `std::visit`: A Natural Extension

The project currently uses `std::get` because the event kind is already known
at each dispatch site. For a debug printer or an event renderer, `std::visit`
is often cleaner:

```cpp
std::string describe(const CanonicalEvent& event) {
    return std::visit([](const auto& payload) -> std::string {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, TakeLineResult>) {
            return "trade consumed " + std::to_string(payload.consumed);
        } else if constexpr (std::is_same_v<T, InsertLineResult>) {
            return "insert " + std::to_string(payload.insert_qty);
        } else if constexpr (std::is_same_v<T, CancelResult>) {
            return payload.found ? "cancel ok" : "cancel not found";
        } else if constexpr (std::is_same_v<T, OPIssue>) {
            return "end/reject";
        } else {
            return "empty";
        }
    }, event.payload);
}
```

This pattern is useful for the planned visualiser's event log. If the variant
is changed, the compiler reports non-exhaustive `if constexpr` chains only if
they are written with a final `else`; a visitor can be made exhaustive by
listing every alternative explicitly.

### 3.5 Verification

`test/test_router.cpp` constructs events with different payloads and checks
that the router produces the correct trade/tick/reply records. The tests
exercise:

- a `TakeLineResult` with maker ids, volumes and a completion mask;
- an `InsertLineResult` with an address and quantity;
- a `CancelResult` with found/not-found states;
- an `OPIssue` payload on an `End` event, including `UnknownCancelTarget` and
  `InsufficientFunds`.

`test/test_uop.cpp` checks the exec/commit path that creates these payloads,
including the BBO snapshot attached to `op_end`.

## 4. Template-Based Hardware Primitives

### 4.1 Motivation

The engine models RTL-style modules: registers hold state across ticks, wires
carry combinational values within a tick, and RAM arrays are addressed by
ports. Instead of writing one class per data type, the project uses templates
parameterised by value type and, for RAM, port count and depth.

### 4.2 The Three-Phase Protocol

`src/core/phase.hpp` defines a global phase:

```cpp
inline enum Phase { Prepare, Comb, Commit } global_phase;
```

Every module follows the same protocol:

- `prepare()`: copy the current register bank to the next bank (retain
  semantics) and clear wires;
- `comb()`: read current state, write only next state/wires;
- `commit()`: publish the next bank as the new current state.

This mirrors `always_ff` / `always_comb` in SystemVerilog and makes every tick
deterministic and testable.

### 4.3 `wire<T>`

`src/core/wire.hpp` models a combinational wire that must be driven exactly
once per tick:

```cpp
template <typename T>
struct wire {
    T val;
    bool driven;

    void reset() { val = T(); driven = false; }
    void prepare() { driven = false; val = T(); }
    void commit() { assert(driven == 1); }
    void set(const T& x) { assert(driven == 0); driven = true; val = x; }
    const T& get() const { assert(driven == 1); return val; }
};
```

The assertions catch accidental multiple-driver or undriven-wire bugs during
simulation.

### 4.4 `DoubleBufferRegister<T>`

`src/core/registers.hpp` implements a register with two banks:

```cpp
template <typename T>
struct DoubleBufferRegister {
    T bank[2];
    bool phase;
    bool driven;

    void prepare() { bank[!phase] = bank[phase]; driven = false; }
    void commit()  { phase = !phase; }
    const T& get() const { return bank[phase]; }
    void set(const T& x) { driven = true; bank[!phase] = x; }
};
```

`prepare()` implements "retain if not driven", which is the behaviour of an
RTL register. `set()` writes the next bank, and `commit()` swaps banks.

### 4.5 `RAM<T, Ports, Depth>`

`src/core/RAM.hpp` models a multi-port synchronous RAM:

```cpp
template <typename T, size_t P, size_t D>
struct RAM {
    std::array<T, D> bank;
    std::array<T, P> pending_data;
    std::array<size_t, P> pending_addr;
    std::array<bool, P> pending_enable;
    std::array<bool, P> driven;

    const T& read(size_t addr) const;
    template <size_t port>
    void write(size_t addr, const T& din, bool enable);
    const T& read_through(size_t addr) const;
    void commit();
};
```

`write<port>()` stages a write; `read()` returns the old committed value;
`read_through()` sees a staged write in the same tick; `commit()` applies all
enabled ports. The `static_assert(port < P)` prevents out-of-range port
indices at compile time.

### 4.6 Why Templates?

- No virtual dispatch in the hot book path.
- `RAM<uint32_t, 1, 16>` and `RAM<uint64_t, 2, 1024>` share one implementation.
- The compiler can inline small register/wire methods.
- `static_assert` catches configuration errors early.

The trade-off is compile-time code growth and more complex error messages.
The project keeps the templates small and tests them through
`test/simpleRTLtest.cpp`.

## 5. RAII and Dynamic Containers

The engine uses `std::vector`, `std::unordered_map`, `std::queue` and
`std::string` for all variable-length storage. These containers own their
heap storage and release it in their destructors; no manual `delete` is
required. This is the RAII (Resource Acquisition Is Initialisation) model:
resource lifetime is tied to object lifetime.

The CSV output classes use RAII for file handles:

```cpp
class OutputStreamToCSV {
public:
    virtual ~OutputStreamToCSV() = default;
    OutputStreamToCSV(const OutputStreamToCSV&) = delete;
    OutputStreamToCSV& operator=(const OutputStreamToCSV&) = delete;

    virtual void reset();
    void prepare();
    void commit();
    void finish();
    void record(std::string line);
protected:
    std::ofstream out_;
    std::vector<std::string> write_buffer_;
};
```

`std::ofstream` closes the file in its destructor, and `finish()` performs an
explicit flush/close at the end of a run. Copying is deleted so two objects
cannot own the same output stream.

The planned visualiser frame cache will add an explicit smart-pointer
ownership example:

```cpp
std::unique_ptr<BookFrame[]> frames =
    std::make_unique<BookFrame[]>(capacity);
```

A ring buffer of fixed-size frames is a real use of dynamic memory: the
number of recorded frames is not known at compile time, while each frame has a
fixed layout for fast replay.

## 6. How to Read the Code

Suggested order for a new reader:

1. `src/core/types.hpp` and `src/core/addr.hpp` — data widths and address
   packing.
2. `src/core/registers.hpp`, `wire.hpp`, `RAM.hpp`, `phase.hpp` — the RTL-style
   execution model.
3. `src/core/idvol.hpp` — how the book stores orders, line totals and level
   totals.
4. `src/core/op.hpp`, `mop.hpp`, `uop.hpp` — the three decomposition levels.
5. `src/engine_top.hpp` — how the stages are composed.
6. `src/bookkeeping/router.hpp` — how canonical events become user-visible
   trades, ticks and replies.
7. `src/io/csvloader.hpp`, `csvrecorder.hpp` — external formats.
8. `test/` — each module has a focused test file.

## 7. Exercises

1. Add `std::optional` to a small function that currently returns `0` for
   "not found". What changes at the call sites?
2. Add a new `CanonicalEvent` payload type. Which files must change? Why does
   the compiler not force every `std::get` site to be updated?
3. Rewrite the router's payload dispatch with `std::visit`. What are the
   advantages and disadvantages compared with the explicit `UopKind` switch?
4. Change `RAM<T, P, D>` to support a read port that returns a staged write.
   Which tests should be added?
5. Explain why `std::optional<Price_t>` is safer than `Price_t best = 0` in a
   book where price `0` is valid.
6. Measure the size of `CanonicalEvent` with and without `std::variant`.
   What does the variant store in addition to the largest alternative?

## 8. References

- cppreference: `std::optional`
  <https://en.cppreference.com/w/cpp/utility/optional>
- cppreference: `std::variant`
  <https://en.cppreference.com/w/cpp/utility/variant>
- cppreference: `std::visit`
  <https://en.cppreference.com/w/cpp/utility/variant/visit>
- ISO C++ Core Guidelines, "Use `std::optional` to represent optional values"
- ISO C++ Core Guidelines, "Use `std::variant` for type-safe unions"
- Project ISA reference: [`docs/ISA.md`](docs/ISA.md)

## 9. AI-Assisted Learning Notes

The initial study notes, examples and explanations were drafted with AI
assistance and then checked against the actual source and tests. The
verification process was:

1. compile the snippets or equivalent test cases with
   `g++ -std=c++20 -pedantic-errors`;
2. compare each claim with the current declarations in `src/`;
3. run the relevant doctest cases (`test_pricemeta`, `test_router`,
   `test_uop`, `simpleRTLtest`);
4. remove examples that described features not actually present in the
   current implementation.

This reflection is expanded in `AI_USAGE.md`.
