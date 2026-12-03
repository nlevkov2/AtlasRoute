"""Independent reference for marketlab::SegmentEngine implied matching (spec §8.4, §9.4, §9.5).

Written from the spec text, not ported from the C++. Routes are exposure vectors found by solving
the exposure identity, prices are cash per target lot in Fractions, and matching consumes one bundle
at a time after examining every route. Regenerate the cases with:
    python3 tests/reference/implied.py > tests/reference/implied_cases.txt
Line format:
  policy depth n (slot side price qty)*n  target side limit qty ->
  filled cost_num cost_den  m (rounded_price qty)*m  k (slot side price qty)*k
policy M is F with each strategy quoted in units worth four of a leg's (mixed ticks).
policy F puts direct orders before implied ones at a price. C and K pool the direct level, oldest
first, with non-overlapping implied slices in comparator order, and share it by allocation.py.
side is 1 for buy and -1 for sell; cost is the sum of exact target price times quantity; the prices
are the executions in order, adjacent equal prices merged; the last list is what still rests.
"""
from fractions import Fraction
from itertools import product
from math import ceil, floor, gcd, lcm
import random

from allocation import allocate

# slot: (exposure over A, B, C; cash value of one lot at quote 1; OUT allowed; comparator rank)
UNIVERSE = [
    ((1, 0, 0), 1, None, 0),    # A
    ((0, 1, 0), 1, None, 0),    # B
    ((0, 0, 1), 1, None, 0),    # C
    ((1, -1, 0), 1, True, 1),   # SP  A - B
    ((1, -2, 1), 1, True, 4),   # BF  A - 2B + C
    ((2, -1, 0), 1, True, 6),   # RATIO 2A - B
    ((1, 1, 1), 3, False, 8),   # SA  (A + B + C) / 3
]
TICK = 1
UNITS = {'M': [1, 1, 1, 4, 4, 4, 4]}         # worth of one price unit by slot; others all 1


def single_routes(target):
    """Depth 1: (signed lots by slot, target lots). At most one strategy source, one lot of it."""
    exposure, _, out_allowed, _ = UNIVERSE[target]
    found = []
    if out_allowed is not None:
        return [({j: n for j, n in enumerate(exposure) if n}, 1)]
    for slot, (strategy, _, out, _) in enumerate(UNIVERSE):
        if not out or not strategy[target]:
            continue
        for sign, quantum in product((1, -1), range(1, 4)):
            rest = [quantum * e - sign * s for e, s in zip(exposure, strategy)]
            if rest[target] == 0:              # the strategy alone delivers the target's exposure
                found.append(({slot: sign, **{j: n for j, n in enumerate(rest) if n}}, quantum))
    return found


def routes(target, depth):
    first = single_routes(target)
    if depth == 0:
        return []
    out = {tuple(sorted(r.items())): (r, q, 1) for r, q in first}
    if depth == 2:
        for route, quantum in first:
            slots = list(route)
            for choice in product(*[[None] + single_routes(s) for s in slots]):
                if all(c is None for c in choice):
                    continue
                scale = 1
                for s, c in zip(slots, choice):
                    if c:
                        need = abs(route[s])
                        scale = lcm(scale, c[1] // gcd(c[1], need))
                total, legal = {}, True
                for s, c in zip(slots, choice):
                    lots = scale * route[s]
                    parts = {s: lots} if c is None else {
                        k: v * (lots // c[1]) for k, v in c[0].items()}
                    for k, v in parts.items():
                        legal = legal and k != target and total.get(k, v) * v > 0
                        total[k] = total.get(k, 0) + v
                if legal:
                    out.setdefault(tuple(sorted(total.items())), (total, scale * quantum, 2))
    ranked = []
    for route, quantum, level in out.values():
        for x in range(3):
            assert sum(n * UNIVERSE[s][0][x] for s, n in route.items()) == \
                quantum * UNIVERSE[target][0][x]
        strategies = [s for s in route if UNIVERSE[s][2] is not None]
        expiries = [x for s in route for x in range(3) if UNIVERSE[s][0][x]]
        key = (bool(strategies), min([UNIVERSE[s][3] for s in strategies], default=0),
               min(expiries), -len(route), max(expiries), min(strategies, default=len(UNIVERSE)),
               level, sorted((s, 1 if n > 0 else -1, abs(n)) for s, n in route.items()))
        ranked.append((key, route, quantum))
    return [(r, q) for _, r, q in sorted(ranked, key=lambda x: x[0])]


def bundle(books, target, side, route, quantum, units=(1,) * 7):
    """(shown price, exact price) of one bundle from the best lots, or None."""
    cash = Fraction(0)
    for slot, lots in route.items():
        queue = books[slot][-1 if side * lots > 0 else 1]
        if len(queue) < abs(lots):
            return None
        cash += (1 if lots > 0 else -1) * UNIVERSE[slot][1] * units[slot] * sum(queue[:abs(lots)])
    exact = cash / (quantum * UNIVERSE[target][1] * units[target])
    return (ceil if side > 0 else floor)(exact / TICK) * TICK, exact


def consume(books, side, route):
    for slot, lots in route.items():
        del books[slot][-1 if side * lots > 0 else 1][:abs(lots)]


def pooled_pass(books, target, side, price, left, universe, policy, orders):
    """One allocation pass at `price`. Returns the executions [(shown, exact, qty)]."""
    level = [o for o in orders if o[0] == target and o[1] == -side and o[2] == price and o[3]]
    scratch = [{s: list(q) for s, q in b.items()} for b in books]
    slices = []
    for route, quantum in universe:
        size = 0
        while quantum <= left:
            quote = bundle(scratch, target, side, route, quantum)
            if quote is None or quote[0] != price:
                break
            consume(scratch, side, route)
            size += quantum
        if size:
            slices.append((route, quantum, size))
    got = allocate(policy, 1, left, [o[3] for o in level] + [s[2] for s in slices],
                   quanta=[1] * len(level) + [s[1] for s in slices])
    done = []
    for o, n in zip(level, got):
        o[3] -= n
        del books[target][-side][:n]           # the best level is this one price
        if n:
            done.append((price, Fraction(price), n))
    for (route, quantum, _), n in zip(slices, got[len(level):]):
        for _ in range(n // quantum):
            shown, exact = bundle(books, target, side, route, quantum)
            consume(books, side, route)
            done.append((shown, exact, quantum))
    return done


def match(books, target, side, limit, qty, depth, policy='F', orders=()):
    """books[slot][resting side] = sorted lots, best first. Mutated."""
    universe, left, cost, prints = routes(target, depth), qty, Fraction(0), []
    units = UNITS.get(policy, (1,) * 7)
    while left:
        best = None
        direct = books[target][-side]
        if direct:
            best = (side * direct[0], 0, Fraction(direct[0]), {target: 1}, 1)
        for order, (route, quantum) in enumerate(universe, 1):
            if quantum > left:
                continue
            quote = bundle(books, target, side, route, quantum, units)
            if quote:
                candidate = (side * quote[0], order, quote[1], route, quantum)
                if best is None or candidate[:2] < best[:2]:
                    best = candidate
        if best is None or best[0] > side * limit:
            break
        price, order, exact, route, quantum = best
        if policy not in 'FM':
            done = pooled_pass(books, target, side, side * price, left, universe, policy, orders)
        elif order:
            consume(books, side, route)
            done = [(side * price, exact, quantum)]
        else:
            del books[target][-side][:1]
            done = [(side * price, exact, 1)]
        assert done
        for shown, exact, n in done:
            cost += exact * n
            left -= n
            if prints and prints[-1][0] == shown:
                prints[-1][1] += n
            else:
                prints.append([shown, n])
    return qty - left, cost, prints


def cases():
    rng = random.Random(20261202)
    center = [100, 98, 97, 2, 1, 102, 98]
    for n in range(2000):
        policy = 'F' if n < 900 else rng.choice('CK') if n < 1500 else 'M'
        if n == 1500:
            center = [400, 393, 388, 2, 1, 102, 98]
        depth = (1, 2, 1, 0, 2)[n % 5]
        books = [{1: [], -1: []} for _ in UNIVERSE]
        rested = []
        for slot in range(len(UNIVERSE)):
            for side in (1, -1):
                for _ in range(rng.randint(0, 3)):
                    price, qty = center[slot] - side * rng.randint(-1, 4), rng.randint(1, 4)
                    rested.append((slot, side, price, qty))
                    books[slot][side] += [price] * qty
                books[slot][side].sort(reverse=side > 0)
        target, side = rng.randrange(len(UNIVERSE)), rng.choice((1, -1))
        limit, qty = center[target] + side * rng.randint(-2, 8), rng.randint(1, 9)
        yield policy, depth, rested, books, target, side, limit, qty


if __name__ == '__main__':
    for policy, depth, rested, books, target, side, limit, qty in cases():
        filled, cost, prints = match(books, target, side, limit, qty, depth, policy,
                                     [list(o) for o in rested])
        left = []
        for slot, book in enumerate(books):
            for s in (1, -1):
                for price in sorted(set(book[s]), reverse=s > 0):
                    left.append((slot, s, price, book[s].count(price)))
        flat = lambda rows: [v for row in rows for v in row]
        print(policy, depth, len(rested), *flat(rested), target, side, limit, qty, '->', filled,
              cost.numerator, cost.denominator, len(prints), *flat(prints), len(left), *flat(left))
