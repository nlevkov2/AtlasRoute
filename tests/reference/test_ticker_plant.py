#!/usr/bin/env python3
"""Independent exact-rational oracle for the ticker-plant basic and depth-two vectors.

Purpose (ticker-plant spec 12, 15.1): recompute every expectation in
scenarios/ticker-plant/vectors/*.json from the book inputs with Python ``Fraction``
arithmetic and a hand-entered recipe table taken from the spec's price equations
(6.2), never from the C++ compiler or catalog loader. The C++ ``ticker-replay`` test
runs the same files through the real plant, so agreement is three-way: file, oracle
and implementation.

Rules reproduced here:
* Q = (c + sum_j w_j * Pbar_j) / D, with Pbar the slice-weighted average over the n
  native lots of source j (split levels stay distinct slices).
* A source BUY consumes the RESTING SELL side; a source SELL consumes the RESTING BUY.
* Capacity = min over normalized keys of floor(B / lots_per_bundle); bundles are capped
  by floor(max_order / q) and must reach ceil(min_order / q).
* Display: BUY ceiling, SELL floor on the 0.01 grid. A limit exists only when Q is
  exactly on the grid; otherwise an OUT recipe is OFF_GRID_OUT_ALLOCATION_UNSUPPORTED.
* Friction per bundle = sum leaf signed_lots * 1000 * (price - Pref); IN leaves are
  the consumed sources with transaction signs, OUT leaves are sign*q target lots at Q.
* Depth two (DEEP_CL_DEPTH2_V1, "depth": 2 in a vector): the flattened recipe in DEEP
  is entered by hand from the price equations, not derived by the C++ compiler: recipe
  7 is Q = (P_R + P_M02) / 2 and recipe 47 says one M02 lot costs P_CAL + P_M03, so
  BUY 2 M01 = BUY R + BUY CAL + BUY M03 with Q = (P_R + P_CAL + P_M03) / 2.
"""
import argparse
import itertools
import json
import pathlib
import sys
from fractions import Fraction

TICK = Fraction(1, 100)
MULTIPLIER = 1000
MAX_ORDER, MIN_ORDER = 1000, 1

# recipe: (target, target side, direction, q, divisor, [(source, transaction side, n, weight)])
RECIPES = {
    1: ("SP", "BUY", "IN", 1, 1, [("A", "BUY", 1, 1), ("B", "SELL", 1, -1)]),
    2: ("SD", "BUY", "IN", 1, 1, [("A", "BUY", 1, 1), ("B", "SELL", 1, -1)]),
    3: ("AQ", "BUY", "IN", 1, 1, [("A", "SELL", 1, -1), ("B", "BUY", 1, 1)]),
    4: ("BF", "BUY", "IN", 1, 1, [("A", "BUY", 1, 1), ("B", "SELL", 2, -2), ("C", "BUY", 1, 1)]),
    5: ("CF", "BUY", "IN", 1, 1, [("A", "BUY", 1, 1), ("B", "SELL", 1, -1), ("C", "SELL", 1, -1), ("D", "BUY", 1, 1)]),
    6: ("R", "BUY", "IN", 1, 1, [("A", "BUY", 2, 2), ("B", "SELL", 1, -1)]),
    7: ("A", "BUY", "OUT", 2, 2, [("R", "BUY", 1, 1), ("B", "BUY", 1, 1)]),
    27: ("S23", "BUY", "IN", 1, 1, [("B", "BUY", 1, 1), ("C", "SELL", 1, -1)]),
    28: ("S23", "SELL", "IN", 1, 1, [("B", "SELL", 1, 1), ("C", "BUY", 1, -1)]),
    47: ("B", "BUY", "OUT", 1, 1, [("S23", "BUY", 1, 1), ("C", "BUY", 1, 1)]),
    48: ("B", "SELL", "OUT", 1, 1, [("S23", "SELL", 1, 1), ("C", "SELL", 1, 1)]),
    49: ("C", "BUY", "OUT", 1, 1, [("B", "BUY", 1, 1), ("S23", "SELL", 1, -1)]),
    50: ("C", "SELL", "OUT", 1, 1, [("B", "SELL", 1, 1), ("S23", "BUY", 1, -1)]),
}
# Composed constructions by outer recipe ID (depth two), same tuple layout as RECIPES.
DEEP = {
    7: ("A", "BUY", "OUT", 2, 2, [("R", "BUY", 1, 1), ("S23", "BUY", 1, 1), ("C", "BUY", 1, 1)]),
}
OPPOSITE = {"BUY": "SELL", "SELL": "BUY"}
SIGN = {"BUY": 1, "SELL": -1}


def floor_tick(x):
    return Fraction((x / TICK).__floor__()) * TICK


def ceil_tick(x):
    return Fraction((x / TICK).__ceil__()) * TICK


def labels(levels, n):
    """Every count vector over the resting levels summing to n within level sizes."""
    out = []
    for counts in itertools.product(*[range(0, min(n, lots) + 1) for _, lots in levels]):
        if sum(counts) == n:
            out.append([(price, k) for (price, _), k in zip(levels, counts) if k])
    return out


def evaluate(recipe_id, books, depth=1):
    target, side, direction, q, divisor, sources = (RECIPES if depth == 1 else DEEP)[recipe_id]
    per_source = []
    for instrument, tx_side, n, weight in sources:
        resting = OPPOSITE[tx_side]
        levels = books.get((instrument, resting), [])
        per_source.append([(instrument, tx_side, resting, n, weight, lab) for lab in labels(levels, n)])
    rows = []
    for combo in itertools.product(*per_source):
        numerator = Fraction(0)
        usage = {}
        leaves = []
        for instrument, tx_side, resting, n, weight, lab in combo:
            pbar = sum(price * k for price, k in lab) / n
            numerator += weight * pbar
            for price, k in lab:
                usage[(instrument, resting, price)] = usage.get((instrument, resting, price), 0) + k
                leaves.append((instrument, SIGN[tx_side] * k, price))
        quote = numerator / divisor
        raw = {(i, s): dict(books.get((i, s), [])) for i, s, _ in usage}
        cap = min(raw[(i, s)][p] // k for (i, s, p), k in usage.items())
        max_bundles = min(cap, MAX_ORDER // q)
        min_bundles = -(-MIN_ORDER // q)
        on_grid = quote / TICK == int(quote / TICK)
        display = ceil_tick(quote) if side == "BUY" else floor_tick(quote)
        if direction == "OUT":
            leaves = [(target, SIGN[side] * q, quote)]
        rows.append({
            "quote": quote, "q": q, "max_bundles": max_bundles,
            "eligible": on_grid and max_bundles >= min_bundles and max_bundles > 0,
            "limit": quote if on_grid else None, "display": display,
            "reason": None if on_grid else ("OFF_GRID_OUT_ALLOCATION_UNSUPPORTED" if direction == "OUT"
                                            else "ALLOCATION_PRECISION"),
            "keys": sorted((i, s, p, k) for (i, s, p), k in usage.items()),
            "leaves": leaves,
        })
    return rows


def friction(row, refs):
    return sum(lots * MULTIPLIER * (price - refs[instrument]) for instrument, lots, price in row["leaves"])


def check_file(path):
    data = json.loads(path.read_text())
    assert data["kind"] == "ATLAS_TICKER_VECTORS_V1", path
    failures = 0
    for vector in data["vectors"]:
        books = {}
        for instrument, resting, price, lots in vector["books"]:
            books.setdefault((instrument, resting), []).append((Fraction(price), lots))
        for expected in vector["expect"]:
            depth = expected.get("depth", 1)
            rows = evaluate(expected["recipe"], books, depth)
            match = [r for r in rows if r["quote"] == Fraction(expected["quote"])]
            problems = []
            if len(match) != 1:
                problems.append(f"expected one row at {expected['quote']}, got {[str(r['quote']) for r in rows]}")
            else:
                row = match[0]
                for field in ("q", "max_bundles", "eligible"):
                    if row[field] != expected[field]:
                        problems.append(f"{field} {row[field]} != {expected[field]}")
                want_limit = None if expected["limit"] is None else Fraction(expected["limit"])
                if row["limit"] != want_limit:
                    problems.append(f"limit {row['limit']} != {want_limit}")
                if "display" in expected and row["display"] != Fraction(expected["display"]):
                    problems.append(f"display {row['display']} != {expected['display']}")
                if "reason" in expected and row["reason"] != expected["reason"]:
                    problems.append(f"reason {row['reason']} != {expected['reason']}")
                keys = sorted((i, s, Fraction(p), k) for i, s, p, k in expected["keys"])
                if row["keys"] != keys:
                    problems.append(f"keys {row['keys']} != {keys}")
                if "friction" in expected:
                    refs = {k: Fraction(v) for k, v in expected["friction"]["refs"].items()}
                    got = friction(row, refs)
                    if got != Fraction(expected["friction"]["usd"]):
                        problems.append(f"friction {got} != {expected['friction']['usd']}")
                if "fee_contracts_two_bundles" in expected and 2 * row["q"] != expected["fee_contracts_two_bundles"]:
                    problems.append("fee contracts")
            # Every evaluated row of this recipe must be one of the listed expectations.
            listed = {Fraction(e["quote"]) for e in vector["expect"]
                      if e["recipe"] == expected["recipe"] and e.get("depth", 1) == depth}
            extra = [str(r["quote"]) for r in rows if r["quote"] not in listed]
            if extra:
                problems.append(f"unlisted rows {extra}")
            for problem in problems:
                failures += 1
                print(f"FAIL {path.name} {vector['id']} recipe {expected['recipe']}: {problem}")
        for recipe in vector.get("absent_recipes", []):
            if evaluate(recipe, books):
                failures += 1
                print(f"FAIL {path.name} {vector['id']}: recipe {recipe} unexpectedly produced rows")
        if not failures:
            print(f"ok {path.name} {vector['id']}")
    return failures


def self_test():
    """Spec 6.6 negative rounding and the deferred strip vector, independent of files."""
    theory = Fraction(-1005, 1000)
    assert ceil_tick(theory) == Fraction(-100, 100) and floor_tick(theory) == Fraction(-101, 100)
    strip = [Fraction(70), Fraction(71), Fraction(72)]
    assert sum(strip) / 3 == 71 and sum(p * MULTIPLIER for p in strip) == 3000 * 71  # K = N*M
    # V08: repeated key aggregates to 5 lots; capacity floor(11/5) = 2, not 3.
    assert 11 // (3 + 2) == 2 and min(11 // 3, 11 // 2) == 3


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--vectors", required=True, type=pathlib.Path)
    args = parser.parse_args()
    self_test()
    files = sorted(args.vectors.glob("*.json"))
    if not files:
        print("no vector files", file=sys.stderr)
        return 1
    failures = sum(check_file(f) for f in files)
    print(f"{len(files)} file(s), {failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
