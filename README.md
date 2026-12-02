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
- **Implied volatility.** Newton-Raphson with a bisection fallback. Prices outside no-arbitrage bounds are skipped instead of producing NaN or negative vols.
- **Two pricing models:**
  - closed-form Black-Scholes for European calls and puts
  - Monte Carlo with 100,000 GBM paths per contract, using Marsaglia polar (Box-Muller) normals from a thread-local `mt19937_64`
- **Analytical Greeks.** Delta, gamma, vega (per 1 vol point) and theta (per calendar day).
- **kdb+ streaming.** Rows go in through the native `k.h` C API with an RAII connection wrapper. Each row is stamped with the trade's exchange timestamp, and q errors and dropped connections are both detected.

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
├── main.cpp
├── .gitignore
└── kx/               # not committed — download from KX
    ├── k.h           # KX C API header
    └── c.o           # KX C API object (platform-specific, e.g. l64/c.o)
```

## Building

1. Download `k.h` and your platform's `c.o` from [KxSystems/kdb](https://github.com/KxSystems/kdb) into `kx/`.
2. Build:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

CMake fetches databento-cpp automatically. Pin its `GIT_TAG` in `CMakeLists.txt` to a release for reproducible builds.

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

The column order and types have to match the rows built in `main()`, or the `insert` will fail with a `'type` or `'length` error. The `time` column holds each trade's exchange timestamp.

### 2. Set your Databento API key

The program reads the key from the environment, so it never appears in the source:

```bash
export DATABENTO_API_KEY=db-xxxxxxxxxxxxxxxxxxxxxxxx
```

### 3. Run

```bash
./build/oesx_pricer
```

Sample output (values illustrative):

```
Connected to kdb+ on port 5001

Fetching EURO STOXX 50 underlying (FESX.v.0) from Databento...
Underlying (S0): €XXXX.XX

Pricing OESX trades and streaming into kdb+...

# 1    XXXX C  IV  XX.XX%  mkt    XX.XX  bs    XX.XX  mc    XX.XX
...
Done: 15 trades pushed, 0 skipped. Data is queryable in kdb+.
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

These are set in the `config` namespace at the top of `main.cpp`:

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
3. **Symbol parsing.** `parse_eurex_symbol` splits the raw Eurex symbol on whitespace. It expects `tokens[1] == "SI"` and reads the expiry (`tokens[2]`, `YYYYMMDD`), call/put flag (`tokens[5]`) and strike (`tokens[6]`). It validates every field without throwing, and anything malformed is skipped.
4. **Time to maturity.** Exact year fraction (`std::chrono`) from the trade's index timestamp to 11:00 UTC on the expiry date, which approximates Eurex's 12:00 CET settlement.
5. **Implied vol, then prices and Greeks.** Inverts Black-Scholes on the trade price, then reprices with BS and MC at that vol and computes the Greeks. Trades with no valid implied vol are logged and skipped.
6. **Persist.** Sends `insert[`quotes; row]` and `insert[`greeks; row]` to kdb+. It stops cleanly if the connection drops.

## Known limitations

- **The model doesn't match the underlying.** It feeds a futures price into spot Black-Scholes, and OESX options are on the index. Black-76 on the future, or Black-Scholes with a dividend yield, would be more accurate.
- **Single underlying snapshot.** Every trade is priced against the last FESX bar in the window, not the underlying price at trade time.
- **Settlement time.** Expiry is fixed at 11:00 UTC, so it's an hour off during CEST.
- **Monte Carlo is redundant here.** It re-prices at the vol implied from BS, so it only measures simulation error. It also runs 100k paths for every trade, which is slow.
- **Synchronous IPC.** Each row is a blocking round trip. For volume, batch rows or use async sends (`k(-handle, ...)`).

## Disclaimer

For educational and research use only. This isn't investment advice, and the prices are model outputs, not executable quotes. Market data use is subject to Databento's and Eurex's licence terms.

## License

MIT — see [LICENSE](LICENSE).
