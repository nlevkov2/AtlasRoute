#pragma once
#include "marketlab/event_kernel.hpp"
#include "marketlab/order_book.hpp"
#include "marketlab/rng.hpp"

#include <atlas/core/config.hpp>

#include <functional>
#include <vector>

namespace marketlab {

// The synthetic futures-holding fund (spec §8.7, §9.8): NAV from its dated holdings, and the
// broker's quotes around it. Quotes rest in an ordinary book, so their depth and trades publish
// like any other; client orders never rest there. Quantities are share steps, prices are cents.
//
// LAB model: NAV = initial NAV + sum(lots * multiplier * (price - reference)) + (cash_accrual -
// expense) USD per 24 hours of run time. Fair price = NAV per share plus a seeded premium that
// reverts to zero. Each background step refreshes both quotes with probability 10%: half a cent
// either side of fair, rounded outward to the cent, 5 to 50 shares each. A refresh is the only
// replenishment, so consumed size stays gone until then.
class FundMarket {
public:
  using FuturePrice = std::function<atlas::Rational(const atlas::InstrumentSpec &)>; // quote points

  FundMarket(const atlas::Catalog &catalog, const atlas::InstrumentSpec &fund,
             InstrumentRules rules, FuturePrice price, const atlas::PrngStream &stream);

  std::int64_t nav_per_share(SimTime now) const; // 1e-8 USD, rounded down
  void step(SimTime now);                        // one background step
  // Net contracts of one factor that a holding of `steps` represents, through the fund's own
  // futures.
  atlas::Rational exposure(atlas::FactorId factor, std::int64_t steps) const;
  std::int64_t premium() const { return premium_; }

  const atlas::InstrumentSpec &spec;
  OrderBook book;
  atlas::TradingState state = atlas::TradingState::open;

private:
  struct Holding {
    const atlas::InstrumentSpec *future;
    std::int64_t lots;
    atlas::Rational reference;
    const atlas::ExposureBasis *basis;
  };
  std::vector<Holding> holdings_;
  std::int64_t initial_, per_day_, shares_; // 1e-8 USD, 1e-8 USD, whole shares
  FuturePrice price_;
  Rng premium_draws_, quote_draws_;
  std::int64_t premium_ = 0; // 1e-8 USD per share
  std::vector<OrderHandle> quotes_;
};

} // namespace marketlab
