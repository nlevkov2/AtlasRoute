#include "marketlab/fund_market.hpp"

#include "marketlab/background_generator.hpp"

#include <algorithm>
#include <stdexcept>

namespace marketlab {

namespace {
constexpr std::int64_t kCent = 1'000'000; // in 1e-8 USD
constexpr __int128 kDay = 86'400'000'000'000;
constexpr std::uint32_t kMaker = 0xF0; // owner ID of the fund's quotes

template <class T> T must(atlas::Result<T> r) {
  if (!r)
    throw std::invalid_argument("fund arithmetic out of range");
  return r.value();
}
std::int64_t floor_of(std::int64_t n, std::int64_t d) { return must(atlas::floor_div(n, d)); }
} // namespace

FundMarket::FundMarket(const atlas::Catalog &catalog, const atlas::InstrumentSpec &fund,
                       InstrumentRules rules, FuturePrice price, const atlas::PrngStream &stream)
    : spec(fund), book(rules, 0xF00D), price_(std::move(price)),
      premium_draws_(stream.seed, stream.stream, 1), quote_draws_(stream.seed, stream.stream, 2) {
  const auto &data = catalog.definitions();
  const auto f = std::find_if(data.holdings.begin(), data.holdings.end(),
                              [&](const auto &h) { return h.instrument == fund.id; });
  if (f == data.holdings.end() || f->shares_outstanding <= 0 || fund.pricing.scale != 2)
    throw std::invalid_argument("fund has no holdings or an unsupported price scale");
  initial_ = f->nav.coefficient;
  per_day_ = must(atlas::to_scaled_exact(must(atlas::subtract(f->cash_accrual, f->expense)), 8));
  shares_ = f->shares_outstanding;
  for (const auto &h : f->holdings) {
    const auto *future = catalog.find(h.instrument);
    if (!future || future->kind != atlas::InstrumentKind::future)
      throw std::invalid_argument("fund holding is not a catalog future");
    const auto a = std::find_if(data.anchors.begin(), data.anchors.end(),
                                [&](const auto &x) { return x.id == future->admission.reference; });
    if (a == data.anchors.end())
      throw std::invalid_argument("fund holding has no reference price");
    const auto b = std::find_if(data.bases.begin(), data.bases.end(),
                                [&](const auto &x) { return x.id == future->exposure_basis; });
    if (b == data.bases.end())
      throw std::invalid_argument("fund holding has no exposure basis");
    holdings_.push_back({future, h.signed_contract_ratio, a->value, &*b});
  }
}

std::int64_t FundMarket::nav_per_share(SimTime now) const {
  std::int64_t total = must(atlas::checked_add(
      initial_, static_cast<std::int64_t>(static_cast<__int128>(per_day_) * now / kDay)));
  for (const auto &h : holdings_) {
    const auto change = must(atlas::subtract(price_(*h.future), h.reference));
    const auto value = must(atlas::multiply(must(atlas::multiply(change, h.future->multiplier)),
                                            must(atlas::Rational::make(h.lots))));
    total = must(atlas::checked_add(total, must(atlas::to_scaled_exact(value, 8))));
  }
  return floor_of(total, shares_);
}

atlas::Rational FundMarket::exposure(atlas::FactorId factor, std::int64_t steps) const {
  atlas::Rational contracts;
  for (const auto &h : holdings_)
    for (std::size_t k = 0; k < h.basis->factors.size(); ++k)
      if (h.basis->factors[k] == factor)
        contracts = must(atlas::add(
            contracts, must(atlas::multiply(h.basis->direction[k],
                                            must(atlas::Rational::make(h.lots, shares_))))));
  const auto shares = must(atlas::multiply(must(atlas::Rational::make(steps)), spec.quantity.step));
  return must(atlas::multiply(contracts, shares));
}

void FundMarket::step(SimTime now) {
  if (quote_draws_.below(10) != 0)
    return;
  const auto u = premium_draws_.below(10);
  premium_ += round_half_away(-premium_, 20) + (u == 0 ? -1 : u == 1 ? 1 : 0) * (kCent / 5);
  for (const OrderHandle q : quotes_)
    book.cancel(q);
  quotes_.clear();
  const std::int64_t fair = nav_per_share(now) + premium_;
  const auto quote = [&](Side side, Price price) {
    const Qty size = 5'000 + static_cast<Qty>(quote_draws_.below(45'001));
    const OrderRequest order{kMaker, side, price, size, Tif::Day};
    if (book.validate(order) == RejectReason::None) // outside the guards: no quote on that side
      if (const auto r = book.submit(order); r.rested > 0)
        quotes_.push_back(r.handle);
  };
  quote(Side::Buy, floor_of(fair - kCent / 2, kCent));
  quote(Side::Sell, -floor_of(-(fair + kCent / 2), kCent));
}

} // namespace marketlab
