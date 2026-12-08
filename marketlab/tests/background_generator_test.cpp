// Assert-based self-checks for the background market generator. Exit 0 = pass.
#undef NDEBUG
#include "marketlab/background_generator.hpp"
#include "marketlab/lab_segments.hpp"

#include <cassert>
#include <cstdio>

using namespace marketlab;
using namespace marketlab::wire;

namespace {

constexpr SimTime kMs = 1'000'000;
constexpr Price kEsAnchor = 700'000;  // 7,000.00
constexpr Price kClAnchor = 7'000;    // 70.00

bool same(const GeneratorAction& a, const GeneratorAction& b) {
    return a.time == b.time && a.instrument == b.instrument && a.kind == b.kind && a.side == b.side &&
           a.price == b.price && a.qty == b.qty && a.handle == b.handle && a.filled == b.filled;
}

// Both LAB segments driven by one generator; records every action.
struct Market {
    std::unique_ptr<Segment> equity = make_lab_segment(lab::kEquitySegment, lab::kDefaultRunId);
    std::unique_ptr<Segment> energy = make_lab_segment(lab::kEnergySegment, lab::kDefaultRunId);
    std::vector<GeneratorAction> actions;
    Frames delivered;
    std::unique_ptr<BackgroundGenerator> gen;

    explicit Market(GeneratorConfig cfg = {}, bool with_cl = true) {
        std::vector<GeneratorInstrument> instruments{
            {lab::kES, 1, kEsAnchor, 25, &equity->gateway, &equity->books.at(lab::kES),
             [this](const Frames& f) { delivered.insert(delivered.end(), f.begin(), f.end()); }}};
        if (with_cl)
            instruments.push_back({lab::kCL, 2, kClAnchor, 1, &energy->gateway, &energy->books.at(lab::kCL), {}});
        gen = std::make_unique<BackgroundGenerator>(cfg, instruments,
                                                    [this](const GeneratorAction& a) { actions.push_back(a); });
    }
    OrderBook& es() { return equity->books.at(lab::kES); }
    OrderBook& cl() { return energy->books.at(lab::kCL); }
    void run(int steps) {
        for (int i = 1; i <= steps; ++i) gen->step(i * kMs);
    }
};

void rounding_policies() {
    assert(round_half_away(150, 100) == 2 && round_half_away(149, 100) == 1);
    assert(round_half_away(-150, 100) == -2 && round_half_away(-149, 100) == -1);
    assert(round_half_away(0, 100) == 0 && round_half_away(-49, 100) == 0);
    assert(snap_to_tick(700'012, 25) == 700'000 && snap_to_tick(700'013, 25) == 700'025);
    assert(snap_to_tick(-12, 25) == 0 && snap_to_tick(-13, 25) == -25 && snap_to_tick(-37, 25) == -25);
    assert(snap_to_tick(-38, 25) == -50 && snap_to_tick(-501, 1) == -501);
}

void opening_book() {
    Market m;
    m.gen->initialize(0);
    for (OrderBook* b : {&m.es(), &m.cl()}) {
        assert(b->resting_orders() == 40);
        const Price tick = b->rules().tick;
        const Price mid = b == &m.es() ? kEsAnchor : kClAnchor;
        assert(b->best_bid() == mid - tick && b->best_ask() == mid + tick);
        for (Price level = 1; level <= 10; ++level) {
            assert(b->depth_at(Side::Buy, mid - level * tick) >= 2);   // 2 orders of 1-5 lots
            assert(b->depth_at(Side::Sell, mid + level * tick) <= 10);
        }
        assert(!b->depth_at(Side::Buy, mid - 11 * tick));
    }
    assert(m.gen->live_orders(lab::kES) == 40 && m.actions.size() == 80);
}

void deterministic_by_seed() {
    GeneratorConfig a_cfg;
    a_cfg.seed = 42;
    Market a(a_cfg), b(a_cfg);
    a.gen->initialize(0); b.gen->initialize(0);
    a.run(20'000); b.run(20'000);
    assert(a.actions.size() == b.actions.size() && a.actions.size() > 80);
    for (std::size_t i = 0; i < a.actions.size(); ++i) assert(same(a.actions[i], b.actions[i]));
    assert(a.es().best_bid() == b.es().best_bid() && a.cl().best_ask() == b.cl().best_ask());

    GeneratorConfig other = a_cfg;
    other.seed = 43;
    Market c(other);
    c.gen->initialize(0);
    c.run(20'000);
    bool differs = c.actions.size() != a.actions.size();
    for (std::size_t i = 0; !differs && i < a.actions.size(); ++i) differs = !same(a.actions[i], c.actions[i]);
    assert(differs);
}

// Removing CL must not change ES's path: streams are per instrument and per factor group.
void streams_are_independent() {
    Market both, es_only({}, false);
    both.gen->initialize(0); es_only.gen->initialize(0);
    both.run(10'000); es_only.run(10'000);
    std::vector<GeneratorAction> es_both;
    for (const auto& a : both.actions) if (a.instrument == lab::kES) es_both.push_back(a);
    assert(es_both.size() == es_only.actions.size());
    for (std::size_t i = 0; i < es_both.size(); ++i) assert(same(es_both[i], es_only.actions[i]));
}

void population_bounded_book_uncrossed_factor_reverts() {
    Market m;
    m.gen->initialize(0);
    std::size_t adds = 0, cancels = 0, marketables = 0, traded = 0;
    for (int i = 1; i <= 50'000; ++i) {
        m.gen->step(i * kMs);
        assert(m.gen->live_orders(lab::kES) <= 40 && m.gen->live_orders(lab::kCL) <= 40);
        for (OrderBook* b : {&m.es(), &m.cl()}) {
            const auto bb = b->best_bid(), ba = b->best_ask();
            assert(!bb || !ba || *bb < *ba);
        }
        // 100 ES ticks = 25 points; mean reversion keeps the factor well inside that.
        assert(std::abs(m.gen->factor(lab::kES) - kEsAnchor) < 100 * 25);
        assert(std::abs(m.gen->factor(lab::kCL) - kClAnchor) < 100 * 1);
    }
    for (const auto& a : m.actions) {
        if (a.kind == GeneratorAction::Kind::Add) {
            ++adds;
            assert(a.filled == 0);  // passive additions never trade
        } else if (a.kind == GeneratorAction::Kind::Cancel) ++cancels;
        else { ++marketables; traded += static_cast<std::size_t>(a.filled); }
    }
    // Rates near 10% / 5%(+replacements) / 2% of 100,000 instrument-steps.
    assert(adds > 9'000 && adds < 11'000 + 80);
    assert(cancels > 4'000);
    assert(marketables > 1'500 && marketables < 2'500 && traded > 0);
    assert(m.es().resting_orders() > 10);  // replenishment keeps liquidity alive
}

void client_order_gets_background_fill() {
    Market m;
    m.gen->initialize(0);
    auto& gw = m.equity->gateway;
    std::uint64_t seq = 1;
    auto frame = [&](Body b, bool sequenced) {
        return encode({Header{lab::kDefaultRunId, 1, sequenced ? seq++ : 0, lab::kEquitySegment}, std::move(b)});
    };
    gw.on_frame(frame(Connect{lab::kClientAccount}, false), 0);
    Id128 id{}; id[0] = 7;
    // Join the best bid: background sellers that hit it will fill us.
    const auto r = gw.on_frame(frame(NewOrder{id, lab::kES, Side::Buy, Tif::Day, *m.es().best_bid(), 1}, true), 0);
    assert(std::get<ExecutionReport>(decode(r[0]).message.body).exec_type == ExecType::New);
    for (int i = 1; i <= 50'000 && m.delivered.empty(); ++i) m.gen->step(i * kMs);
    assert(!m.delivered.empty());
    const auto t = std::get<ExecutionReport>(decode(m.delivered[0]).message.body);
    assert(t.exec_type == ExecType::Trade && t.client_order_id == id && t.state == OrderState::Filled);
}

void capacity_fails_run_and_bad_config_rejected() {
    GeneratorConfig small;
    small.max_resting = 30;
    Market m(small);
    bool threw = false;
    try { m.gen->initialize(0); } catch (const GeneratorCapacityError&) { threw = true; }
    assert(threw);

    GeneratorConfig bad;
    bad.add_bp = 9'000;
    bad.cancel_bp = 2'000;
    threw = false;
    try { Market x(bad); } catch (const std::invalid_argument&) { threw = true; }
    assert(threw);
}

}  // namespace

int main() {
    rounding_policies();
    opening_book();
    deterministic_by_seed();
    streams_are_independent();
    population_bounded_book_uncrossed_factor_reverts();
    client_order_gets_background_fill();
    capacity_fails_run_and_bad_config_rejected();
    std::puts("background_generator_test: all passed");
    return 0;
}
