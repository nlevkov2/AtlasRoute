"""Independent Fraction/Decimal oracle for C++ exact financial primitives.

Expected values come from Python's arbitrary-precision libraries, with no production
arithmetic/control flow imported. Fixed seed and full signed-i64 boundaries make
rejections reproducible, including cancellation that rescues otherwise large terms.
"""
import decimal
import fractions
import os
import pathlib
import random
import subprocess
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
BUILD = pathlib.Path(os.environ.get('ATLAS_BUILD', ROOT / 'build/linux-debug'))
MIN, MAX = -(2**63), 2**63 - 1


def fraction_text(value):
    """Apply only the public reduced-i64 representational envelope to an exact answer."""
    if not MIN <= value.numerator <= MAX or not 1 <= value.denominator <= MAX:
        return 'ERR:OVERFLOW'
    return f'{value.numerator}/{value.denominator}'


class Arithmetic(unittest.TestCase):
    """Batch thousands of exact reference operations through the non-oracle C++ driver."""

    def run_vectors(self, vectors):
        """Compare one persistent driver's output with independent expected text."""
        result = subprocess.run([str(BUILD / 'numeric-probe')], input='\n'.join(v[0] for v in vectors)+'\n', text=True, capture_output=True, check=True)
        print(f'ORACLE_VECTORS:{len(vectors)}',flush=True)
        lines = result.stdout.splitlines()
        self.assertEqual(len(lines), len(vectors))
        for (operation, expected), observed in zip(vectors, lines):
            self.assertEqual(observed, expected, operation)

    def test_fraction_arithmetic(self):
        """Check boundaries, randomized reduction/cross-cancellation, comparison and overflow."""
        randomizer = random.Random(173)
        pairs = [(MIN, 1), (MAX, 1), (0, 1), (1, MAX), (-MAX, MAX), (MIN, MAX), (MAX, MAX-1), (MIN, 2), (1, 2), (-1, 2)]
        pairs += [(randomizer.randint(-10**12, 10**12), randomizer.randint(1, 10**12)) for _ in range(500)]
        vectors = []
        for i, (an, ad) in enumerate(pairs):
            a = fractions.Fraction(an, ad)
            vectors.append((f'rat|{an}|{ad}', fraction_text(a)))
            choices = pairs[:10] if i < 10 else [pairs[randomizer.randrange(len(pairs))]]
            for bn, bd in choices:
                b = fractions.Fraction(bn, bd)
                for name, answer in [('add', a+b), ('sub', a-b), ('mul', a*b)]:
                    vectors.append((f'{name}|{an}|{ad}|{bn}|{bd}', fraction_text(answer)))
                vectors.append((f'div|{an}|{ad}|{bn}|{bd}', 'ERR:DIVIDE_BY_ZERO' if b == 0 else fraction_text(a/b)))
                vectors.append((f'cmp|{an}|{ad}|{bn}|{bd}', str((a > b)-(a < b))))
        vectors.extend([('rat|1|0', 'ERR:DIVIDE_BY_ZERO'), ('rat|1|-1', 'ERR:DOMAIN'), (f'div|{MIN}|1|-1|1', 'ERR:OVERFLOW')])
        self.run_vectors(vectors)

    def test_signed_rounding(self):
        """Decimal floor/ceiling/ties-even independently cover negative prices and ties."""
        vectors = []
        with decimal.localcontext() as context:
            context.prec = 100
            for n in [MIN, MIN+1, MAX, -101, -15, -5, -3, -1, 0, 1, 3, 5, 15, 101]:
                for d in [1, 2, 4, 10, 100, MAX]:
                    exact = decimal.Decimal(n) / decimal.Decimal(d)
                    for name, mode in [('floor', decimal.ROUND_FLOOR), ('ceil', decimal.ROUND_CEILING), ('even', decimal.ROUND_HALF_EVEN)]:
                        vectors.append((f'{name}|{n}|{d}', str(int(exact.to_integral_value(rounding=mode)))))
        self.run_vectors(vectors)

    def test_variable_ticks(self):
        """Enumerate all legal grid points independently, then choose directional extrema."""
        F=fractions.Fraction
        grids=[(F(-100),F(0),F(0),F(1,4)),(F(0),F(1),F(1,10),F(3,10)),(F(1),F(100),F(0),F(1,2))]
        legal=sorted({origin+k*step for lower,upper,origin,step in grids for k in range(-1000,1001) if lower<=origin+k*step<upper})
        values=[F(-101),F(-100),F(-1,100),F(0),F(1,10),F(99,100),F(1),F(199,2),F(100)]
        randomizer=random.Random(174)
        values += [F(randomizer.randint(-101000,101000),1000) for _ in range(100)]
        vectors=[]
        for value in values:
            below=[x for x in legal if x<=value]
            above=[x for x in legal if x>=value]
            for operation,choices in [('tick-up',above),('tick-down',below)]:
                expected='ERR:DOMAIN' if not choices else fraction_text(min(choices) if operation=='tick-up' else max(choices))
                vectors.append((f'{operation}|{value.numerator}|{value.denominator}',expected))
        self.run_vectors(vectors)

    def test_decimal_grammar_precision_rescale(self):
        """Reject unsupported spelling/precision and preserve the full signed coefficient range."""
        vectors = [('parse|2|-37.10', '-3710'), ('parse|2|7000.25', '700025'), ('parse|2|0.00', '0'),
                   (f'parse|0|{MIN}', str(MIN)), (f'parse|0|{MAX}', str(MAX)), (f'parse|0|{MAX+1}', 'ERR:OVERFLOW'),
                   ('parse|2|1.000', 'ERR:PRECISION'), ('parse|2|-0', 'ERR:PARSE'), ('parse|2|-0.00', 'ERR:PARSE'),
                   ('parse|2|-1|unsigned', 'ERR:DOMAIN'), ('parse|12|0.000000000001', '1'), ('parse|13|1', 'ERR:PRECISION'),
                   ('rescale|-101|2|1', 'ERR:INEXACT'), ('rescale|-100|2|1', '-10'), (f'rescale|{MAX}|0|12', 'ERR:OVERFLOW')]
        for text in ['', '+1', ' 1', '1 ', '01', '.1', '1.', '1e2', 'NaN', 'Infinity', '1,000', '--1', '1.2.3']:
            vectors.append((f'parse|2|{text}', 'ERR:PARSE'))
        for scale in range(13):
            for value in [MIN, MAX, -123, -1, 0, 1, 123]:
                with decimal.localcontext() as context:
                    context.prec = 100
                    text = format(decimal.Decimal(value).scaleb(-scale), 'f')
                canonical = text.rstrip('0').rstrip('.') if '.' in text else text
                vectors.extend([(f'format|{scale}|{value}', canonical), (f'parse|{scale}|{text}', str(value))])
        self.run_vectors(vectors)


if __name__ == '__main__':
    unittest.main()
