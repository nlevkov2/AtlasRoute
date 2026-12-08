#!/usr/bin/env python3
"""Generate the reviewed LAB contract-only corpus from exact literal economics.

This is fixture authoring, never a startup downloader or schema updater. Fraction
reduces all literal ratios independently of C++ code. Regeneration refreshes exact
byte identities and changes the frozen subset, so review the resulting diff.
"""
import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess
from fractions import Fraction
import datetime

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / 'scenarios/foundations'
VERSION = 'atlas-contracts/1.0.0'


def rat(n, d=1):
    """Encode one independently reduced whole-unit rational with string components."""
    value = Fraction(n, d)
    return {'n': str(value.numerator), 'd': str(value.denominator)}


def identity(number, prefix=1):
    """Serialize deterministic producer/counter halves in little-endian byte order."""
    return (prefix.to_bytes(8, 'little') + number.to_bytes(8, 'little')).hex()


def encoded(value):
    """Restricted project JSON: sorted UTF-8 keys, compact text, final LF for files."""
    return (json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(',', ':')) + '\n').encode()


def write(name, value):
    """Write fixed LF/no-BOM fixture bytes without platform newline translation."""
    (OUT / name).write_bytes(encoded(value))


def envelope(kind, **fields):
    """Attach the explicit version and registry kind to an immutable artifact."""
    return {'schema_version': VERSION, 'kind': kind, **fields}


def support(feature, tested=False):
    """Only definition serialization is TESTED; every runtime capability is DECLARED."""
    return {'state': 'TESTED' if tested else 'DECLARED', 'feature': feature, 'version': '1',
            'test_references': ['tests/contracts/foundations.cpp'] if tested else []}


def endpoint(number, segment, port, protocol='LAB_GATEWAY_V1'):
    """Describe a non-listening LAB endpoint with an independent stable session key."""
    return {'id': number, 'segment': segment, 'address': '127.0.0.1', 'port': port,
            'protocol': protocol, 'session': number, 'session_epoch': '1', 'connection': '1'}


def main():
    """Build all owned financial/reference/configuration fixtures and their byte index."""
    parser=argparse.ArgumentParser()
    parser.add_argument('--revision',help='Explicit source revision when authoring in an image without Git')
    arguments=parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    instruments, factors, bases, anchors, quotes, allocations, recipes = [], [], [], [], [], [], []
    leaves = {}

    def add(name, segment, *, kind='FUTURE', family='OUTRIGHT', legs=(), tag='OUTRIGHT', params=None,
            profile=1, multiplier=1000, margin=5000, tick=Fraction(1, 100), scale=2,
            domain='CONTRACT', step=Fraction(1), maximum=1000, option=None):
        """Author one complete definition with explicit economics and conservative admission."""
        number = len(instruments) + 1
        iid = identity(number)
        qid, direct, implied = number, number * 2, number * 2 + 1
        group = {1: 'ENERGY', 2: 'EQUITY', 3: 'RATES', 4: 'FX', 5: 'BROKER'}[segment]
        if not legs and kind != 'FUND':
            factors.append({'id': number, 'instrument': iid, 'date': '2026-12-31', 'unit': 'NATIVE_CONTRACT' if domain == 'CONTRACT' else 'BASE_CURRENCY'})
            exposure = {number: 1}
        else:
            exposure = {}
            for source, ratio in legs:
                for factor, amount in leaves[source].items():
                    exposure[factor] = exposure.get(factor, 0) + ratio * amount
            exposure = {f: a for f, a in exposure.items() if a}
        if kind != 'FUND':
            first = next(iter(exposure))
            bases.append({'id': number, 'label': 'LAB:' + name, 'factors': list(exposure),
                          'direction': [rat(v) for v in exposure.values()],
                          'progress_functional': [rat(Fraction(1, exposure[f])) if f == first else rat(0) for f in exposure]})
        leaves[iid] = exposure
        if legs:
            # Conservative margin uses absolute constituent exposure, not net delta.
            margin = sum(abs(v) * int(instruments[f - 1]['admission']['margin']['amount']) for f, v in exposure.items())
        guard = 10 if segment == 4 else 100 if segment != 2 else 8000
        low = 0 if kind in ('FUND','OPTION') else Fraction(1,100) if segment == 4 else -guard
        high = guard+1
        ref = 25 if kind == 'FUND' else Fraction(74,100) if segment == 4 else 7000 if segment == 2 else 70 if not legs else 2
        v = {'id': iid, 'namespace': 'LAB', 'source_identifier': 'LAB:' + name,
             'aliases': ['LAB:' + name], 'definition_version': '1', 'catalog_epoch': '1',
             'kind': kind, 'product': name.split(':')[0], 'group': group, 'segment': segment, 'endpoint': segment,
             'lifecycle': {'maturity': '2026-12-31', 'expiry_utc': '2026-12-31T21:00:00Z', 'cutoff_utc': '2026-12-31T20:59:00Z',
                           'settlement_date': '2026-12-31', 'settlement_kind': 'NAV' if kind == 'FUND' else 'PREMIUM' if kind == 'OPTION' else 'SPOT' if kind == 'FX_SPOT' else 'CASH', 'calendar': segment, 'session': 'LAB_REGULAR'},
             'currency': 1, 'quantity': {'domain': domain, 'step': rat(step), 'minimum': '1', 'maximum': str(maximum), 'lot_quantum': '1'},
             'pricing': {'quote_unit': 'USD_PER_SHARE' if kind == 'FUND' else 'QUOTE_POINTS', 'scale': scale, 'allocation_scale': 8,
                         'lower': rat(low), 'upper': rat(high), 'bands': [{'lower': rat(low), 'upper': rat(high), 'origin': rat(0), 'step': rat(tick)}],
                         'displayed_rounding': 'ASK_CEIL_BID_FLOOR', 'guard_rounding': 'BUY_FLOOR_SELL_CEIL', 'settlement_rounding': 'NEAREST_EVEN_CENT' if segment in (4, 5) else 'EXACT'},
             'multiplier': rat(multiplier), 'value_policy': 'FUND_NAV' if kind == 'FUND' else 'FX_SETTLEMENT' if segment == 4 else 'ALLOCATED_LEGS' if legs else 'OUTRIGHT_MULTIPLIER',
             'exposure_basis': 200 if kind == 'FUND' else number,
             'legs': [{'instrument_id': source, 'signed_contract_ratio': str(ratio)} for source, ratio in legs], 'groups': [],
             'family': family, 'quote_policy': qid, 'direct_allocation': direct, 'implied_allocation': implied, 'matching_policy': 1,
             'legal_recipes': [], 'profiles': [profile], 'lab_implied_eligibility': profile not in (3, 6),
             'diagnostic_state': 'UNKNOWN', 'source_state_code': 'UNOBSERVED', 'order_permission': False, 'implication_permission': False,
             'option_group_open': False, 'option_activation': 'INACTIVE', 'order_types': ['LIMIT'], 'time_in_force': ['DAY' if kind == 'FUND' else 'IOC'],
             'serialization': support('definition-json', True), 'matcher': support('native-matching'), 'decoder': support('native-decoder'),
             'evidence': [1 if segment != 2 else 2], 'layout_channel': 1 if segment == 5 else segment, 'format': 'LAB_EXTENSION',
             'admission': {'fee_policy': 2 if kind == 'FUND' else 3 if kind == 'FX_SPOT' else 1, 'margin': {'amount': str(margin), 'currency': 1},
                           'stress_rows': [{'factor': factor, 'coefficient': rat(1), 'limit': rat(1000000)} for factor in (list(exposure) or [1, 2])],
                           'gross_cap': str(maximum), 'buy_guard': rat(guard), 'sell_guard': rat(0 if kind in ('FUND','OPTION') else Fraction(1,100) if segment == 4 else -guard), 'reference': number, 'settlement': number}}
        if option:
            v['option'] = option
        if legs:
            children=[next(item for item in instruments if item['id']==source) for source,_ in legs]
            v['lifecycle'].update(maturity=min(item['lifecycle']['maturity'] for item in children),expiry_utc=min(item['lifecycle']['expiry_utc'] for item in children),cutoff_utc=min(item['lifecycle']['cutoff_utc'] for item in children),settlement_date=min(item['lifecycle']['settlement_date'] for item in children))
        if segment == 4:
            v.update(base_currency=2, quote_currency=1)
        instruments.append(v)
        anchors.append({'id': number, 'instrument': iid, 'value': rat(ref), 'as_of': '2026-11-30T15:00:00Z'})
        if params is None and tag in ('AFFINE', 'SETTLEMENT_RELATIVE', 'MIXED_TICK'):
            affine = {'sources': [x[0] for x in legs], 'weights': [rat(x[1]) for x in legs], 'divisor': rat(1), 'constant': rat(0),
                      'frozen_references': [], 'ask_source_sides': ['BUY' if x[1] > 0 else 'SELL' for x in legs], 'bid_source_sides': ['SELL' if x[1] > 0 else 'BUY' for x in legs]}
            params = affine if tag == 'AFFINE' else {'affine': affine, 'anchors': [number]} if tag == 'SETTLEMENT_RELATIVE' else {'affine': affine, 'pattern': {'MIXED_SP': 'SP_IMPROVEMENT', 'MIXED_BF': 'BF_SPLIT_MIDDLE', 'MIXED_CALENDARS': 'BF_TWO_CALENDARS'}[family], 'private_scale': 8}
        elif params is None and tag == 'AVERAGE_STRIP':
            params = {'sources': [x[0] for x in legs], 'divisor': rat(len(legs))}
        quotes.append({'id': qid, 'tag': tag, 'parameters': params or {}})
        atag = {'SA': 'SA_DIRECT', 'FS': 'FS_SETTLEMENT', 'PK': 'SETTLEMENT_RELATIVE', 'GD': 'GROUPED',
                'MIXED_SP': 'MIXED_TICK', 'MIXED_BF': 'MIXED_TICK', 'MIXED_CALENDARS': 'MIXED_TICK',
                'FX_NON_INVERTED': 'FX_NON_INVERTED', 'FX_INVERTED': 'FX_INVERTED'}.get(family, 'SIGNED_LEGS' if legs else 'OUTRIGHT')
        for aid, is_implied in ((direct, False), (implied, True)):
            allocations.append({'id': aid, 'tag': 'SOURCE_ECONOMICS' if is_implied and legs and atag!='MIXED_TICK' else atag, 'implied': is_implied, 'posting': True, 'anchors': [next(a['id'] for a in anchors if a['instrument']==source) for source,_ in legs] if not is_implied and legs and atag not in ('SA_DIRECT','MIXED_TICK') else [],
                                'anchor_fallback': 'FROZEN_SETTLEMENT' if not is_implied and atag in ('FS_SETTLEMENT','SETTLEMENT_RELATIVE') else 'LAST_TRADE_MIDPOINT_FROZEN_REFERENCE' if not is_implied and legs and atag not in ('SA_DIRECT','MIXED_TICK') else 'REJECT', 'private_scale': 8,
                                'residual': 'NEAREST_EVEN_CENT' if segment == 4 else 'EXACT', 'nonposting_view': False})
        if family=='SA' and legs:
            allocations[-1]['reporting_view']=999
        if legs and profile not in (3, 6):
            rid = len(recipes) + 1
            v['legal_recipes'] = [rid]
            recipes.append({'id': rid, 'version': '1', 'target': iid, 'side': 'BUY', 'direction': 'IN',
                            'sources': [{'instrument': source, 'definition_version': '1', 'quantity': str(abs(ratio)), 'side': 'BUY' if ratio > 0 else 'SELL'} for source, ratio in legs],
                            'target_quantum': '1', 'quote_policy': qid, 'allocation_policy': implied, 'state_gates': ['OPEN'],
                            'require_definition_eligibility': True, 'require_option_activation': profile == 4, 'local_depth': 1, 'native_eligible': True, 'displayed_eligible': True})
        return iid

    cl = [add(f'CL:M{i+1:02d}', 1) for i in range(26)]
    es = add('ES:DEC26', 2, profile=3, multiplier=50, margin=10000, tick=Fraction(1, 4))
    mes = add('MES:DEC26', 2, profile=3, multiplier=5, margin=1000, tick=Fraction(1, 4))
    nes = add('NES:DEC26', 2, profile=3, multiplier=Fraction(1, 2), margin=100, tick=Fraction(1, 2))
    rates = [add(f'SR3:M{i+1}', 3, multiplier=2500, margin=2000, tick=Fraction(1, 400), scale=4) for i in range(4)]
    options = []
    for i in range(8):
        options.append(add(f'CL_OPTION:{i}', 1, kind='OPTION', profile=4, multiplier=1000, margin=5000,
                           option={'underlying': cl[i // 4], 'strike': rat(70 + (i % 4 // 2) * 5), 'type': 'CALL' if i % 2 == 0 else 'PUT'}))
    grouped_options=[]
    for strike in (70,75):
        for month in range(3):
            grouped_options.append(add(f'CL_OPTION:CALL{strike}:M{month+1}',1,kind='OPTION',profile=4,multiplier=1000,margin=5000,option={'underlying':cl[month],'strike':rat(strike),'type':'CALL'}))
            anchors[-1]['value']=rat(4 if strike==70 else 2)
    instruments[33]['pricing']['bands']=[{'lower':rat(0),'upper':rat(1,10),'origin':rat(0),'step':rat(1,100)},{'lower':rat(1,10),'upper':rat(101),'origin':rat(0),'step':rat(1,20)}]
    for family, ratios in [('SP', [1, -1]), ('SD', [1, -1]), ('AQ', [-1, 1]), ('BF', [1, -2, 1]), ('CF', [1, -1, -1, 1]), ('RATIO', [2, -1]), ('EA', [3, -2, -1])]:
        iid = add(f'{family}:LAB', 1, kind='STRATEGY', family=family, legs=list(zip(cl, ratios)), tag='AFFINE')
        if family == 'EA':
            # Quantity and quote ratios intentionally differ.
            quotes[-1]['parameters']['weights'] = [rat(1), rat(-1), rat(-1)]
        if family == 'RATIO':
            rid = len(recipes) + 1
            recipes.append({'id': rid, 'version': '1', 'target': cl[0], 'side': 'BUY', 'direction': 'OUT',
                            'sources': [{'instrument': iid, 'definition_version': '1', 'quantity': '1', 'side': 'BUY'}, {'instrument': cl[1], 'definition_version': '1', 'quantity': '1', 'side': 'BUY'}],
                            'target_quantum': '2', 'quote_policy': 1, 'allocation_policy': 3, 'state_gates': ['OPEN'], 'require_definition_eligibility': True, 'require_option_activation': False,
                            'local_depth': 1, 'native_eligible': True, 'displayed_eligible': False})
            instruments[0]['legal_recipes'].append(rid)
    add('SA:THREE', 1, kind='STRATEGY', family='SA', legs=[(x, 1) for x in cl[:3]], tag='AVERAGE_STRIP')
    add('SA:TWENTY_SIX', 1, kind='STRATEGY', family='SA', legs=[(x, 1) for x in cl], tag='AVERAGE_STRIP', maximum=100)
    add('FS:THREE', 1, kind='STRATEGY', family='FS', legs=[(x, 1) for x in cl[:3]], tag='AVERAGE_STRIP')
    add('AB:DIRECT', 3, kind='STRATEGY', family='AB', legs=[(x, 1) for x in rates], tag='AVERAGE_STRIP', profile=6)
    add('PK:LEGACY', 3, kind='STRATEGY', family='PK', legs=[(x, 1) for x in rates], tag='SETTLEMENT_RELATIVE', profile=3)
    add('AI:FOUR', 3, kind='STRATEGY', family='AI', legs=[(x, 1) for x in rates], tag='AVERAGE_STRIP', profile=7)
    for family, ratios in [('MIXED_SP', [1, -1]), ('MIXED_BF', [1, -2, 1]), ('MIXED_CALENDARS', [1, -2, 1])]:
        add(family + ':LAB', 3, kind='STRATEGY', family=family, legs=list(zip(rates, ratios)), tag='MIXED_TICK')
    for family in ['OPTION_CALENDAR', 'VERTICAL', 'DIAGONAL', 'STRADDLE', 'STRANGLE', 'DOUBLE', 'GUTS', 'RISK_REVERSAL']:
        # Pair metadata is declarative; product-specific derivation proofs remain future work.
        indices = {'OPTION_CALENDAR': (0, 4), 'VERTICAL': (0, 2), 'DIAGONAL': (0, 6), 'STRADDLE': (0, 1), 'STRANGLE': (2, 1), 'DOUBLE': (0, 2), 'GUTS': (0, 3), 'RISK_REVERSAL': (2, 1)}[family]
        signs = (1, -1) if family in ('OPTION_CALENDAR', 'VERTICAL', 'DIAGONAL', 'RISK_REVERSAL') else (1, 1)
        add(family + ':PAIR', 1, kind='STRATEGY', family=family, legs=[(options[k], sign) for k, sign in zip(indices, signs)], tag='AFFINE', profile=4)
    add('SA:OPTIONS', 1, kind='STRATEGY', family='SA', legs=[(x, 1) for x in grouped_options[:3]], tag='AVERAGE_STRIP', profile=4)
    groups = [{'leg_ordinals': [0, 1, 2], 'sign': 1, 'divisor': rat(3)}, {'leg_ordinals': [3, 4, 5], 'sign': -1, 'divisor': rat(3)}]
    gd = add('GD:OPTIONS', 1, kind='STRATEGY', family='GD', legs=[(x, 1 if i < 3 else -1) for i, x in enumerate(grouped_options)], tag='GROUPED_SIGNED_AVERAGES', params={'groups': groups}, profile=4)
    instruments[-1]['groups'] = groups
    add('UDS:FUTURES_DIRECT', 1, kind='FUTURES_UDS', family='SA', legs=[(x, 1) for x in cl[:3]], tag='AVERAGE_STRIP', profile=3)
    def basis(v):
        """Admit a signed spread quote around a zero reference."""
        band = v['pricing']['bands'][0]
        v['pricing'].update(lower=rat(-2), upper=rat(2))  # upper is exclusive
        band.update(lower=rat(-2), upper=rat(2))
        v['admission'].update(buy_guard=rat(1), sell_guard=rat(-1))
        next(a for a in anchors if a['instrument'] == v['id'])['value'] = rat(0)

    for inverted, currency in [(False, 2), (True, 3)]:
        label = 'USD_CAD' if inverted else 'EUR_USD'
        future = add(label + ':FUTURE', 4, profile=5, multiplier=100000 if inverted else 125000, margin=5000, tick=Fraction(1, 10000), scale=8)
        spot = add(label + ':SPOT', 4, kind='FX_SPOT', profile=5, multiplier=1, margin=0, tick=Fraction(1, 10000), scale=8, domain='SPOT_BASE_STEP', step=Fraction(1), maximum=1000000)
        # The link quotes the futures-spot basis, both prices in the pair's OTC convention, so it
        # can be negative and moves in finer steps than either outright.
        link = add(label + ':LINK', 4, kind='FX_LINK', profile=5, multiplier=100000 if inverted else 125000, margin=5000, tick=Fraction(1, 100000), scale=8)
        basis(instruments[-1])
        family = 'FX_INVERTED' if inverted else 'FX_NON_INVERTED'
        params = {'future': future, 'link': link, 'spot': spot, 'base': 1 if inverted else currency, 'quote': currency if inverted else 1, 'contract_currency':currency, 'report_currency':1 if inverted else currency, 'settlement_currency':1, 'contract_size': rat(100000 if inverted else 125000), 'report_step': rat(1), 'minimum_spot_quantity':'1000','residual_cancel_threshold':'1000','price_scale':8,'spot_report_rounding':'CEIL','futures_report_rounding':'FLOOR'}
        add(label + ':TRIANGLE', 4, kind='FX_LINK', family=family, profile=5, multiplier=100000 if inverted else 125000, margin=5000, tick=Fraction(1, 10000), scale=8, tag=family, params=params)
        instruments[-3]['quantity']['minimum']='1000'
        for v in instruments[-4:]:
            v['base_currency'] = currency
            v['pricing']['quote_unit']='USD_PER_CAD' if inverted else 'USD_PER_EUR'
        for v in instruments[-3:]:
            v.update(base_currency=1 if inverted else currency,quote_currency=currency if inverted else 1)
            if inverted:
                v['pricing']['quote_unit']='CAD_PER_USD'
                if v['id'] != link:
                    next(a for a in anchors if a['instrument']==v['id'])['value']=rat(50,37)
    fund = add('OIL_FUND', 5, kind='FUND', family='FUND', profile=3, multiplier=1, margin=0, domain='SHARE_STEP', step=Fraction(1, 1000), maximum=1000000000)
    factors.append({'id': 201, 'instrument': es, 'date': '2026-12-31', 'unit': 'NANO_EXPOSURE'})
    bases.extend([{'id': 200, 'label': 'LAB:OIL_BASKET', 'factors': [1, 2], 'direction': [rat(2, 3), rat(1, 3)], 'progress_functional': [rat(1), rat(1)]},
                  {'id': 201, 'label': 'LAB:SP500:NANO', 'factors': [201], 'direction': [rat(1)], 'progress_functional': [rat(1)]}])
    matching = []
    stage_composition={'F':['FIFO'],'A':['TOP','PRO_RATA','FIFO'],'C':['PRO_RATA','FIFO'],'O':['TOP','THRESHOLD_PRO_RATA','FIFO'],'T':['LMM','FIFO'],'S':['TOP','LMM','FIFO'],'Q':['TOP','LMM','THRESHOLD_PRO_RATA','FIFO'],'K':['TOP','LMM','SPLIT','PRO_RATA','LEVELING','FIFO']}
    source_order=['SOURCE_GENERATION_CLASS','STRATEGY_RANK','INTERCOMMODITY_PRODUCT_RANK','EXPIRY_SEQUENCE','DESCENDING_LEG_COUNT','FURTHER_SPREAD_EXPIRY','SECURITY_ID']
    for i, algorithm in enumerate('FACOKQST',1):
        stages=[]
        for stage in stage_composition[algorithm]:
            stages.append({'stage':stage,'fraction':rat(2,5) if stage=='SPLIT' else rat(1),'minimum_allocation':'2' if stage in ('PRO_RATA','THRESHOLD_PRO_RATA') else '1','top_cap':'40' if stage=='TOP' else '0','minimum_displayed':'3' if stage=='TOP' else '0','rounding':'CEIL' if stage=='SPLIT' else 'FLOOR','lmm_entitlements':[rat(5,100),rat(6,100)] if stage=='LMM' else [],'options_only':stage=='LMM','customer_only':stage in ('TOP','LMM'),'implied_top':False,'implied_lmm':False,'refresh_loses_priority':True})
        matching.append({'id':i,'algorithm':algorithm,'stages':stages,'tie_order':['PRICE','CUSTOMER_BEFORE_IMPLIED','TIME','INSERTION_ORDINAL'],'implied_source_order':source_order,'source_order_version':'1','overlap_policy':'LAB_MATERIALIZE_NONOVERLAPPING_SLICES_V1','direct_before_implied_at_equal_price':algorithm=='F'})
    for index, cl_id in enumerate(cl):
        month_index = 2026 * 12 + 11 + index
        year, month0 = divmod(month_index, 12)
        date_value = datetime.date(year, month0 + 1, 20).isoformat()
        item = next(v for v in instruments if v['id'] == cl_id)
        item['lifecycle'].update(maturity=date_value, settlement_date=date_value, expiry_utc=date_value+'T21:00:00Z', cutoff_utc=date_value+'T20:59:00Z')
        next(f for f in factors if f['instrument'] == cl_id)['date'] = date_value
    for item in instruments:
        if 'option' in item:
            underlying = next(v for v in instruments if v['id'] == item['option']['underlying'])
            item['lifecycle'] = dict(underlying['lifecycle'], settlement_kind='PREMIUM')
    allocations.append({'id':999,'tag':'SA_DIRECT','implied':True,'posting':False,'anchors':[],'anchor_fallback':'REJECT','private_scale':8,'residual':'EXACT','nonposting_view':True})
    for item in instruments:
        if item['legs']:
            children=[next(v for v in instruments if v['id']==leg['instrument_id']) for leg in item['legs']]
            item['lifecycle'].update(maturity=min(v['lifecycle']['maturity'] for v in children),expiry_utc=min(v['lifecycle']['expiry_utc'] for v in children),cutoff_utc=min(v['lifecycle']['cutoff_utc'] for v in children),settlement_date=min(v['lifecycle']['settlement_date'] for v in children))
    write('catalog.json', envelope('CATALOG', catalog_epoch='1', currencies=[{'id': i, 'code': c, 'posting_scale': 2} for i, c in enumerate(['USD', 'EUR', 'CAD'], 1)], factors=factors, bases=bases, anchors=anchors, quotes=quotes, allocations=allocations, matching=matching, instruments=instruments))
    write('rules.json', envelope('RULES', recipes=recipes))
    profiles = []
    for i, name in enumerate(['FUTURES_BASE', 'FUTURES_DEEP', 'FUTURES_DISABLED', 'OPTIONS', 'FX_TRIANGLE', 'AB_DIRECT', 'AI_RESTRICTED'], 1):
        depth = 0 if i in (3, 6) else 2 if i == 2 else 1
        eligible = [r['id'] for r in recipes if instruments[next(n for n, v in enumerate(instruments) if v['id'] == r['target'])]['profiles'][0] in ([1, 2] if i in (1, 2) else [i])]
        p = {'id': i, 'name': name, 'native_depth': depth, 'display_depth': min(depth, 1), 'client_depth': 2 if i == 2 else min(depth, 1), 'implied_levels': 0 if depth == 0 else 1 if i == 4 else 2, 'spot_levels': 3 if i == 5 else 0, 'futures_link_levels': 2 if i == 5 else 0,
             'max_legs': 4 if i == 7 else 26, 'source_eligibility': 'NONE' if depth == 0 else 'DIRECT_CUSTOMER' if i in (4, 5) else 'DIRECT_LEAVES', 'native_recipes': eligible, 'displayed_recipes': [r for r in eligible if recipes[r-1]['displayed_eligible']], 'allowed_constructions': [] if depth == 0 else ['AI_ALLOWED'] if i == 7 else ['FX_TRIANGLE'] if i == 5 else ['IN', 'OUT'],
             'matching_policies': list(range(1, 9)), 'tie_order': ['PRICE', 'TIME', 'INSERTION_ORDINAL'], 'rfq_wait_ns': '250000000' if i == 4 else '0', 'activation_window_ns': '5000000000' if i == 4 else '0',
             'cabinet_price':rat(1,100) if i==4 else rat(0), 'cabinet_threshold':rat(1,10) if i==4 else rat(0), 'protection_execution_limit':10 if i==4 else 0, 'protection_position_limit':'100' if i==4 else '0', 'cabinet_minimum_tick_exception':True, 'aggregate_priority':'MAX_CONSTITUENT_ORDINAL_RENEW_ON_IDENTITY_OR_PRICE' if i==4 else 'DIRECT_THEN_IMPLIED_COMPARATOR', 'source_priority':'FUTURES_FIRST_CALENDAR_ALTERNATIVES_SPOT_LINK' if i==5 else 'DIRECT_CUSTOMER_ONLY' if i==4 else 'FUTURES_COMPARATOR', 'rfq_requires_open_group':True, 'implied_may_aggress_implied':False, 'repeated_rfq_extends': False, 'non_open_ends_activation': True, 'cabinet': i == 4, 'variable_ticks': i == 4, 'quote_protection': i == 4, 'allow_recursive': i == 2, 'same_tick_only': i == 7, 'allow_futures_substitution': False,
             'matcher': support('native-matching'), 'decoder': support('native-decoder')}
        profiles.append(p)
    write('profiles.json', envelope('PROFILES', profiles=profiles))
    claims = [
        ('UNKNOWN', 'Synthetic LAB eligibility is explicit; no real instrument implied status is inferred.', 'LAB', 'ALL', 'https://www.cmegroup.com/'),
        ('UNKNOWN', 'ES/MES/NES sizes establish 100:10:1 economics, not current real implied eligibility.', 'ES/MES/NES', 'OUTRIGHT', 'https://www.cmegroup.com/markets/equities/e-nano-equity-index.html'),
        ('VERIFIED_FALSE', 'Futures UDS is not implied-enabled.', 'FUTURES_UDS', 'UDS', 'https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457226169'),
        ('VERIFIED_FALSE', 'Current SOFR AB has no outright/pack implication.', 'SOFR', 'AB', 'https://www.cmegroup.com/education/articles-and-reports/sofr-futures-packs-and-bundles'),
        ('VERIFIED_TRUE', 'AI implication requires same tick and at most four legs, with restricted constructions.', 'AI', 'AI', 'https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457089763'),
        ('HISTORICAL', 'FX reenablement notice for first twelve consecutive months from June 2023.', '6A/6B/6C/6E/6J', 'FX', 'https://www.cmegroup.com/notices/electronic-trading/2023/06/20230619.html'),
        ('VERIFIED_TRUE', 'Listed energy SA enabled for notice-specific products in March 2026.', 'ENERGY', 'SA', 'https://www.cmegroup.com/notices/electronic-trading/2026/02/20260223.html'),
        ('VERIFIED_TRUE', 'Energy option GD enablement in May/June 2026 for notice-specific products.', 'ENERGY_OPTIONS', 'GD', 'https://www.cmegroup.com/notices/electronic-trading/2026/05/20260525.html'),
        ('VERIFIED_TRUE', 'Reverse AQ enablement applies only to named equity families, not ES/MES/NES.', 'EWF/RS1/RSV/RSG/R2V/R2G', 'AQ', 'https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/1913225217'),
        ('VERIFIED_TRUE', 'Mixed-tick SP/BF extension effective November 23 for notice-specific rates products.', 'SR3/TI3/SR1/TBF3/ESR/ZQ', 'MIXED_TICK', 'https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/1929314306')]
    evidence = [{'id': i, 'state': state, 'claim': claim, 'product': product, 'shape': shape, 'direction': 'SCOPED_BY_SOURCE', 'source_url': url, 'retrieval_utc': '2026-11-29T00:00:00Z', 'effective_from': 'UNKNOWN', 'effective_until': 'UNKNOWN', 'limitations': 'Evidence supplied by master dated 2026-11-29; not independently re-certified as current exchange operation.', 'provenance': 'MASTER_SHA256:fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd'} for i, (state, claim, product, shape, url) in enumerate(claims, 1)]
    write('evidence.json', envelope('EVIDENCE', evidence=evidence))
    write('calendars.json', envelope('CALENDARS', calendars=[{'id': i, 'timezone': 'UTC', 'date': '2026-11-30', 'open_utc': '2026-11-30T14:00:00Z', 'close_utc': '2026-11-30T21:00:00Z'} for i in range(1, 6)]))
    write('fees-margin.json', envelope('FEES_MARGIN', fees=[{'id': 1, 'currency': 1, 'minimum': rat(0), 'per_unit': rat(1), 'minimum_notional': rat(0), 'posting_scale': 2, 'rounding': 'NEAREST_TIES_EVEN', 'cumulative': True}, {'id': 2, 'currency': 1, 'minimum': rat(1, 100), 'per_unit': rat(5, 1000), 'minimum_notional': rat(1), 'posting_scale': 2, 'rounding': 'NEAREST_TIES_EVEN', 'cumulative': True},
                                                    # LAB spot FX: USD 1 per 100,000 base units, charged in proportion; cumulative cent rounding.
                                                    {'id': 3, 'currency': 1, 'minimum': rat(0), 'per_unit': rat(1, 100000), 'minimum_notional': rat(0), 'posting_scale': 2, 'rounding': 'NEAREST_TIES_EVEN', 'cumulative': True}], margin_cap={'amount': '250000', 'currency': 1}))
    substitution = {'id': 'LAB:OIL_FUND_SUBSTITUTION', 'basis': 200, 'instruments': [cl[0], cl[1]], 'exact_exposures': [[rat(2), rat(1)], [rat(2, 3), rat(1, 3)]], 'progress': [rat(3), rat(1)],
                    'proxy': fund, 'nominal': [rat(1, 5000), rat(1, 10000)], 'scenarios': [[rat(1, 5000), rat(1, 10000)], [rat(21, 100000), rat(9, 100000)], [rat(19, 100000), rat(11, 100000)]],
                    'nominal_progress': rat(3, 10000), 'share_step': rat(1, 1000), 'cumulative_tolerance': [rat(1, 100), rat(1, 100)], 'transient_tolerance': [rat(10), rat(10)]}
    # Single CL maturities are independent factors and are not exact basket substitutes.
    # The exact basket is represented by its listed 2:1 strategy, while fund scenarios stay separate.
    basket = add('OIL:BASKET_2_1', 1, kind='STRATEGY', family='RATIO', legs=[(cl[0], 2), (cl[1], 1)], tag='AFFINE')
    profiles[0]['native_recipes'].append(recipes[-1]['id'])
    profiles[0]['displayed_recipes'].append(recipes[-1]['id'])
    profiles[1]['native_recipes'].append(recipes[-1]['id'])
    profiles[1]['displayed_recipes'].append(recipes[-1]['id'])
    write('profiles.json', envelope('PROFILES', profiles=profiles))
    substitution.update(instruments=[basket], exact_exposures=[[rat(2), rat(1)]], progress=[rat(3)])
    write('catalog.json', envelope('CATALOG', catalog_epoch='1', currencies=[{'id': i, 'code': c, 'posting_scale': 2} for i, c in enumerate(['USD', 'EUR', 'CAD'], 1)], factors=factors, bases=bases, anchors=anchors, quotes=quotes, allocations=allocations, matching=matching, instruments=instruments))
    write('rules.json', envelope('RULES', recipes=recipes))
    write('holdings-scenarios.json', envelope('HOLDINGS_SCENARIOS', holdings=[{'instrument': fund, 'as_of': '2026-11-30T15:00:00Z', 'shares_outstanding': '1000000', 'holdings': [{'instrument_id': cl[0], 'signed_contract_ratio': '200'}, {'instrument_id': cl[1], 'signed_contract_ratio': '100'}], 'nav': {'amount': '25000000', 'currency': 1}, 'reference_price': rat(25), 'cash_accrual': rat(0), 'expense': rat(0)}], substitutions=[substitution, {'id': 'LAB:SP500_DENOMINATIONS', 'basis': 201, 'instruments': [es, mes, nes], 'exact_exposures': [[rat(100)], [rat(10)], [rat(1)]], 'progress': [rat(100), rat(10), rat(1)], 'nominal': [], 'scenarios': [], 'nominal_progress': rat(0), 'share_step': rat(1), 'cumulative_tolerance': [], 'transient_tolerance': []}]))
    write('volumes.json', envelope('VOLUME_PROFILES', volumes=[{'id': 'LAB:STATIC_VWAP', 'bins': [rat(1, 10), rat(2, 10), rat(4, 10), rat(3, 10)], 'prior_weight': rat(1)}]))
    cases = [
        ('NANO_27_FRICTION', [rat(2), rat(7), rat(3, 10), rat(5, 100)], [rat(95, 100)]),
        ('NANO_127_FRICTION', [rat(1), rat(2), rat(7)], [rat(355, 100)]),
        ('SA_THREE_AVERAGE', [rat(70), rat(71), rat(72)], [rat(71)]),
        ('GD_GROUPS', [rat(4), rat(2)], [rat(2), rat(6)]),
        ('INVERTED_FX', [rat(7400, 10000)], [rat(50, 37)]),
        ('CAD_SETTLEMENT', [rat(2), rat(100000), rat(7400, 10000)], [rat(148000)]),
        ('FUND_PROGRESS', [rat(27, 2), rat(2, 100)], [rat(27, 100)]),
        ('FUND_UNCERTAINTY', [rat(27, 2), rat(18, 1000), rat(22, 1000)], [rat(243, 1000), rat(297, 1000)]),
        ('TWAP_CUMULATIVE', [rat(27)], [rat(6), rat(13), rat(20), rat(27)]),
        ('STATIC_VWAP_RELEASES', [rat(27)], [rat(2), rat(6), rat(10), rat(9)]),
        ('WHOLE_QUOTE_UNITS', [rat(700025, 100)], [rat(28001, 4)]),
        ('NEGATIVE_DISPLAY', [rat(-10001, 1000), rat(1, 100)], [rat(-1001, 100), rat(-10)])]
    write('fixtures.json', envelope('FIXTURES', cases=[{'name': n, 'inputs': ins, 'expected': out} for n, ins, out in cases]))
    write('workload.json', envelope('WORKLOAD', seed='173', description='Immutable definitions only; no trading event generator', operations='NONE_CONTRACT_ONLY'))
    write('faults.json', envelope('FAULT_SCRIPT', events=[]))
    shutil.copyfile(ROOT / 'contracts/schemas/foundations.schema.json', OUT / 'foundations.schema.json')
    shutil.copyfile(ROOT / 'dependencies.lock.json', OUT / 'dependencies.lock.json')
    lock_hash = hashlib.sha256((OUT / 'dependencies.lock.json').read_bytes()).hexdigest()
    # This is a source/build-recipe identity, distinct from the final binary hash recorded in evidence.
    source_index = []
    for folder in ['core', 'tools', 'tests', 'cmake', 'dev', 'contracts']:
        for p in sorted((ROOT / folder).rglob('*')):
            if p.is_file() and '__pycache__' not in p.parts:
                source_index.append([p.relative_to(ROOT).as_posix(), hashlib.sha256(p.read_bytes()).hexdigest()])
    source_hash = hashlib.sha256(encoded(source_index)).hexdigest()
    build_hash = hashlib.sha256((ROOT / 'CMakeLists.txt').read_bytes() + (ROOT / 'CMakePresets.json').read_bytes()).hexdigest()
    revision = arguments.revision or subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
    bounds = dict(instruments=128, mbp_levels=10, searched_levels=5, recipes=256, local_depth=2, primitive_sources=32, resources=64, strategy_legs=26, candidates=8192, parents=64, children=256, native_choices=12, proxies=1, wave_atoms=256, search_nodes=10000, schedule_bins=60)
    bounds.update({k: str(v) for k, v in dict(frame_bytes=65536, config_bytes=8388608, event_bytes=1048576, records_per_event=16384, successor_packets=256, pool_bytes=134217728).items()})
    channels = [{'id': i, 'segment': i, 'epoch': '1', 'path_a': endpoint(10+i*3, i, 12000+i*3, 'UDP_UNICAST'), 'path_b': endpoint(11+i*3, i, 12001+i*3, 'UDP_UNICAST'), 'recovery': endpoint(12+i*3, i, 12002+i*3, 'TCP'), 'format': 'LAB_EXTENSION'} for i in range(1, 5)]
    transport = dict(gateway_queue=4096, report_retention=65536, replay_batch=1024, heartbeat_misses=3, new_credit_rate=1000, new_credit_burst=200, control_credit_rate=100, control_credit_burst=20, api_body_bytes=65536, api_connections=32, api_command_queue=1024, api_retained_events=10000, api_subscriber_bytes=1048576, idempotency_entries=100000, safety_keys=1000, planning_jobs=64, trace_queue=4096, event_queue=4096, retry_limit=3, catchup_limit=60)
    transport.update(staleness_policy='PAUSE_NEW_PROXY_KEEP_COMMITMENTS', retry_policy='BOUNDED_REVALIDATE', catchup_policy='BOUNDED_RELEASE', heartbeat_ns='1000000000', report_timeout_ns='3000000000', proxy_stale_ns='1000000000', retry_ns='10000000', capture_health_ns='1000000000')
    account = {'futures_cash': {'amount': '1000000', 'currency': 1}, 'broker_cash': {'amount': '1000000', 'currency': 1}, 'positions': []}
    config = envelope('FOUNDATION_CONFIGURATION', software={'contract_version': VERSION, 'config_version': '1', 'revision': revision, 'dirty_tree': source_hash, 'toolchain': 'Clang 18.1.8; LLD 18.1.8; Ubuntu 24.04 libstdc++; Python 3.12.7', 'software_hash': source_hash, 'build_hash': build_hash, 'lock_hash': lock_hash}, run_id=identity(1, 90), run_epoch='1', config_epoch='1', environment='SYNTHETIC_MARKET', clock_mode='VIRTUAL', qualification='CORRECTNESS_ONLY', bounds=bounds,
                      segments=[endpoint(i, i, 10000+i) for i in range(1, 5)], broker=endpoint(5, 5, 10005), channels=channels, websocket=endpoint(40, 0, 14000, 'WEBSOCKET'), rest=endpoint(41, 0, 14001, 'HTTP'), external_api=endpoint(42, 0, 14002, 'HTTP'), transport=transport,
                      streams=[{'name': name, 'algorithm': 'PCG32', 'version': '1', 'seed': str(100+i), 'stream': str(i)} for i, name in enumerate(['background', 'energy-delay', 'equity-delay', 'rates-delay', 'fx-delay', 'a-faults', 'b-faults', 'private-reports', 'broker', 'ws-rest'], 1)], tie_order='TIMESTAMP_THEN_INSERTION_ORDINAL', authoritative=account, client=account,
                      account_limits={'margin_cap': {'amount': '250000', 'currency': 1}, 'fee_cap': {'amount': '10000', 'currency': 1}, 'gross_cap': {'amount':'1000000','currency':1}, 'stress': [{'factor': 1, 'coefficient': rat(1), 'limit': rat(250000)}]},
                      parent_restrictions=['CLOSE_NAMED_INVENTORY_ONLY', 'APPROVED_SUBSTITUTIONS_ONLY', 'LISTED_STRATEGY_VECTOR', 'NO_FRACTIONAL_SHORTS'], producers=[{'producer': i, 'prefix': str(i), 'owner': role} for i, role in enumerate(['execution', 'market', 'collector'], 1)],
                      hosts=[{'role': role, 'host': identity(i, 91), 'boot': identity(i, 92), 'clock': '1', 'clock_domain': 'VIRTUAL_LOCAL'} for i, role in enumerate(['EXECUTION', 'MARKET', 'COLLECTOR'], 1)],
                      topology={'execution_host':identity(1,91), 'market_host':identity(2,91), 'collector_host':identity(3,91), 'consumer_vpc_reference':'network://lab/consumer', 'producer_vpc_reference':'network://lab/producer', 'mirroring_mode':'NSI_DIRECT_GENEVE', 'mirror_transport':'UDP_UNICAST', 'api_access':'LOOPBACK_TUNNEL', 'archive_private':True},
                      capture={'scope': 'NONE_CONTRACT_ONLY', 'storage_reference': 'artifact://local/contracts', 'retention_days': 7, 'spool_bytes': '134217728', 'expected_health': [1, 2, 3], 'failure_policy': 'DEGRADE_LOCAL'}, secret_references=['secret://lab/run-account', 'secret://api/read', 'secret://api/trade'])
    write('configuration.json', config)
    roles = {'catalog.json': 'CATALOG', 'profiles.json': 'PROFILES', 'evidence.json': 'EVIDENCE', 'rules.json': 'RULES', 'calendars.json': 'CALENDARS', 'fees-margin.json': 'FEES_MARGIN', 'holdings-scenarios.json': 'HOLDINGS_SCENARIOS', 'volumes.json': 'VOLUME_PROFILES', 'fixtures.json': 'FIXTURES', 'workload.json': 'WORKLOAD', 'faults.json': 'FAULT_SCRIPT', 'configuration.json': 'CONFIGURATION', 'foundations.schema.json': 'CONFIG_SCHEMA', 'dependencies.lock.json': 'BUILD_LOCK'}
    artifacts = [{'role': role, 'path': name, 'length': str((OUT/name).stat().st_size), 'sha256': hashlib.sha256((OUT/name).read_bytes()).hexdigest()} for name, role in sorted(roles.items())]
    index = [{k: a[k] for k in ('path', 'length', 'sha256')} for a in artifacts]
    root = hashlib.sha256(encoded(index).rstrip(b'\n')).hexdigest()
    write('bundle.json', envelope('FOUNDATION_BUNDLE', scope='CONTRACT_ONLY', artifacts=artifacts, root=root))
    print(f'CONTRACT_ONLY {len(instruments)} definitions {len(recipes)} recipes {root}')


if __name__ == '__main__':
    main()
