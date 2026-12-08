// Focused Boost.Test verification of exact units/identity/tick boundaries and immutable
// catalog validation. Python separately supplies independent arithmetic/schema/hash
// expectations; these tests exercise contextual and atomic publication invariants.
#define BOOST_TEST_MODULE AtlasFoundation
#include <atlas/core/config.hpp>
#include <boost/test/included/unit_test.hpp>
#include <limits>
#include <type_traits>
namespace {
// Construct small exact literal fractions used only as test inputs/expectations.
atlas::Rational r(std::int64_t n, std::int64_t d = 1) {
  return atlas::Rational::make(n, d).value();
}
// Locate fixture files supplied by CTest after Boost's argument separator.
std::filesystem::path root() { return boost::unit_test::framework::master_test_suite().argv[1]; }
} // namespace
// Units and counter domains must reject substitution at compile time as well as runtime.
BOOST_AUTO_TEST_CASE(strong_domains) {
  static_assert(!std::is_convertible_v<atlas::ShareQty, atlas::ContractQty>);
  static_assert(!std::is_convertible_v<atlas::CoreSeq, atlas::PacketSeq>);
  static_assert(!std::is_convertible_v<atlas::Price, atlas::OrderLimit>);
  BOOST_TEST(!atlas::ContractQty::make(-1));
  BOOST_TEST(!atlas::ShareQty::make(-1));
  BOOST_TEST(!atlas::ConfigEpoch::make(0));
  BOOST_TEST(!atlas::CoreSeq::make(std::numeric_limits<std::uint64_t>::max()).value().next());
  const auto id = atlas::ChildId::generated(1, 2).value();
  BOOST_TEST(id.hex() == "01000000000000000200000000000000");
  BOOST_TEST(!atlas::InstrumentId::parse("00000000000000000000000000000000"));
  BOOST_TEST(!atlas::DurationNs::timeout(-1));
  const atlas::Money usd{100, atlas::CurrencyId(1)}, eur{100, atlas::CurrencyId(2)};
  BOOST_TEST(!atlas::add_values(usd, eur));
  auto settlement = atlas::settle({r(1005, 1000), atlas::CurrencyId(1)}, r(1, 100),
                                  atlas::Rounding::nearest_ties_even);
  BOOST_REQUIRE(settlement);
  BOOST_TEST(settlement.value().posted.coefficient == 100000000);
  BOOST_TEST(settlement.value().residual.amount.numerator() == 1);
  BOOST_TEST(settlement.value().residual.amount.denominator() == 200);
}
// Appending at capacity and normalizing repeated exposure never silently drop data.
BOOST_AUTO_TEST_CASE(bounded_sparse) {
  atlas::BoundedVector<int, 1> items;
  BOOST_TEST(items.try_push(7));
  BOOST_TEST(!items.try_push(8));
  BOOST_TEST(items[0] == 7);
  atlas::BoundedVector<atlas::SparseEntry<atlas::FactorId>, 3> entries;
  BOOST_REQUIRE(entries.try_push({atlas::FactorId(2), r(1)}));
  BOOST_REQUIRE(entries.try_push({atlas::FactorId(1), r(2)}));
  BOOST_REQUIRE(entries.try_push({atlas::FactorId(2), r(-1)}));
  auto economic = atlas::normalize_sparse(entries);
  BOOST_REQUIRE(economic);
  BOOST_TEST(economic.value().size() == 1U);
  auto resource = atlas::normalize_sparse(entries, true);
  BOOST_TEST(!resource);
}
// Negative prices and a discontinuous grid origin exercise destination-band search.
BOOST_AUTO_TEST_CASE(tick_boundaries) {
  std::vector<atlas::TickBand> bands = {{r(-100), r(0), r(0), r(1, 4)},
                                        {r(0), r(1), r(1, 10), r(3, 10)},
                                        {r(1), r(100), r(0), r(1, 2)}};
  BOOST_TEST(bool(atlas::validate_ticks(bands, r(-100), r(100), 2)));
  auto ask = atlas::displayed_tick(r(99, 100), bands, atlas::Side::buy);
  BOOST_REQUIRE(ask);
  BOOST_TEST(ask.value().numerator() == 1);
  auto bid = atlas::displayed_tick(r(-1, 100), bands, atlas::Side::sell);
  BOOST_REQUIRE(bid);
  BOOST_TEST(bid.value().numerator() == -1);
  BOOST_TEST(bid.value().denominator() == 4);
  BOOST_TEST(!atlas::order_entry_tick(r(99, 100), bands));
  auto guard = atlas::guard_tick(r(99, 100), bands, atlas::Side::buy);
  BOOST_REQUIRE(guard);
  BOOST_TEST(guard.value().numerator() == 7);
  BOOST_TEST(guard.value().denominator() == 10);
  BOOST_TEST(!atlas::guard_tick(r(-101), bands, atlas::Side::buy));
  bands[1].lower = r(1, 100);
  BOOST_TEST(!atlas::validate_ticks(bands, r(-100), r(100), 2));
}
// A bad copied definition cannot mutate an already published valid snapshot.
BOOST_AUTO_TEST_CASE(immutable_atomic_catalog) {
  auto loaded = atlas::load_foundation_bundle(root() / "scenarios/foundations/bundle.json");
  if (!loaded)
    BOOST_FAIL(loaded.error().code + ":" + loaded.error().path + ":" + loaded.error().detail);
  auto original = loaded.value()->catalog;
  auto broken = original->definitions();
  broken.instruments[0].quantity.step = r(0);
  auto refused = atlas::Catalog::create(broken);
  BOOST_TEST(!refused);
  BOOST_TEST(original->definitions().instruments[0].quantity.step.numerator() == 1);
  broken = original->definitions();
  broken.instruments[0].legs = {{broken.instruments[0].id, 1}};
  auto cycle = atlas::Catalog::create(broken);
  BOOST_TEST(!cycle);
  broken = original->definitions();
  broken.bases[0].progress_functional[0] = r(2);
  auto progress = atlas::Catalog::create(broken);
  BOOST_TEST(!progress);
  bool long_strip = false;
  for (const auto &v : original->definitions().instruments)
    if (v.legs.size() == 26)
      long_strip = true;
  BOOST_TEST(long_strip);
}
// File hashes preserve formatting; semantic normalization preserves original headers.
BOOST_AUTO_TEST_CASE(hash_semantics) {
  BOOST_TEST(atlas::hash_hex(atlas::sha256("abc")) ==
             "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  const std::string a = R"({"quantity":"1.00","headers":{"If-Match":"v1"}})",
                    b = R"({ "headers": {"If-Match":"v1"}, "quantity":"1" })";
  BOOST_TEST(atlas::hash_hex(atlas::sha256(a)) != atlas::hash_hex(atlas::sha256(b)));
  auto left = atlas::canonical_semantic_json(a), right = atlas::canonical_semantic_json(b);
  BOOST_REQUIRE(left);
  BOOST_REQUIRE(right);
  BOOST_TEST(left.value() == right.value());
  auto duplicate = atlas::canonical_semantic_json(R"({"quantity":"1","quantity":"2"})");
  BOOST_TEST(!duplicate);
}

// Cumulative fee posting rounds totals once and posts only their incremental difference.
BOOST_AUTO_TEST_CASE(cumulative_fee_and_fx_units) {
  const auto fee = atlas::multiply(r(27, 2), r(5, 1000));
  BOOST_REQUIRE(fee);
  const auto current = atlas::settle({fee.value(), atlas::CurrencyId(1)}, r(1, 100),
                                     atlas::Rounding::nearest_ties_even);
  const auto previous = atlas::settle({r(5, 100), atlas::CurrencyId(1)}, r(1, 100),
                                      atlas::Rounding::nearest_ties_even);
  BOOST_REQUIRE(current);
  BOOST_REQUIRE(previous);
  BOOST_TEST(current.value().posted.coefficient - previous.value().posted.coefficient == 2000000);
  const auto usd = atlas::multiply(r(200000), r(74, 100));
  BOOST_REQUIRE(usd);
  BOOST_TEST(usd.value().numerator() == 148000);
  const auto report = atlas::divide(usd.value(), r(1, 100));
  BOOST_REQUIRE(report);
  const auto steps = atlas::SpotReportQty::make(report.value().numerator());
  BOOST_REQUIRE(steps);
  BOOST_TEST(steps.value().value() == 14800000);
}
