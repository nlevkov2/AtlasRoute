"""Independent reference for marketlab::allocate (spec §9.4 allocation stages).

Written from the spec text in exact integer/Fraction arithmetic, not ported from the C++.
Run with no arguments to regenerate tests/reference/allocation_cases.txt:
    python3 tests/reference/allocation.py > tests/reference/allocation_cases.txt
Line format:
  profile lot quantity n qty*n top_index top_used*n maker*n quantum*n -> alloc*n
top_index -1 = no TOP order; maker is 0 for none, else the LMM's number; quantum is the order's own
legal bundle (an implied source slice may need more than one lot); allocations are order totals.
"""
from fractions import Fraction
import math
import random

LMM = {1: Fraction(1, 20), 2: Fraction(3, 50)}
PROFILES = {
    # name: (top, lmm, fifo share, pro_rata, threshold_lots, leveling)
    'F': (False, False, 0, False, 0, False),
    'C': (False, False, 0, True, 0, False),
    'A': (True, False, 0, True, 0, False),
    'O5': (True, False, 0, True, 5, False),
    'K': (True, True, Fraction(2, 5), True, 0, True),
    'T': (False, True, 0, False, 0, False),
    'S': (True, True, 0, False, 0, False),
    'Q5': (True, True, 0, True, 5, False),
}
TOP_MIN_LOTS, TOP_CAP_LOTS, PRO_RATA_MIN_LOTS = 3, 40, 2


def allocate(profile, lot, quantity, sizes, top_index=-1, top_used=None, makers=None, quanta=None):
    top, lmm, fifo_share, pro_rata, threshold, leveling = PROFILES[profile]
    n = len(sizes)
    top_used, makers, quanta = top_used or [0] * n, makers or [0] * n, quanta or [lot] * n
    have = list(sizes)                 # what each order can still receive
    got = [0] * n
    budget = (quantity // lot) * lot   # only whole lots are allocated

    def take(i, amount):
        nonlocal budget
        assert 0 <= amount <= min(have[i], budget) and amount % quanta[i] == 0
        have[i] -= amount; got[i] += amount; budget -= amount

    def time_priority(limit):
        for i in range(n):
            amount = min(limit, have[i]) // quanta[i] * quanta[i]
            take(i, amount)
            limit -= amount

    if top and top_index >= 0 and sizes[top_index] >= TOP_MIN_LOTS * lot:
        room = max(0, TOP_CAP_LOTS * lot - top_used[top_index])
        take(top_index, min(budget, have[top_index], room))

    if lmm and budget > 0:
        stage = budget
        present = list(dict.fromkeys(m for m in makers if m))   # by their earliest order
        for m in present:
            entitled = max(1, math.floor(stage // lot * LMM[m])) * lot
            for i in range(n):
                if makers[i] == m:
                    amount = min(entitled, have[i], budget)
                    take(i, amount)
                    entitled -= amount

    if fifo_share and budget > 0:
        time_priority(min(math.ceil(budget // lot * fifo_share) * lot, budget))

    zero = []
    if pro_rata and budget > 0:
        members = [i for i in range(n) if have[i] > 0 and have[i] >= threshold * lot]
        denominator = sum(have[i] for i in members)
        stage = budget
        shares = {}
        for i in members:
            raw = math.floor(Fraction(stage * have[i], denominator))
            amount = min(raw // quanta[i] * quanta[i], have[i])
            shares[i] = 0 if amount < PRO_RATA_MIN_LOTS * lot else amount
        for i in members:              # all shares are computed on the stage's starting sizes
            if shares[i] == 0:
                zero.append(i)
            take(i, shares[i])

    if leveling and budget > 0:
        for i in sorted(zero, key=lambda k: (-have[k], k)):
            if budget < lot:
                break
            if have[i] >= lot and quanta[i] == lot:
                take(i, lot)

    time_priority(budget)
    return got


def cases():
    rng = random.Random(20261130)
    fixed = [
        ('C', 1, 25, [10, 20, 30, 40], -1, None, None),
        ('C', 1, 10, [1, 1, 98], -1, None, None),
        ('A', 1, 12, [5, 10, 20], 1, None, None),
        ('A', 1, 12, [5, 2, 20], 1, None, None),       # TOP below 3 lots: no TOP stage
        ('A', 1, 50, [10, 50], 1, None, None),         # TOP capped at 40
        ('K', 1, 25, [10, 20, 30, 40], -1, None, None),
        ('K', 1, 10, [10, 1, 1, 50], -1, None, None),  # leveling
        ('O5', 1, 20, [4, 10, 30], -1, None, None),    # 4-lot order excluded from pro-rata
        ('C', 5, 50, [25, 75], -1, None, None),        # lot quanta
        ('C', 5, 52, [25, 75], -1, None, None),        # quantity not a whole lot: 50 allocated
        ('F', 1, 7, [3, 3, 3], -1, None, None),
        ('K', 1, 200, [10, 20], -1, None, None),       # more than the level
        ('T', 1, 100, [50, 50, 50], -1, [0, 1, 2], None),   # 5 and 6 lots, then FIFO
        ('T', 1, 1, [50, 50, 50], -1, [0, 2, 1], None),     # one lot: the earlier LMM only
        ('T', 1, 100, [50, 2, 50], -1, [0, 1, 1], None),    # one LMM across two orders
        ('S', 1, 50, [10, 45, 20], 1, [0, 0, 1], None),     # LMM share of what TOP left
        ('C', 1, 7, [10, 10], -1, None, [1, 2]),            # two-lot bundle, odd aggressor
        ('K', 1, 3, [1, 10], -1, None, [1, 2]),             # bundle skipped by leveling
        ('C', 1, 1, [10], -1, None, [2]),                   # nothing legal
    ]
    for p, lot, q, sizes, top, makers, quanta in fixed:
        n = len(sizes)
        yield p, lot, q, sizes, top, [0] * n, makers or [0] * n, [lot * g for g in quanta or [1] * n]
    for _ in range(800):
        p = rng.choice(sorted(PROFILES))
        lot = rng.choice([1, 1, 1, 2, 5])
        n = rng.randint(1, 8)
        quanta = [lot] * n
        for i in range(rng.randint(0, n) if rng.random() < 0.5 else n, n):
            quanta[i] = lot * rng.randint(1, 3)         # implied slices follow the direct orders
        sizes = [g * rng.randint(1, 60 * lot // g) for g in quanta]
        q = rng.randint(0, rng.choice([8, sum(sizes) + 20]))
        direct = [i for i in range(n) if quanta[i] == lot]
        top = rng.choice(direct) if direct and rng.random() < 0.5 else -1
        used = [lot * rng.randint(0, 45) if i == top else 0 for i in range(n)]
        makers = [rng.choice([0, 0, 1, 2]) if i in direct else 0 for i in range(n)]
        yield p, lot, q, sizes, top, used, makers, quanta


if __name__ == '__main__':
    for p, lot, q, sizes, top, used, makers, quanta in cases():
        got = allocate(p, lot, q, sizes, top, used, makers, quanta)
        assert sum(got) <= q and (set(quanta) != {lot} or
                                  sum(got) == min((q // lot) * lot, sum(sizes)))
        print(p, lot, q, len(sizes), *sizes, top, *used, *makers, *quanta, '->', *got)
