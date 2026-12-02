// OESX options pricer
// Databento (Eurex EOBI) -> implied vol, Black-Scholes, Monte Carlo, Greeks -> kdb+

#include <databento/dbn.hpp>
#include <databento/historical.hpp>
#include <databento/symbol_map.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <numbers>
#include <optional>
#include <print>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// kdb+ C API. Included last on purpose: k.h declares short global type names
// (K, S, C, F, ...) and macros (R, O, Z, P, U, ...) that can clash with other headers.
#define KXVER 3
extern "C" {
#include "k.h"
}

namespace db = databento;

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
namespace config {
constexpr const char* kDataset       = "XEUR.EOBI";
constexpr const char* kFuturesSymbol = "FESX.v.0";   // continuous front month, volume-rolled
constexpr const char* kOptionsParent = "OESX.OPT";
constexpr const char* kStartTime     = "2026-06-01T09:00:00Z";
constexpr const char* kEndTime       = "2026-06-01T09:10:00Z";

constexpr const char* kKdbHost = "localhost";
constexpr int         kKdbPort = 5001;

constexpr double kRiskFreeRate = 0.03;      // continuously compounded
constexpr int    kNumSims      = 100'000;   // Monte Carlo paths per contract
constexpr int    kMaxTrades    = 15;        // stop after this many priced trades
constexpr double kFallbackSpot = 5950.00;   // used if no FESX bar is found
}  // namespace config

constexpr double       kPriceScale        = 1e9;                       // Databento fixed-point prices
constexpr double       kNsPerYear         = 365.25 * 86400.0 * 1e9;
constexpr std::int64_t kKdbEpochOffsetNs  = 946'684'800'000'000'000LL; // 1970.01.01 -> 2000.01.01
constexpr double       kMinTimeToMaturity = 1e-4;                      // years (~50 min)

// ---------------------------------------------------------------------------
// Option types
// ---------------------------------------------------------------------------
enum class OptionType : char { Call = 'C', Put = 'P' };

constexpr char to_char(OptionType type) { return static_cast<char>(type); }

struct OptionContract {
    std::string                  root;
    std::chrono::year_month_day  expiry;
    OptionType                   type;
    double                       strike;
};

struct OptionGreeks {
    double delta;
    double gamma;
    double vega;    // per 1 vol point
    double theta;   // per calendar day
};

// ---------------------------------------------------------------------------
// Black-Scholes
// ---------------------------------------------------------------------------
double norm_pdf(double x) {
    constexpr double kInvSqrt2Pi = std::numbers::inv_sqrtpi / std::numbers::sqrt2;
    return kInvSqrt2Pi * std::exp(-0.5 * x * x);
}

double norm_cdf(double x) {
    return 0.5 * std::erfc(-x / std::numbers::sqrt2);
}

// d1 (j = 1) and d2 (j = 2) from the Black-Scholes formula
double d_j(int j, double spot, double strike, double r, double vol, double t) {
    const double half_var = (j == 1 ? 0.5 : -0.5) * vol * vol;
    return (std::log(spot / strike) + (r + half_var) * t) / (vol * std::sqrt(t));
}

double bs_price(OptionType type, double spot, double strike, double r, double vol, double t) {
    const double d1 = d_j(1, spot, strike, r, vol, t);
    const double d2 = d1 - vol * std::sqrt(t);
    const double df = std::exp(-r * t);

    if (type == OptionType::Call) {
        return spot * norm_cdf(d1) - strike * df * norm_cdf(d2);
    }
    return strike * df * norm_cdf(-d2) - spot * norm_cdf(-d1);
}

OptionGreeks bs_greeks(OptionType type, double spot, double strike, double r, double vol, double t) {
    const double sqrt_t = std::sqrt(t);
    const double d1     = d_j(1, spot, strike, r, vol, t);
    const double d2     = d1 - vol * sqrt_t;
    const double pdf_d1 = norm_pdf(d1);
    const double df     = std::exp(-r * t);
    const double decay  = -(spot * pdf_d1 * vol) / (2.0 * sqrt_t);

    OptionGreeks g{};
    g.gamma = pdf_d1 / (spot * vol * sqrt_t);
    g.vega  = spot * sqrt_t * pdf_d1 / 100.0;

    if (type == OptionType::Call) {
        g.delta = norm_cdf(d1);
        g.theta = (decay - r * strike * df * norm_cdf(d2)) / 365.0;
    } else {
        g.delta = norm_cdf(d1) - 1.0;
        g.theta = (decay + r * strike * df * norm_cdf(-d2)) / 365.0;
    }
    return g;
}

// Newton-Raphson with a bisection fallback. Returns nullopt when the market
// price is outside no-arbitrage bounds, so no volatility can reproduce it.
std::optional<double> implied_volatility(OptionType type, double market_price,
                                         double spot, double strike, double r, double t) {
    constexpr double kMinVol   = 1e-4;
    constexpr double kMaxVol   = 5.0;
    constexpr double kRelTol   = 1e-8;   // relative to the market price

    const double df    = std::exp(-r * t);
    const double lower = (type == OptionType::Call) ? std::max(spot - strike * df, 0.0)
                                                    : std::max(strike * df - spot, 0.0);
    const double upper = (type == OptionType::Call) ? spot : strike * df;
    if (!(market_price > lower && market_price < upper)) {
        return std::nullopt;
    }

    auto price_at = [&](double vol) { return bs_price(type, spot, strike, r, vol, t); };

    // Newton-Raphson
    double vol = 0.20;
    for (int i = 0; i < 100; ++i) {
        const double diff = price_at(vol) - market_price;
        if (std::abs(diff) < kRelTol * market_price) {
            return vol;
        }
        const double vega = spot * std::sqrt(t) * norm_pdf(d_j(1, spot, strike, r, vol, t));
        if (vega < 1e-10) {
            break;
        }
        vol = std::clamp(vol - diff / vega, kMinVol, kMaxVol);
    }

    // Bisection fallback (BS price is monotonic in vol)
    double lo = kMinVol;
    double hi = kMaxVol;
    if (price_at(lo) > market_price || price_at(hi) < market_price) {
        return std::nullopt;
    }
    for (int i = 0; i < 100 && hi - lo > 1e-10; ++i) {
        const double mid = 0.5 * (lo + hi);
        (price_at(mid) < market_price ? lo : hi) = mid;
    }
    return 0.5 * (lo + hi);
}

// ---------------------------------------------------------------------------
// Monte Carlo
// ---------------------------------------------------------------------------

// Standard normal draw (Marsaglia polar form of Box-Muller)
double standard_normal() {
    thread_local std::mt19937_64 gen{std::random_device{}()};
    thread_local std::uniform_real_distribution<double> dist(-1.0, 1.0);

    double x, y, s;
    do {
        x = dist(gen);
        y = dist(gen);
        s = x * x + y * y;
    } while (s >= 1.0 || s == 0.0);
    return x * std::sqrt(-2.0 * std::log(s) / s);
}

double monte_carlo_price(OptionType type, int num_sims,
                         double spot, double strike, double r, double vol, double t) {
    const double drifted_spot = spot * std::exp((r - 0.5 * vol * vol) * t);
    const double vol_sqrt_t   = vol * std::sqrt(t);

    double payoff_sum = 0.0;
    for (int i = 0; i < num_sims; ++i) {
        const double terminal = drifted_spot * std::exp(vol_sqrt_t * standard_normal());
        payoff_sum += (type == OptionType::Call) ? std::max(terminal - strike, 0.0)
                                                 : std::max(strike - terminal, 0.0);
    }
    return std::exp(-r * t) * payoff_sum / num_sims;
}

// ---------------------------------------------------------------------------
// Dates and symbols
// ---------------------------------------------------------------------------
std::optional<std::chrono::year_month_day> parse_yyyymmdd(std::string_view text) {
    int value = 0;
    if (text.size() != 8) {
        return std::nullopt;
    }
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }

    const std::chrono::year_month_day ymd{std::chrono::year{value / 10000},
                                          std::chrono::month{static_cast<unsigned>(value / 100 % 100)},
                                          std::chrono::day{static_cast<unsigned>(value % 100)}};
    if (!ymd.ok()) {
        return std::nullopt;
    }
    return ymd;
}

// Year fraction from the trade to expiry. Eurex OESX settles at 12:00 CET,
// approximated here as 11:00 UTC (one hour off during CEST).
double time_to_maturity(std::chrono::year_month_day expiry, std::int64_t trade_ts_ns) {
    using namespace std::chrono;
    const auto expiry_time = sys_days{expiry} + hours{11};
    const std::int64_t expiry_ns = duration_cast<nanoseconds>(expiry_time.time_since_epoch()).count();
    return std::max(static_cast<double>(expiry_ns - trade_ts_ns) / kNsPerYear, kMinTimeToMaturity);
}

// kdb+ date = days since 2000.01.01
int to_kdb_date(std::chrono::year_month_day ymd) {
    using namespace std::chrono;
    return static_cast<int>((sys_days{ymd} - sys_days{year{2000} / January / 1}).count());
}

// Raw Eurex option symbol, whitespace-separated:
//   [0] root  [1] "SI"  [2] expiry YYYYMMDD  ...  [5] C|P  [6] strike
std::optional<OptionContract> parse_eurex_symbol(std::string_view raw) {
    std::vector<std::string_view> tokens;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const auto start = raw.find_first_not_of(" \t", pos);
        if (start == std::string_view::npos) {
            break;
        }
        const auto stop = raw.find_first_of(" \t", start);
        tokens.push_back(raw.substr(start, stop - start));
        pos = (stop == std::string_view::npos) ? raw.size() : stop;
    }

    if (tokens.size() < 7 || tokens[1] != "SI" || tokens[5].empty()) {
        return std::nullopt;
    }

    const auto expiry = parse_yyyymmdd(tokens[2]);
    if (!expiry) {
        return std::nullopt;
    }

    const char flag = tokens[5].front();
    if (flag != 'C' && flag != 'P') {
        return std::nullopt;
    }

    double strike = 0.0;
    const auto [end, ec] = std::from_chars(tokens[6].data(), tokens[6].data() + tokens[6].size(), strike);
    if (ec != std::errc{} || strike <= 0.0) {
        return std::nullopt;
    }

    return OptionContract{std::string(tokens[0]), *expiry, static_cast<OptionType>(flag), strike};
}

// ---------------------------------------------------------------------------
// kdb+ connection (RAII)
// ---------------------------------------------------------------------------
enum class InsertResult { Ok, QError, Disconnected };

class KdbConnection {
public:
    KdbConnection(const char* host, int port)
        : handle_(khpu(const_cast<char*>(host), port, const_cast<char*>(""))) {}

    ~KdbConnection() {
        if (handle_ > 0) {
            kclose(handle_);
        }
    }

    KdbConnection(const KdbConnection&)            = delete;
    KdbConnection& operator=(const KdbConnection&) = delete;

    bool connected() const { return handle_ > 0; }

    // Synchronous insert[`table; row]. k() takes ownership of `row`.
    InsertResult insert(const char* table, K row) {
        K result = k(handle_, const_cast<char*>("insert"), ks(const_cast<char*>(table)), row,
                     static_cast<K>(nullptr));
        if (result == nullptr) {
            std::println(stderr, "kdb+ connection lost while inserting into '{}'", table);
            return InsertResult::Disconnected;
        }

        InsertResult status = InsertResult::Ok;
        if (result->t == -128) {
            std::println(stderr, "q error on '{}' insert: {}", table, result->s);
            status = InsertResult::QError;
        }
        r0(result);
        return status;
    }

private:
    int handle_;
};

// ---------------------------------------------------------------------------
// Databento
// ---------------------------------------------------------------------------

// Last FESX close in the window, used as the underlying price
double fetch_underlying_price(db::Historical& client) {
    std::println("Fetching EURO STOXX 50 underlying ({}) from Databento...", config::kFuturesSymbol);

    auto store = client.TimeseriesGetRange(
        config::kDataset,
        {config::kStartTime, config::kEndTime},
        {config::kFuturesSymbol},
        db::Schema::Ohlcv1S,
        db::SType::Continuous,
        db::SType::InstrumentId,
        {});

    double latest = 0.0;
    while (const auto* record = store.NextRecord()) {
        if (record->Holds<db::OhlcvMsg>()) {
            latest = static_cast<double>(record->Get<db::OhlcvMsg>().close) / kPriceScale;
        }
    }

    if (latest <= 0.0) {
        std::println(stderr, "Warning: no FESX bar in window, falling back to {:.2f}", config::kFallbackSpot);
        return config::kFallbackSpot;
    }

    std::println("Underlying (S0): €{:.2f}\n", latest);
    return latest;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------
int main() {
    KdbConnection kdb{config::kKdbHost, config::kKdbPort};
    if (!kdb.connected()) {
        std::println(stderr, "Failed to connect to kdb+ on {}:{}. Is 'q -p {}' running?",
                     config::kKdbHost, config::kKdbPort, config::kKdbPort);
        return 1;
    }
    std::println("Connected to kdb+ on port {}\n", config::kKdbPort);

    try {
        // Reads the key from the DATABENTO_API_KEY environment variable
        auto client = db::Historical::Builder().SetKeyFromEnv().Build();

        const double spot = fetch_underlying_price(client);
        const double r    = config::kRiskFreeRate;

        auto store = client.TimeseriesGetRange(
            config::kDataset,
            {config::kStartTime, config::kEndTime},
            {config::kOptionsParent},
            db::Schema::Trades,
            db::SType::Parent,
            db::SType::InstrumentId,
            {});
        auto symbol_map = store.GetMetadata().CreateSymbolMap();

        std::println("Pricing OESX trades and streaming into kdb+...\n");

        int pushed  = 0;
        int skipped = 0;
        while (pushed < config::kMaxTrades) {
            const auto* record = store.NextRecord();
            if (record == nullptr) {
                break;
            }
            if (!record->Holds<db::TradeMsg>()) {
                continue;
            }

            const auto& trade    = record->Get<db::TradeMsg>();
            const auto  contract = parse_eurex_symbol(symbol_map.At(trade));
            if (!contract) {
                continue;
            }

            const double       market_price = static_cast<double>(trade.price) / kPriceScale;
            const std::int64_t trade_ts_ns  = static_cast<std::int64_t>(trade.IndexTs().time_since_epoch().count());
            const double       t            = time_to_maturity(contract->expiry, trade_ts_ns);

            const auto vol = implied_volatility(contract->type, market_price, spot, contract->strike, r, t);
            if (!vol) {
                ++skipped;
                std::println(stderr, "Skipped {:.0f} {}: no implied vol for price {:.2f}",
                             contract->strike, to_char(contract->type), market_price);
                continue;
            }

            const double bs = bs_price(contract->type, spot, contract->strike, r, *vol, t);
            const double mc = monte_carlo_price(contract->type, config::kNumSims, spot, contract->strike, r, *vol, t);
            const OptionGreeks greeks = bs_greeks(contract->type, spot, contract->strike, r, *vol, t);

            const std::int64_t kdb_ts   = trade_ts_ns - kKdbEpochOffsetNs;
            char               type_str[] = {to_char(contract->type), '\0'};

            // quotes: time, optType, strike, expDate, t, implVol, mktPx, bsPx, mcPx
            K quotes_row = knk(9,
                ktj(-KP, kdb_ts),
                ks(type_str),
                kf(contract->strike),
                kd(to_kdb_date(contract->expiry)),
                kf(t),
                kf(*vol * 100.0),
                kf(market_price),
                kf(bs),
                kf(mc));
            if (kdb.insert("quotes", quotes_row) == InsertResult::Disconnected) {
                return 1;
            }

            // greeks: time, optType, strike, delta, gamma, vega, theta
            K greeks_row = knk(7,
                ktj(-KP, kdb_ts),
                ks(type_str),
                kf(contract->strike),
                kf(greeks.delta),
                kf(greeks.gamma),
                kf(greeks.vega),
                kf(greeks.theta));
            if (kdb.insert("greeks", greeks_row) == InsertResult::Disconnected) {
                return 1;
            }

            ++pushed;
            std::println("#{:>2}  {:>6.0f} {}  IV {:6.2f}%  mkt {:8.2f}  bs {:8.2f}  mc {:8.2f}",
                         pushed, contract->strike, to_char(contract->type),
                         *vol * 100.0, market_price, bs, mc);
        }

        std::println("\nDone: {} trades pushed, {} skipped. Data is queryable in kdb+.", pushed, skipped);
    } catch (const std::exception& e) {
        std::println(stderr, "Error: {}", e.what());
        return 1;
    }

    return 0;
}
