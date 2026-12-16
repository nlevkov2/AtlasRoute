"""Checks the simulator's CME MDP 3.0 packets. Usage: test_cme_sbe.py CME_DUMP_EXECUTABLE

Decodes them with the layout derived from CME's schema, never with simulator code, rebuilds every
book by CME's level rules and compares it with the LAB public view and the snapshot feed.
"""
import collections
import json
import os
import subprocess
import sys
from fractions import Fraction

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import cme_layout  # noqa: E402


# Report the exact independent wire/state comparison that failed.
def check(condition, *what):
    if not condition:
        raise AssertionError(what)


# Rebuild received books and compare exact rational prices against frozen LAB truth.
def main():
    with open(os.path.join(ROOT, 'marketlab/cme-mdp3-v13.json')) as f:
        layout = json.load(f)
    with open(os.path.join(ROOT, 'scenarios/shared/foundation/catalog.json')) as f:
        data = json.load(f)
    catalog = {int.from_bytes(bytes.fromhex(i['id'])[8:], 'little'): i for i in data['instruments']}
    algorithms = {m['id']: m['algorithm'] for m in data['matching']}
    run = subprocess.run([sys.argv[1]], stdout=subprocess.PIPE, check=True)
    lines = [json.loads(line) for line in run.stdout.splitlines()]
    truth = {i['instrument']: i for i in lines.pop()['truth']['instruments']}

    books = collections.defaultdict(lambda: {t: [] for t in '01EF'})
    report, status, last, seen = collections.Counter(), {}, {}, collections.Counter()
    definitions, snapshots, open_event = {}, {}, {}
    loops = collections.Counter()
    for line in lines:
        feed, channel = line['feed'], line['channel']
        packet = bytes.fromhex(line['hex'])
        check(len(packet) <= 1420, 'packet size')
        sequence, _, messages = cme_layout.decode(packet, layout)
        loops[feed, channel] += 1
        check(sequence == loops[feed, channel], 'packet sequence', feed, sequence)
        if feed == 'incremental':
            last[channel] = sequence
        for template, m in messages:
            seen[template] += 1
            if feed == 'definition':
                check(template in (54, 56))
                definitions[m['SecurityID']] = (template, m)
                continue
            if feed == 'snapshot':
                check(template == 52 and m['LastMsgSeqNumProcessed'] == last[channel])
                snapshots[m['SecurityID']] = m
                continue
            flags = m['MatchEventIndicator']
            open_event[channel] = not flags & 128
            if template == 30:
                status[m['SecurityID']] = m['SecurityTradingStatus']
                continue
            check(template in (46, 48) and m['NoMDEntries'] and not m['NoOrderIDEntries'])
            for e in m['NoMDEntries']:
                security = e['SecurityID']
                report[security] += 1
                check(e['RptSeq'] == report[security], 'RptSeq', security)
                check(e['MDEntrySize'] > 0)
                if template == 48:
                    check(e['MDUpdateAction'] == 0)
                    continue
                side = books[security][e['MDEntryType']]
                at, level = e['MDPriceLevel'] - 1, (e['MDEntryPx'], e['MDEntrySize'])
                if e['MDUpdateAction'] == 0:
                    check(0 <= at <= len(side))
                    side.insert(at, level)
                elif e['MDUpdateAction'] == 1:
                    check(side[at][0] == level[0], 'change moved a price')
                    side[at] = level
                else:
                    check(e['MDUpdateAction'] == 2 and side[at][0] == level[0], 'deleted wrong level')
                    del side[at]
                check(len(side) <= 10)
    check(not any(open_event.values()), 'last event has no end flag')
    for template in (30, 46, 48, 52, 54, 56):
        check(seen[template] > 0, 'never published', template)

    names = {i: s['aliases'][0] for i, s in catalog.items()}
    expected = {n for n in truth if n != 'LAB:OIL_FUND'}
    check({names[i] for i in definitions} == expected == {names[i] for i in snapshots})
    for security, (template, d) in definitions.items():
        spec, seen_truth = catalog[security], truth[names[security]]
        check(d['TotNumReports'] == sum(catalog[i]['layout_channel'] == spec['layout_channel']
                                        for i in definitions))
        check((template == 56) == bool(spec['legs']) and d['SecurityExchange'] == 'XLAB')
        check(d['MatchAlgorithm'] == algorithms[spec['matching_policy']])
        scale, step = spec['pricing']['scale'], spec['pricing']['bands'][0]['step']
        check(d['DisplayFactor'] == 10 ** (9 - scale))
        check(d['MinPriceIncrement'] * d['DisplayFactor'] * int(step['d']) ==
              int(step['n']) * 10 ** 18, 'tick')
        if template == 56:
            legs = [(int.from_bytes(bytes.fromhex(x['instrument_id'])[8:], 'little'),
                     int(x['signed_contract_ratio'])) for x in spec['legs']]
            check(legs == [(x['LegSecurityID'], x['LegRatioQty'] * (1 if x['LegSide'] == 1 else -1))
                           for x in d['NoLegs']], 'legs')
        else:
            multiplier = spec['multiplier']
            check(d['UnitOfMeasureQty'] * int(multiplier['d']) == int(multiplier['n']) * 10 ** 9)
        check(status[security] == snapshots[security]['MDSecurityTradingStatus'])
        check({4: 'CLOSED', 17: 'OPEN', 2: 'HALTED'}[status[security]] == seen_truth['state'])
        check(snapshots[security]['RptSeq'] == report[security])
        recovered = {t: [] for t in '01EF'}
        for e in snapshots[security]['NoMDEntries']:
            recovered[e['MDEntryType']].append((e['MDEntryPx'], e['MDEntrySize']))
            check(e['MDPriceLevel'] == len(recovered[e['MDEntryType']]))
        check(recovered == books[security], 'snapshot differs from the incremental book')
        for t, key in zip('01EF', ('bids', 'asks', 'implied_bids', 'implied_asks')):
            shown=[]
            for x in seen_truth[key]:
                coefficient=Fraction(x['price'])*10**scale
                check(coefficient.denominator==1,'unrepresentable LAB truth',names[security])
                shown.append((coefficient.numerator*10**9,int(x['quantity'])))
            check(shown == books[security][t], 'book differs from the LAB view', names[security], key)
    check(any(b['E'] or b['F'] for b in books.values()), 'no implied depth was tested')
    check(sum(map(len, (b['0'] for b in books.values()))) > 0, 'no explicit depth was tested')
    print('CME packets pass:', dict(sorted(seen.items())), len(definitions), 'instruments')


if __name__ == '__main__':
    main()
