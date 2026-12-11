"""Independent ledger/risk oracle (docs/specs/ledger-risk.md §17).

Expected values are computed here with fractions.Fraction, explicit integer ties-to-even
rounding and exhaustive enumeration of every legal native fill state. The C++ probe is only
asked to evaluate the same cases with production code; this module never imports or calls
production reducers and never reads production output as an expectation.

Ownership: test tooling for the ledger-risk workstream. Requires ATLAS_BUILD pointing at a
build tree containing ledger-risk-probe; the test fails (not skips) if it is missing.
"""
import itertools
import json
import os
import pathlib
import random
import subprocess
import tempfile
import unittest
from fractions import Fraction

LAB_CL_MARGIN = Fraction(5000)  # ledger-risk §4.2: USD 5,000 per CL-equivalent lot
CENT = Fraction(1, 100)


def round_half_even(value, step):
    """Round a Fraction to a multiple of step, nearest with ties to even (no floats)."""
    units = value / step
    floor = units.numerator // units.denominator
    remainder = units - floor
    if remainder > Fraction(1, 2) or (remainder == Fraction(1, 2) and floor % 2 == 1):
        floor += 1
    return floor * step


def broker_fee(steps):
    """LAB fee policy 2: F(0)=0, F(q)=round_cent(max(0.01, 0.005*q*0.001))."""
    if steps == 0:
        return Fraction(0)
    return round_half_even(max(CENT, Fraction(5, 1000) * steps * Fraction(1, 1000)), CENT)


def cumulative_fills(fills, side_sign=-1):
    """Cumulative-consideration cent rounding per child (§4.4), returning per-fill rows."""
    carry, rows, cumulative = Fraction(0), [], 0
    for steps, price in fills:
        value = Fraction(steps, 1000) * price
        posted = round_half_even(carry + value, CENT) - round_half_even(carry, CENT)
        carry += value
        cumulative += steps
        rows.append({'steps': steps, 'price': price, 'exact': side_sign * value,
                     'posted': side_sign * posted, 'fee': broker_fee(cumulative)})
    return rows


def lifetime_consumed(head_debits, bust):
    """Lifetime cash consumed after each head of one lineage (ledger-risk §9.2).

    Consumption is the running sum of positive increments between successive head debits,
    starting from a zero debit before the original: an upward step from the CURRENT head
    consumes its increment, a downward step consumes nothing and restores nothing, and a bust
    (head debit becomes zero) keeps everything already consumed. Returns one value per head,
    plus one more for the bust when requested.
    """
    consumed, previous, out = Fraction(0), Fraction(0), []
    heads = list(head_debits) + ([Fraction(0)] if bust else [])
    for debit in heads:
        consumed += max(Fraction(0), debit - previous)
        previous = debit
        out.append(consumed)
    return out


def pair(value):
    """Fraction -> [numerator, denominator] for the probe's JSON input."""
    return [value.numerator, value.denominator]


def parse(text):
    """Parse the probe's exact 'n/d' text."""
    n, d = text.split('/')
    return Fraction(int(n), int(d))


def support_case(rng):
    """Random small universe: positions, independent children and linear rows."""
    instruments = [1, 2, 3]
    positions = [[i, rng.randint(-3, 3)] for i in instruments if rng.random() < 0.7]
    children = []
    for _ in range(rng.randint(1, 3)):
        if rng.random() < 0.3:
            # Correlated native strategy child: one fill fraction moves two leaves together.
            k = rng.randint(1, 3) * rng.choice([-1, 1])
            children.append([[1, k], [2, -2 * k]])
        else:
            children.append([[rng.choice(instruments), rng.randint(-4, 4) or 1]])
    rows = []
    for n in range(2):
        coef = [[i, rng.randint(-3, 3), rng.choice([1, 2, 3])] for i in instruments]
        rows.append({'id': f'row{n}', 'coef': coef, 'pos': [rng.randint(0, 9), 1],
                     'neg': [rng.randint(0, 9), 1]})
    return {'positions': positions, 'children': children, 'rows': rows}


def enumerate_states(case):
    """Every reachable position vector: each child fills k of its |steps| independently."""
    base = {i: s for i, s in case['positions']}
    ranges = []
    for child in case['children']:
        magnitude = max(abs(s) for _, s in child)
        unit = {i: Fraction(s, magnitude) for i, s in child}
        ranges.append([(k, unit) for k in range(magnitude + 1)])
    for choice in itertools.product(*ranges):
        state = dict(base)
        for k, unit in choice:
            for i, u in unit.items():
                state[i] = state.get(i, 0) + k * u
        yield state


class LedgerRiskOracle(unittest.TestCase):
    """Compare production probe output with independent exact expectations."""

    @classmethod
    def setUpClass(cls):
        """Generate cases, run the probe once, and keep its parsed output."""
        build = os.environ.get('ATLAS_BUILD')
        if not build:
            raise unittest.SkipTest('ATLAS_BUILD is required to locate ledger-risk-probe')
        probe = pathlib.Path(build) / 'ledger-risk-probe'
        if not probe.exists():
            raise AssertionError(f'missing probe {probe}')
        rng = random.Random(173)  # deterministic independent seed
        cls.support = [support_case(rng) for _ in range(200)]
        # Example G as a fixed case: +10 and -10 children, limits +/-6.
        cls.support.append({'positions': [], 'children': [[[1, 10]], [[1, -10]]],
                            'rows': [{'id': 'G', 'coef': [[1, 1, 1]], 'pos': [6, 1], 'neg': [6, 1]}]})
        # Example G margin: +5 held, two independent sell-6 children.
        cls.support.append({'positions': [[1, 5]], 'children': [[[1, -6]], [[1, -6]]], 'rows': []})
        d_fills = [(1, Fraction(25)), (1, Fraction(25))]
        varying = [(1000, Fraction(2501, 100)), (333, Fraction(2499, 100)), (1, Fraction(2503, 100)),
                   (666, Fraction(2500, 100))]
        cls.broker = [('D', 1000, 2500, cumulative_fills(d_fills)),
                      ('VARYING', 2000, 2510, cumulative_fills(varying))]
        # Deliberately wrong per-fill rounding: the second row posts -0.02 instead of -0.03.
        wrong = cumulative_fills(d_fills)
        wrong[1]['posted'] = Fraction(-2, 100)
        cls.broker.append(('PER_FILL', 1000, 2500, wrong))
        # Correction chains on a 4-share buy (prices in USD). The 50.00 order limit bounds the hold;
        # corrected heads are authoritative facts and are not limited by it.
        # The $100 -> $200 -> $110 -> $180 chain (25, 50, 27.50, 45 per share) separates the
        # cumulative-incremental rule (270) from the former high-water rule (200).
        cls.chains = [
            {'prices': [Fraction(25), Fraction(50), Fraction(2750, 100)], 'bust': True},
            {'prices': [Fraction(25), Fraction(20)], 'bust': False},
            {'prices': [Fraction(25), Fraction(30), Fraction(26), Fraction(40), Fraction(2501, 100)],
             'bust': True},
            {'prices': [Fraction(25), Fraction(50), Fraction(2750, 100), Fraction(45)],
             'bust': False},
            {'prices': [Fraction(25), Fraction(50), Fraction(2750, 100), Fraction(45)],
             'bust': True, 'duplicates': True},
            {'prices': [Fraction(25), Fraction(50)], 'bust': True},
        ]
        payload = {'chains': [{'limit_coefficient': 5000, 'prices': [pair(p) for p in c['prices']],
                               'bust': c['bust'], 'duplicates': c.get('duplicates', False)}
                              for c in cls.chains],
                   'support': cls.support, 'broker': [
            {'order_steps': steps, 'limit_coefficient': limit, 'fills': [
                {'steps': row['steps'], 'price': pair(row['price']), 'exact': pair(row['exact']),
                 'posted': pair(row['posted']),
                 'fee_coefficient': int(row['fee'] * 100_000_000)} for row in rows]}
            for _, steps, limit, rows in cls.broker]}
        with tempfile.NamedTemporaryFile('w', suffix='.json', delete=False) as handle:
            json.dump(payload, handle)
            path = handle.name
        try:
            result = subprocess.run([str(probe), path], capture_output=True, text=True, check=True)
        finally:
            os.unlink(path)
        cls.output = json.loads(result.stdout)

    def test_linear_support_bounds_equal_exhaustive_extrema(self):
        """LR-13: both-sign support bounds equal the exact extrema over all fill states."""
        for case, got in zip(self.support, self.output['support']):
            states = list(enumerate_states(case))
            for row, result in zip(case['rows'], got.get('rows', [])):
                coef = {i: Fraction(n, d) for i, n, d in row['coef']}
                values = [sum(coef.get(i, 0) * s for i, s in state.items()) for state in states]
                self.assertEqual(parse(result['upper']), max(values), case)
                self.assertEqual(parse(result['lower']), min(values), case)

    def test_interval_margin_is_exact_or_conservative(self):
        """LR-13: interval margin equals the worst state for single-leaf universes, else bounds it."""
        for case, got in zip(self.support, self.output['support']):
            worst = max(sum(LAB_CL_MARGIN * abs(s) for s in state.values())
                        for state in enumerate_states(case))
            margin = parse(got['margin_upper'])
            self.assertGreaterEqual(margin, worst, case)
            if all(len(child) == 1 for child in case['children']):
                self.assertEqual(margin, worst, case)

    def test_example_g_values(self):
        """Worked example G: support [-10, 10] refuses limits +/-6; margin uses 7 lots."""
        g_rows, g_margin = self.output['support'][-2], self.output['support'][-1]
        self.assertEqual(parse(g_rows['rows'][0]['upper']), 10)
        self.assertEqual(parse(g_rows['rows'][0]['lower']), -10)
        self.assertEqual(g_rows['violations'].count('STRESS_LIMIT'), 2)
        self.assertEqual(parse(g_margin['margin_upper']), 7 * LAB_CL_MARGIN)

    def test_example_d_cumulative_cents_and_fees(self):
        """Worked example D: -0.02 then -0.03, residuals -0.005/+0.005, fees 0.01 then 0."""
        rows = cumulative_fills([(1, Fraction(25)), (1, Fraction(25))])
        self.assertEqual([r['posted'] for r in rows], [Fraction(-2, 100), Fraction(-3, 100)])
        self.assertEqual([r['exact'] - r['posted'] for r in rows],
                         [Fraction(-5, 1000), Fraction(5, 1000)])
        self.assertEqual([broker_fee(2000), broker_fee(3000), broker_fee(5000)],
                         [CENT, 2 * CENT, 2 * CENT])
        got = self.output['broker'][0]
        self.assertEqual(got['outcomes'], [1, 1])  # applied, applied
        b0 = Fraction(1_000_000)
        self.assertEqual(parse(got['final']['cash']), b0 - Fraction(5, 100) - CENT)
        self.assertEqual(parse(got['final']['residual']), 0)
        # One-share hold: 25 debit + F(1000) 0.01 fee bound + one cent allowance.
        self.assertEqual(parse(got['after_reserve']['held_debit']), 25)
        self.assertEqual(parse(got['after_reserve']['held_fees']), CENT)
        self.assertEqual(parse(got['after_reserve']['allowance']), CENT)

    def test_varying_price_cumulative_settlement(self):
        """LR-07: varying-price partial fills post cumulative cents; cash matches the oracle."""
        rows = self.broker[1][3]
        got = self.output['broker'][1]
        self.assertEqual(got['outcomes'], [1] * len(rows))
        posted = sum(r['posted'] for r in rows)
        exact = sum(r['exact'] for r in rows)
        self.assertEqual(posted, -round_half_even(-exact, CENT))  # rounds once per child
        self.assertLessEqual(abs(exact - posted), Fraction(1, 200))
        self.assertEqual(parse(got['final']['cash']), Fraction(1_000_000) + posted - rows[-1]['fee'])

    def test_per_fill_rounding_is_quarantined(self):
        """A settlement independently rounded per fill is refused into quarantine."""
        got = self.output['broker'][2]
        self.assertEqual(got['outcomes'], [1, 3])  # applied, quarantined
        self.assertEqual(parse(got['final']['cash']), Fraction(1_000_000) - Fraction(2, 100) - CENT)

    def test_lifetime_cash_is_cumulative_positive_incremental_debit(self):
        """Finding 2: lifetime cash = sum of upward head steps per lineage (never refunded)."""
        fee = broker_fee(4000)  # 0.005 * 4 = 0.02 >= 0.01 minimum
        self.assertEqual(fee, Fraction(2, 100))
        for chain, got in zip(self.chains, self.output['chains']):
            debits = [4 * p for p in chain['prices']]
            expected_lifetime = lifetime_consumed(debits, chain['bust'])
            expected_cash = [Fraction(1_000_000) - d - fee for d in debits]
            if chain['bust']:
                expected_cash.append(Fraction(1_000_000) - fee)  # fee retained, debit restored
            self.assertEqual([parse(s['lifetime_debits']) for s in got['steps']], expected_lifetime)
            self.assertEqual([parse(s['cash']) for s in got['steps']], expected_cash)

    def test_lifetime_cash_worked_chains(self):
        """Hand-computed lifetime values for the named chains, independent of the helper."""
        steps = [[parse(s['lifetime_debits']) for s in got['steps']]
                 for got in self.output['chains']]
        # 100 -> 200 -> 110, bust: 100, +100, +0, bust keeps 200.
        self.assertEqual(steps[0], [100, 200, 200, 200])
        # 100 -> 80: a pure decrease consumes the original 100 only.
        self.assertEqual(steps[1], [100, 100])
        # 100 -> 120 -> 104 -> 160 -> 100.04, bust: 100, +20, +0, +56, +0, +0.
        self.assertEqual(steps[2], [100, 120, 120, 176, 176, 176])
        # 100 -> 200 -> 110 -> 180: 100 + 100 + 0 + 70 = 270 (the high-water rule said 200).
        self.assertEqual(steps[3], [100, 200, 200, 270])
        # Same chain with every correction replayed, then busted: duplicates and bust add 0.
        self.assertEqual(steps[4], [100, 200, 200, 270, 270])
        # 100 -> 200, bust: the bust keeps the 200 already consumed.
        self.assertEqual(steps[5], [100, 200, 200])

    def test_duplicate_correction_replay_changes_nothing(self):
        """A replayed correction association is a no-op: no revision, no lifetime movement."""
        chain, got = self.chains[4], self.output['chains'][4]
        self.assertTrue(chain['duplicates'])
        replayed = [s for s in got['steps'] if 'duplicate_revision_delta' in s]
        self.assertEqual(len(replayed), len(chain['prices']) - 1)
        self.assertEqual([s['duplicate_revision_delta'] for s in replayed], [0, 0, 0])

    def test_example_a_futures(self):
        """Worked example A: capacity 974,995; cash 999,995 after fills; bust retains fees."""
        a = self.output['example_a']
        self.assertEqual(parse(a['after_reserve']['available']), Fraction(1_000_000) - 5 - 25_000)
        self.assertEqual(parse(a['after_fills']['cash']), Fraction(999_995))
        self.assertEqual(parse(a['after_fills']['fees']), 5)
        self.assertEqual(parse(a['after_bust']['cash']), Fraction(999_995))
        self.assertEqual(parse(a['after_bust']['fees']), 5)
        self.assertEqual(a['position'], 3)
        self.assertEqual(parse(a['confirmed']), 3)
        self.assertEqual(parse(a['historical']), 5)


if __name__ == '__main__':
    unittest.main()
