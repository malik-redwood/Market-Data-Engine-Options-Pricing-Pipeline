# Eurex OESX Options Pricer → kdb+

A C++23 pipeline that pulls **EURO STOXX 50 index option (OESX)** trades from [Databento](https://databento.com), prices each contract with **Black-Scholes** and **Monte Carlo**, backs out **implied volatility**, computes the **Greeks**, and streams the results straight into **kdb+** over IPC.

```
Databento (XEUR.EOBI)                    C++ pricing engine                      kdb+ (port 5001)
┌───────────────────────┐   ┌─────────────────────────────────────────┐   ┌──────────────────┐
│ FESX.v.0  (OHLCV-1s)  │──▶│ Underlying price S0                     │   │                  │
│ OESX.OPT  (Trades)    │──▶│ Parse symbol → strike / expiry / C|P    │   │  quotes table    │
└───────────────────────┘   │ Time to maturity T                      │──▶│  greeks table    │
                            │ Implied vol (Newton-Raphson)            │   │                  │
                            │ BS price · MC price · Δ Γ ν Θ           │   └──────────────────┘
                            └─────────────────────────────────────────┘
```

## Features

- **Market data from Databento.** Uses the Eurex EOBI feed (`XEUR.EOBI`): the front-month continuous futures `FESX.v.0` as the underlying price and every child instrument of `OESX.OPT` for option trades.
- **Implied volatility.** Newton-Raphson solver, seeded at 20%, up to 100 iterations, tolerance 1e-5.
- **Two pricing models:**
  - closed-form Black-Scholes for European calls and puts
  - Monte Carlo with 100,000 GBM paths per contract, using Marsaglia polar (Box-Muller) normals from a thread-local `mt19937`
- **Analytical Greeks.** Delta, gamma, vega (per 1 vol point) and theta (per calendar day).
- **kdb+ streaming.** Rows go in through the native `k.h` C API, one `insert` per table per trade, and q errors are checked.

## Requirements

| Dependency | Notes |
|---|---|
| C++23 compiler | Needs `<print>` / `std::println` (GCC 14+, Clang 18+ with libc++, or MSVC 19.37+) |
| [databento-cpp](https://github.com/databento/databento-cpp) | Historical client, DBN decoding, symbol maps |
| kdb+ / q | A running q process with IPC enabled |
| KX C API | `k.h` and the matching `c.o` / `c.so` for your platform from [KxSystems/kdb](https://github.com/KxSystems/kdb) |
| Databento API key | Must have access to the `XEUR.EOBI` dataset |

## Project layout

```
.
├── CMakeLists.txt
├── main.cpp          # the pricer (this repository's source)
└── kx/
    ├── k.h           # KX C API header
    └── c.o           # KX C API object (platform-specific, e.g. l64/c.o)
```

## Building

Example `CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.24)
project(oesx_pricer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(
  databento
  GIT_REPOSITORY https://github.com/databento/databento-cpp
  GIT_TAG        HEAD
)
FetchContent_MakeAvailable(databento)

add_executable(oesx_pricer main.cpp ${CMAKE_SOURCE_DIR}/kx/c.o)
target_include_directories(oesx_pricer PRIVATE ${CMAKE_SOURCE_DIR}/kx)
target_link_libraries(oesx_pricer PRIVATE databento::databento pthread)
```

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

> Pin `GIT_TAG` to a released databento-cpp version for reproducible builds.

## Setup

### 1. Start kdb+ and create the tables

```bash
q -p 5001
```

```q
quotes:([] time:`timestamp$(); optType:`symbol$(); strike:`float$(); expDate:`date$();
           t:`float$(); implVol:`float$(); mktPx:`float$(); bsPx:`float$(); mcPx:`float$())

greeks:([] time:`timestamp$(); optType:`symbol$(); strike:`float$();
           delta:`float$(); gamma:`float$(); vega:`float$(); theta:`float$())
```

The column order and types have to match the rows built in `main()`, or the `insert` will fail with a `'type` or `'length` error.

### 2. Set your Databento API key

Replace the placeholder in `main()`:

```cpp
auto client = Historical::Builder()
    .SetKey("[DATABENTO_API_KEY]")
    .Build();
```

Don't commit your real key. Read it from an environment variable instead, for example with `.SetKeyFromEnv()`, which reads `DATABENTO_API_KEY`.

### 3. Run

```bash
./build/oesx_pricer
```

Sample output:

```
Successfully connected to kdb+ on port 5001!

Fetching underlying EURO STOXX 50 spot price (FESX continuous futures) from Databento...
Live Underlying Spot (S0) fetched: €XXXX.XX

Processing Eurex Trades and streaming directly into kdb+...

Pushed trade #1 (Strike: XXXX C) to kdb+
...
Stream completed. Data is now queryable inside kdb+!
```

## Querying the results

```q
/ model vs. market pricing error
select optType, strike, expDate, implVol, mktPx, bsPx, mcPx,
       mcErr:mcPx-bsPx from quotes

/ volatility smile by expiry
select avg implVol by expDate, strike from quotes

/ net Greeks by option type
select sum delta, sum gamma, sum vega, sum theta by optType from greeks
```

## Configuration

These are hard-coded in `main()`:

| Parameter | Default | Description |
|---|---|---|
| `start_time` / `end_time` | `2026-06-01T09:00Z` → `09:10Z` | Historical window requested from Databento |
| `r` | `0.03` | Risk-free rate (continuously compounded) |
| `num_sims` | `100'000` | Monte Carlo paths per contract |
| trade limit | `15` | The loop stops after 15 priced trades |
| kdb+ host / port | `localhost:5001` | IPC target |
| Fallback S0 | `5950.00` | Used if there's no FESX bar in the window |

## How it works

1. **Underlying.** Requests 1-second OHLCV bars for `FESX.v.0` and uses the last close (fixed-point price ÷ 1e9) as S0.
2. **Option trades.** Requests trades for the `OESX.OPT` parent symbol, then turns `instrument_id`s back into raw symbols with a `SymbolMap`.
3. **Symbol parsing.** `ParseEurexSymbol` splits the raw Eurex symbol on whitespace. It expects `tokens[1] == "SI"` and reads the expiry (`tokens[2]`, `YYYYMMDD`), call/put flag (`tokens[5]`) and strike (`tokens[6]`). Anything else is skipped.
4. **Time to maturity.** Year fraction between the trade's index timestamp and the expiry date, with a floor of 0.001.
5. **Implied vol, then prices and Greeks.** Inverts Black-Scholes on the trade price, then reprices with BS and MC at that vol and computes the Greeks.
6. **Persist.** Sends `insert[`quotes; row]` and `insert[`greeks; row]` to kdb+ and frees the responses with `r0`.

## Known limitations

- **The timestamp column isn't the current time.** `ktj(-KP, 0)` sends `2000.01.01D00:00:00`, not `.z.p`. Pass the trade's own time instead, converted to nanoseconds since 2000.01.01: `ktj(-KP, ts_ns - 946684800000000000LL)`.
- **The model doesn't match the underlying.** It feeds a futures price into spot Black-Scholes, and OESX options are on the index. Black-76 on the future, or Black-Scholes with a dividend yield, would be more accurate.
- **Single underlying snapshot.** Every trade is priced against the last FESX bar in the window, not the underlying price at trade time.
- **Approximate year fraction.** Expiry is converted as `year + (month-1)/12 + day/365`, which can be off by a few days.
- **IV solver edge cases.** Newton-Raphson isn't bracketed. Deep ITM/OTM or near-expiry options can diverge or return a negative vol. A bisection or Brent fallback would make it robust.
- **Monte Carlo is redundant here.** It re-prices at the vol implied from BS, so it only measures simulation error. It also runs 100k paths for every trade, which is slow.
- **Synchronous IPC.** Each row is a blocking round trip. For volume, batch rows or use async sends (`k(-handle, ...)`).

## Disclaimer

For educational and research use only. This isn't investment advice, and the prices are model outputs, not executable quotes. Market data use is subject to Databento's and Eurex's licence terms.

## License

MIT — see [LICENSE](LICENSE).
