"""Independent reference for marketlab::allocate (spec §9.4 allocation stages).

Written from the spec text in exact integer/Fraction arithmetic, not ported from the C++.
Run with no arguments to regenerate tests/reference/allocation_cases.txt:
    python3 tests/reference/allocation.py > tests/reference/allocation_cases.txt
Line format: profile lot quantity n qty_1..qty_n top_index top_used_1..top_used_n -> alloc_1..alloc_n
(top_index -1 = no TOP order; allocations are per-order totals).
"""
from fractions import Fraction
import math
import random

PROFILES = {
    # name: (top, fifo_share_pct, pro_rata, threshold_lots, leveling)
    'F': (False, 0, False, 0, False),
    'C': (False, 0, True, 0, False),
    'A': (True, 0, True, 0, False),
    'O5': (True, 0, True, 5, False),
    'K': (False, 40, True, 0, True),
}
TOP_MIN_LOTS, TOP_CAP_LOTS, PRO_RATA_MIN_LOTS = 3, 40, 2


def allocate(profile, lot, quantity, sizes, top_index, top_used):
    top, fifo_pct, pro_rata, threshold, leveling = PROFILES[profile]
    have = list(sizes)                 # what each order can still receive
    got = [0] * len(sizes)
    budget = (quantity // lot) * lot   # only whole lots are allocated

    def take(i, amount):
        nonlocal budget
        assert amount >= 0 and amount <= have[i] and amount <= budget and amount % lot == 0
        have[i] -= amount; got[i] += amount; budget -= amount

    def time_priority(limit):
        for i in range(len(sizes)):
            if limit <= 0:
                break
            amount = min(limit, have[i])
            take(i, amount)
            limit -= amount

    if top and top_index >= 0 and sizes[top_index] >= TOP_MIN_LOTS * lot:
        room = max(0, TOP_CAP_LOTS * lot - top_used[top_index])
        take(top_index, min(budget, have[top_index], room))

    if fifo_pct and budget > 0:
        share_lots = math.ceil(Fraction(budget // lot * fifo_pct, 100))
        time_priority(min(share_lots * lot, budget))

    zero = []
    if pro_rata and budget > 0:
        members = [i for i in range(len(sizes)) if have[i] > 0 and have[i] >= threshold * lot]
        denominator = sum(have[i] for i in members)
        stage = budget
        shares = {}
        for i in members:
            raw = math.floor(Fraction(stage * have[i], denominator))
            amount = min((raw // lot) * lot, have[i])
            shares[i] = 0 if amount < PRO_RATA_MIN_LOTS * lot else amount
        for i in members:              # all shares are computed on the stage's starting sizes
            if shares[i] == 0:
                zero.append(i)
            take(i, shares[i])

    if leveling and budget > 0:
        for i in sorted(zero, key=lambda k: (-have[k], k)):
            if budget < lot:
                break
            if have[i] >= lot:
                take(i, lot)

    time_priority(budget)
    return got


def cases():
    rng = random.Random(20261130)
    fixed = [
        ('C', 1, 25, [10, 20, 30, 40], -1),
        ('C', 1, 10, [1, 1, 98], -1),
        ('A', 1, 12, [5, 10, 20], 1),
        ('A', 1, 12, [5, 2, 20], 1),       # TOP below 3 lots: no TOP stage
        ('A', 1, 50, [10, 50], 1),         # TOP capped at 40
        ('K', 1, 25, [10, 20, 30, 40], -1),
        ('K', 1, 10, [10, 1, 1, 50], -1),  # leveling
        ('O5', 1, 20, [4, 10, 30], -1),    # 4-lot order excluded from pro-rata
        ('C', 5, 50, [25, 75], -1),        # lot quanta
        ('C', 5, 52, [25, 75], -1),        # quantity not a whole lot: 50 allocated
        ('F', 1, 7, [3, 3, 3], -1),
        ('K', 1, 200, [10, 20], -1),       # more than the level
    ]
    for p, lot, q, sizes, top in fixed:
        yield p, lot, q, sizes, top, [0] * len(sizes)
    for _ in range(400):
        p = rng.choice(sorted(PROFILES))
        lot = rng.choice([1, 1, 1, 2, 5])
        n = rng.randint(1, 8)
        sizes = [lot * rng.randint(1, 60) for _ in range(n)]
        q = rng.randint(0, sum(sizes) + 20)
        top = rng.randrange(n) if rng.random() < 0.5 else -1
        used = [lot * rng.randint(0, 45) if i == top else 0 for i in range(n)]
        yield p, lot, q, sizes, top, used


if __name__ == '__main__':
    for p, lot, q, sizes, top, used in cases():
        got = allocate(p, lot, q, sizes, top, used)
        assert sum(got) == min((q // lot) * lot, sum(sizes))
        print(p, lot, q, len(sizes), *sizes, top, *used, '->', *got)
