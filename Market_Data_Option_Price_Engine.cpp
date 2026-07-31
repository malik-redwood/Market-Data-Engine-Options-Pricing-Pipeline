#include <databento/dbn.hpp>
#include <databento/historical.hpp>
#include <databento/symbol_map.hpp>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <print>
#include <cmath>
#include <numbers>
#include <format>
#include <algorithm>
#include <random>
#include <numeric>

// 1. Include kdb+ C API header
#define KXVER 3
extern "C" {
    #include "k.h"
}

using namespace std;
using namespace databento;

/* Standard Normal Probability Density Function */
double norm_pdf(const double& x)
{
    return (1.0 / std::sqrt(2 * std::numbers::pi)) * std::exp(-0.5 * x * x);
}

// Standard normal cumulative distribution function (CDF) using std::erf()
double norm_cdf(const double& x)
{
    return 0.5 * (1.0 + std::erf(x / std::numbers::sqrt2));
}

// Computes d1 and d2 used in the Black-Scholes formula
double d_j(int j, double S, double K, double r, double v, double T)
{
    return (std::log(S / K) + (r + (j == 1 ? 0.5 : -0.5) * v * v) * T) / (v * std::sqrt(T));
}

// Black-Scholes European call price
double bs_call_price(double S, double K, double r, double v, double T)
{
    return S * norm_cdf(d_j(1, S, K, r, v, T)) - K * std::exp(-r * T) * norm_cdf(d_j(2, S, K, r, v, T));
}

// Black-Scholes European put price
double bs_put_price(double S, double K, double r, double v, double T)
{
    return K * std::exp(-r * T) * norm_cdf(-d_j(2, S, K, r, v, T)) - S * norm_cdf(-d_j(1, S, K, r, v, T));
}

// Gaussian Box-Muller method to generate standard normal random numbers
double gaussian_box_muller() {
    static thread_local std::random_device rd;
    static thread_local std::mt19937 gen(rd());
    static thread_local std::uniform_real_distribution<double> dist(0.0, 1.0);
    double x, y, euclid_sq;
    do {
        x = 2.0 * dist(gen) - 1.0;
        y = 2.0 * dist(gen) - 1.0;
        euclid_sq = x * x + y * y;
    } while (euclid_sq >= 1.0 || euclid_sq == 0.0);
    return x * std::sqrt(-2.0 * std::log(euclid_sq) / euclid_sq);
}

// Monte Carlo simulation for European Call Option pricing
double monte_carlo_call_price(int num_sims, double S, double K, double r, double v, double T) {
    std::vector<double> payoffs(num_sims);
    double S_adjust = S * std::exp((r - 0.5 * v * v) * T);
    double sqrt_variance = std::sqrt(v * v * T);
    std::ranges::for_each(payoffs, [&](double& payoff) {
        double gauss_bm = gaussian_box_muller();
        double S_cur = S_adjust * std::exp(sqrt_variance * gauss_bm);
        payoff = std::max(S_cur - K, 0.0);
    });
    double sum_payoffs = std::accumulate(payoffs.begin(), payoffs.end(), 0.0);
    return std::exp(-r * T) * (sum_payoffs / num_sims);
}

// Monte Carlo simulation for European Put Option pricing
double monte_carlo_put_price(int num_sims, double S, double K, double r, double v, double T) {
    std::vector<double> payoffs(num_sims);
    double S_adjust = S * std::exp((r - 0.5 * v * v) * T);
    double sqrt_variance = std::sqrt(v * v * T);
    std::ranges::for_each(payoffs, [&](double& payoff) {
        double gauss_bm = gaussian_box_muller();
        double S_cur = S_adjust * std::exp(sqrt_variance * gauss_bm);
        payoff = std::max(K - S_cur, 0.0);
    });
    double sum_payoffs = std::accumulate(payoffs.begin(), payoffs.end(), 0.0);
    return std::exp(-r * T) * (sum_payoffs / num_sims);
}

// Dynamically fetches the latest front-month EURO STOXX 50 Futures (FESX) price
double fetch_eurex_spot_price(Historical& client, const std::string& start_time, const std::string& end_time) {
    std::println("Fetching underlying EURO STOXX 50 spot price (FESX continuous futures) from Databento...");

    auto futures_store = client.TimeseriesGetRange(
        "XEUR.EOBI",
        {start_time, end_time},
        {"FESX.v.0"},               // Continuous front-month symbol (Volume-rolled)
        Schema::Ohlcv1S,             // 1-Second OHLCV bars
        SType::Continuous,
        SType::InstrumentId,
        {}
    );

    double latest_spot = 0.0;

    while (const auto* record = futures_store.NextRecord()) {
        if (record->Holds<OhlcvMsg>()) {
            const auto& bar = record->Get<OhlcvMsg>();
            latest_spot = static_cast<double>(bar.close) / 1e9;
        }
    }

    if (latest_spot == 0.0) {
        std::println(stderr, "Warning: No FESX futures tick found in time window. Falling back to baseline 5950.00");
        return 5950.00;
    }

    std::println("Live Underlying Spot (S0) fetched: €{:.2f}\n", latest_spot);
    return latest_spot;
}

// Compute implied volatility
double compute_implied_volatility(
    double market_price, double S, double K, double r, double T, char option_type
) {
    double v = 0.20; // Initial guess (20%)
    for (int i = 0; i < 100; ++i) {
        double price = (option_type == 'C') ? bs_call_price(S, K, r, v, T)
                                           : bs_put_price(S, K, r, v, T);

        double d1 = (std::log(S / K) + (r + 0.5 * v * v) * T) / (v * std::sqrt(T));
        double vega = S * std::sqrt(T) * norm_pdf(d1);

        double diff = price - market_price;
        if (std::abs(diff) < 1e-5 || vega < 1e-8) break;

        v -= diff / vega; // Newton-Raphson iteration
    }
    return v;
}

// Convert YYYYMMDD string and trade timestamp (in nanoseconds) to fractional years T
double compute_time_to_maturity(const string& exp_date_str, uint64_t ts_event_ns) {
    int year  = stoi(exp_date_str.substr(0, 4));
    int month = stoi(exp_date_str.substr(4, 2));
    int day   = stoi(exp_date_str.substr(6, 2));

    double exp_year_fraction = year + (month - 1) / 12.0 + day / 365.0;

    double current_time_sec = static_cast<double>(ts_event_ns) / 1e9;
    double current_year_fraction = 1970.0 + (current_time_sec / (365.25 * 86400.0));

    return std::max(exp_year_fraction - current_year_fraction, 0.001);
}

// Helper to convert "YYYYMMDD" string to kdb+ date integer (days since 2000.01.01)
int yyyymmdd_to_kdb_date(const std::string& date_str) {
    int y = std::stoi(date_str.substr(0, 4));
    int m = std::stoi(date_str.substr(4, 2));
    int d = std::stoi(date_str.substr(6, 2));

    // Convert YYYY.MM.DD to days since 2000.01.01
    if (m < 3) { y--; m += 12; }
    int days = 365 * y + y/4 - y/100 + y/400 + (153 * (m + 1))/5 + d - 730588;
    return days;
}

/* Option Contract Data Structure */
struct OptionContractData {
    string root;
    string exp_date; // YYYYMMDD
    char type;       // 'C' or 'P'
    double strike;   // K
    double price;    // V
};

OptionContractData ParseEurexSymbol(string_view raw_symbol, double price) {
    stringstream ss{string(raw_symbol)};
    vector<string> tokens;
    string token;

    while (ss >> token) {
        tokens.push_back(token);
    }

    if (tokens.size() >= 7 && tokens[1] == "SI") {
        return OptionContractData{
            .root = tokens[0],
            .exp_date = tokens[2],
            .type = tokens[5][0],
            .strike = stod(tokens[6]),
            .price = price
        };
    }
    return {};
}

// Container for option sensitivities
struct OptionGreeks {
    double delta;
    double gamma;
    double vega;
    double theta;
};

// Computes exact analytical Black-Scholes Greeks
OptionGreeks calculate_greeks(double S, double K, double r, double v, double T, char option_type) {
    double d1 = d_j(1, S, K, r, v, T);
    double d2 = d_j(2, S, K, r, v, T);

    double n_prime_d1 = norm_pdf(d1);
    double n_d1       = norm_cdf(d1);
    double n_d2       = norm_cdf(d2);

    OptionGreeks greeks{};

    greeks.gamma = n_prime_d1 / (S * v * std::sqrt(T));
    greeks.vega = (S * std::sqrt(T) * n_prime_d1) / 100.0;

    if (option_type == 'C') {
        greeks.delta = n_d1;
        double term1 = -(S * n_prime_d1 * v) / (2.0 * std::sqrt(T));
        double term2 = r * K * std::exp(-r * T) * n_d2;
        greeks.theta = (term1 - term2) / 365.0;
    } else {
        greeks.delta = n_d1 - 1.0;
        double term1 = -(S * n_prime_d1 * v) / (2.0 * std::sqrt(T));
        double term2 = r * K * std::exp(-r * T) * norm_cdf(-d2);
        greeks.theta = (term1 + term2) / 365.0;
    }

    return greeks;
}

int main() {
    // 1. Open IPC connection to local kdb+ process running on port 5001
    int kdb_handle = khpu((S)"localhost", 5001, (S)"");
    if (kdb_handle <= 0) {
        std::println(stderr, "Failed to connect to kdb+ on port 5001. Ensure 'q -p 5001' is running.");
        return 1;
    }
    std::println("Successfully connected to kdb+ on port 5001!\n");

    try {
        auto client = Historical::Builder()
            .SetKey("[DATABENTO_API_KEY]")
            .Build();

        const string start_time = "2026-06-01T09:00:00Z";
        const string end_time   = "2026-06-01T09:10:00Z";

        // Renamed 'S' to 'spot_price' to avoid collision with k.h's typedef
        const double spot_price = fetch_eurex_spot_price(client, start_time, end_time);

        auto store = client.TimeseriesGetRange(
            "XEUR.EOBI",
            {start_time, end_time},
            {"OESX.OPT"},
            Schema::Trades,
            SType::Parent,
            SType::InstrumentId,
            {}
        );

        auto symbol_map = store.GetMetadata().CreateSymbolMap();

        const double r = 0.03;
        const int num_sims = 100'000;

        println("Processing Eurex Trades and streaming directly into kdb+...\n");

        int count = 0;
        while (const auto* record = store.NextRecord()) {
            if (record->Holds<TradeMsg>()) {
                const auto& trade = record->Get<TradeMsg>();

                double market_price = static_cast<double>(trade.price) / 1e9;
                const std::string_view raw_symbol = symbol_map.At(trade);

                OptionContractData option = ParseEurexSymbol(raw_symbol, market_price);

                // Inside your main trade loop:
if (!option.root.empty()) {
    uint64_t ts_ns = trade.IndexTs().time_since_epoch().count();
    double T = compute_time_to_maturity(option.exp_date, ts_ns);
    double v = compute_implied_volatility(option.price, spot_price, option.strike, r, T, option.type);

    double bs_price = (option.type == 'C') ? bs_call_price(spot_price, option.strike, r, v, T)
                                           : bs_put_price(spot_price, option.strike, r, v, T);
    double mc_price = (option.type == 'C') ? monte_carlo_call_price(num_sims, spot_price, option.strike, r, v, T)
                                           : monte_carlo_put_price(num_sims, spot_price, option.strike, r, v, T);

    OptionGreeks greeks = calculate_greeks(spot_price, option.strike, r, v, T, option.type);

    // -------------------------------------------------------------
    // 1. Build row for 'quotes' table using native k.h types
    // -------------------------------------------------------------
    std::string type_str(1, option.type);
    int kdb_date = yyyymmdd_to_kdb_date(option.exp_date);

    K quotes_row = knk(9,
        ktj(-KP, 0),                       // .z.p (current timestamp)
        ks((S)type_str.c_str()),           // optType (`symbol)
        kf(option.strike),                 // strike (`float)
        kd(kdb_date),                      // expDate (`date)
        kf(T),                             // t (`float)
        kf(v * 100.0),                     // implVol (`float)
        kf(option.price),                  // mktPx (`float)
        kf(bs_price),                      // bsPx (`float)
        kf(mc_price)                       // mcPx (`float)
    );

    // Send: insert[`quotes; quotes_row]
    K res1 = k(kdb_handle, (S)"insert", ks((S)"quotes"), quotes_row, (K)0);

    // -------------------------------------------------------------
    // 2. Build row for 'greeks' table
    // -------------------------------------------------------------
    K greeks_row = knk(7,
        ktj(-KP, 0),                       // .z.p (current timestamp)
        ks((S)type_str.c_str()),           // optType (`symbol)
        kf(option.strike),                 // strike (`float)
        kf(greeks.delta),                  // delta (`float)
        kf(greeks.gamma),                  // gamma (`float)
        kf(greeks.vega),                   // vega (`float)
        kf(greeks.theta)                   // theta (`float)
    );

    // Send: insert[`greeks; greeks_row]
    K res2 = k(kdb_handle, (S)"insert", ks((S)"greeks"), greeks_row, (K)0);

    // Error diagnostic check
    if (res1 && res1->t == -128) {
        std::println(stderr, "q Error on quotes insert: {}", res1->s);
    }
    if (res2 && res2->t == -128) {
        std::println(stderr, "q Error on greeks insert: {}", res2->s);
    }

    // Free memory return objects
    if (res1) r0(res1);
    if (res2) r0(res2);

    std::println("Pushed trade #{} (Strike: {:.0f} {}) to kdb+", count + 1, option.strike, option.type);

    if (++count >= 15) {
        break;
    }
}
            }
        }
    } catch (const std::exception& e) {
        std::println(stderr, "Databento Exception: {}", e.what());
        kclose(kdb_handle);
        return 1;
    }

    // Close kdb+ handle on completion
    kclose(kdb_handle);
    std::println("\nStream completed. Data is now queryable inside kdb+!");
    return 0;
}
