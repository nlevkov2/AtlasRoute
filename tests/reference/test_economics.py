"""Master-prescribed golden financial values checked with independent exact algebra.

These are arithmetic/metadata fixtures only; no scheduler, allocator, matcher or
ledger behavior is claimed by calculating their expected financial consequences.
"""
import json
import pathlib
import unittest
from fractions import Fraction
from decimal import Decimal, ROUND_HALF_EVEN

BASE = pathlib.Path(__file__).resolve().parents[2]/'scenarios/foundations'


def f(record):
    """Read a whole-unit fixture fraction without C++ normalization code."""
    return Fraction(int(record['n']), int(record['d']))


class Economics(unittest.TestCase):
    """Preserve denomination, strategy, FX, fund and schedule golden values."""

    def test_worked_values(self):
        """Recompute expected master examples independently of generated expected arrays."""
        cases = {v['name']: v for v in json.loads((BASE/'fixtures.json').read_bytes())['cases']}
        expected = {
            'NANO_27_FRICTION': [2*Fraction(30,100)+7*Fraction(5,100)],
            'NANO_127_FRICTION': [Fraction(260,100)+2*Fraction(30,100)+7*Fraction(5,100)],
            'SA_THREE_AVERAGE': [Fraction(70+71+72,3)], 'GD_GROUPS': [Fraction(4-2), Fraction(4+2)],
            'INVERTED_FX': [1/Fraction(7400,10000)], 'CAD_SETTLEMENT': [2*100000*Fraction(7400,10000)],
            'FUND_PROGRESS': [Fraction(27,2)*Fraction(2,100)],
            'FUND_UNCERTAINTY': [Fraction(27,2)*Fraction(18,1000), Fraction(27,2)*Fraction(22,1000)],
            'TWAP_CUMULATIVE': [Fraction(27*k//4) for k in range(1,5)],
            'STATIC_VWAP_RELEASES': [Fraction(2),Fraction(6),Fraction(10),Fraction(9)],
            'WHOLE_QUOTE_UNITS': [Fraction(700025,100)],
            'NEGATIVE_DISPLAY': [Fraction(-1001,100),Fraction(-10)]}
        self.assertEqual(set(cases), set(expected))
        for name, result in expected.items():
            self.assertEqual([f(v) for v in cases[name]['expected']], result, name)
        self.assertGreater(Fraction(297,1000)-Fraction(27,100), Fraction(1,100))

    def test_catalog_economics(self):
        """Check literal economics, original leg order, fund holdings and independent classes."""
        catalog = json.loads((BASE/'catalog.json').read_bytes())
        instruments = {v['aliases'][0]: v for v in catalog['instruments']}
        for name, multiplier, margin, tick in [('ES',50,10000,Fraction(1,4)), ('MES',5,1000,Fraction(1,4)), ('NES',Fraction(1,2),100,Fraction(1,2))]:
            item = instruments['LAB:'+name+':DEC26']
            self.assertEqual(f(item['multiplier']), multiplier)
            self.assertEqual(Decimal(item['admission']['margin']['amount']), margin)
            self.assertEqual(f(item['pricing']['bands'][0]['step']), tick)
            self.assertNotIn('source_implied_eligibility', item)
            self.assertFalse(item['lab_implied_eligibility'])
        for alias,size in [('LAB:EUR_USD:TRIANGLE',125000),('LAB:USD_CAD:TRIANGLE',100000)]:
            item=instruments[alias]
            policy=next(q for q in catalog['quotes'] if q['id']==item['quote_policy'])['parameters']
            self.assertEqual(f(policy['contract_size']),size)
            self.assertEqual(f(policy['report_step']),1)
            self.assertEqual(policy['minimum_spot_quantity'],'1000')
            self.assertEqual(policy['residual_cancel_threshold'],'1000')
            self.assertEqual(item['pricing']['scale'],8)
        expected_stages={'F':['FIFO'],'A':['TOP','PRO_RATA','FIFO'],'C':['PRO_RATA','FIFO'],'O':['TOP','THRESHOLD_PRO_RATA','FIFO'],'T':['LMM','FIFO'],'S':['TOP','LMM','FIFO'],'Q':['TOP','LMM','THRESHOLD_PRO_RATA','FIFO'],'K':['TOP','LMM','SPLIT','PRO_RATA','LEVELING','FIFO']}
        for policy in catalog['matching']:
            self.assertEqual([s['stage'] for s in policy['stages']],expected_stages[policy['algorithm']])
        gd=instruments['LAB:GD:OPTIONS']
        self.assertEqual([g['leg_ordinals'] for g in gd['groups']],[[0,1,2],[3,4,5]])
        self.assertEqual([f(g['divisor']) for g in gd['groups']],[3,3])
        fund = instruments['LAB:OIL_FUND']
        self.assertEqual(f(fund['quantity']['step']), Fraction(1,1000))
        self.assertEqual(f(fund['pricing']['bands'][0]['step']), Fraction(1,100))
        h = json.loads((BASE/'holdings-scenarios.json').read_bytes())
        holdings = h['holdings'][0]
        self.assertEqual([int(v['signed_contract_ratio']) for v in holdings['holdings']], [200,100])
        self.assertEqual(int(holdings['shares_outstanding']),1000000)
        self.assertEqual(Decimal(holdings['nav']['amount']),25000000)
        sub = h['substitutions'][0]
        self.assertEqual([f(v) for v in sub['nominal']], [Fraction(1,5000), Fraction(1,10000)])
        self.assertEqual([[f(v) for v in row] for row in sub['scenarios']], [[Fraction(1,5000), Fraction(1,10000)], [Fraction(21,100000), Fraction(9,100000)], [Fraction(19,100000),Fraction(11,100000)]])
        self.assertEqual(f(sub['nominal_progress']),Fraction(3,10000))
        self.assertEqual(len(instruments['LAB:SA:TWENTY_SIX']['legs']),26)
        self.assertEqual([int(v['signed_contract_ratio']) for v in instruments['LAB:BF:LAB']['legs']], [1,-2,1])
        fees = json.loads((BASE/'fees-margin.json').read_bytes())['fees'][1]
        for shares in [Decimal('0.001'), Decimal('1'),Decimal('13.5'),Decimal('100')]:
            exact = max(Decimal('0.01'),Decimal('0.005')*shares)
            posted = exact.quantize(Decimal('0.01'),rounding=ROUND_HALF_EVEN)
            self.assertGreaterEqual(posted,Decimal('0.01'))
        self.assertEqual(f(fees['per_unit']),Fraction(5,1000))
        configuration = json.loads((BASE/'configuration.json').read_bytes())
        for side in ['authoritative','client']:
            self.assertEqual(configuration[side]['futures_cash']['amount'],'1000000')
            self.assertEqual(configuration[side]['broker_cash']['amount'],'1000000')
            self.assertEqual(configuration[side]['positions'],[])
        self.assertEqual(configuration['account_limits']['margin_cap']['amount'],'250000')


if __name__ == '__main__':
    unittest.main()
