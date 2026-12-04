#!/usr/bin/env python3
"""Author the isolated atlas-contracts/2 corpus from pinned legacy input bytes.

Stable explicit ID reservations preserve all old instruments and recipes. Fraction
arithmetic defines economics, never floating point. Only catalog-contract-v2 is
written; legacy generators, artifacts and reviewed baselines remain untouched.
"""
import copy
import hashlib
import json
import subprocess
from pathlib import Path
from fractions import Fraction

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'scenarios/foundations'
OUT = ROOT / 'scenarios/catalog-contract-v2'
VERSION = 'atlas-contracts/2.0.0'
NEW = {
    85: ('LAB:CL:CAL:M02_M03', 48, [(2,1),(3,-1)]),
    86: ('LAB:SR3:CAL:M2_M3', 61, [(31,1),(32,-1)]),
    87: ('LAB:SR3:COARSE:M1', 30, []), 88: ('LAB:SR3:COARSE:M2',31,[]),
    89: ('LAB:SR3:COARSE:M3',32,[]),
    90: ('LAB:SR3:COARSE:SP12',61,[(87,1),(88,-1)]),
    91: ('LAB:SR3:COARSE:SP23',61,[(88,1),(89,-1)]),
    92: ('LAB:SR3:COARSE:BF',63,[(87,1),(88,-2),(89,1)]),
    93: ('LAB:6E:M1',30,[]), 94: ('LAB:6E:M2',31,[]),
    95: ('LAB:6E:CAL:M1_M2',48,[(93,1),(94,-1)]),
    96: ('LAB:6C:M1',30,[]), 97: ('LAB:6C:M2',31,[]),
    98: ('LAB:6C:CAL:M1_M2',48,[(96,1),(97,-1)]),
}


def encoded(value):
    """Encode the existing compact sorted JSON exact-byte representation."""
    return json.dumps(value,sort_keys=True,separators=(',',':'),ensure_ascii=False).encode()+b'\n'


def rat(value):
    """Reduce a literal decimal or fraction to the project's exact rational shape."""
    value=Fraction(value)
    return dict(n=str(value.numerator),d=str(value.denominator))


def number(value):
    """Read a stored rational independently of production C++ arithmetic."""
    return Fraction(int(value['n']),int(value['d']))


def iid(counter):
    """Keep the existing prefix/counter little-endian opaque instrument identity."""
    return ((1).to_bytes(8,'little')+counter.to_bytes(8,'little')).hex()


def write(path,value):
    """Write only within the new corpus, creating directories without touching legacy input."""
    path=OUT/path
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(encoded(value))


def reference(role,path):
    """Bind a corpus-relative artifact by exact bytes, including terminal whitespace."""
    data=(OUT/path).read_bytes()
    return dict(role=role,path=path,length=str(len(data)),sha256=hashlib.sha256(data).hexdigest())


def seal(artifacts,**fields):
    """Hash the unchanged path/length/hash root algorithm without its own descriptor."""
    index=[{k:a[k] for k in ('path','length','sha256')} for a in sorted(artifacts,key=lambda a:a['path'].encode())]
    root=hashlib.sha256(json.dumps(index,sort_keys=True,separators=(',',':')).encode()).hexdigest()
    return dict(fields,artifacts=artifacts,root=root)


def generate(publisher=False):
    """Construct the full financial inventory and hash-bound contract-only bundle."""
    documents={p.name:json.loads(p.read_bytes()) for p in BASE.glob('*.json')}
    c=copy.deepcopy(documents['catalog.json'])
    rules=copy.deepcopy(documents['rules.json'])
    profiles=copy.deepcopy(documents['profiles.json'])
    byid={int.from_bytes(bytes.fromhex(i['id'])[8:],'little'):i for i in c['instruments']}
    anchors={a['id']:a for a in c['anchors']}
    quotes={q['id']:q for q in c['quotes']}
    allocations={a['id']:a for a in c['allocations']}
    c['catalog_epoch']='2'
    for i in c['instruments']:
        i['catalog_epoch']='2'
        i['definition_version']=str(int(i['definition_version'])+1)
        i['lmm_ids']=[1,2] if i['kind'] in ('OPTION','OPTION_UDS') or 64 <= int.from_bytes(bytes.fromhex(i['id'])[8:],'little') <= 73 or i['family'] in ('AB','PK') else []
    for a in c['allocations']:
        a['leg_price_rule']=('PRESERVE_SOURCE_ECONOMICS' if a['implied'] else
            'EQUAL_SHIFT_FROZEN' if a['tag'] in ('FS_SETTLEMENT','SETTLEMENT_RELATIVE') else
            'ANCHOR_ALL_BUT_LAST_FROZEN' if a['tag']=='MIXED_TICK' else 'EXISTING_TAG_RULE')
        a['allow_private_off_tick']=a['tag']=='MIXED_TICK'
    for n in (58,60): anchors[n]['value']=rat(70)
    anchors[59]['value']=rat(0)
    quotes[59]['parameters']['affine'].update(divisor=rat(4),constant=rat(0),frozen_references=[])
    quotes[59]['parameters']['anchors']=[30,31,32,33]
    byid[59]['pricing']['quote_unit']='IMM_INDEX_POINT_CHANGE'
    byid[48]['aliases'].append('LAB:CL:CAL:M01_M02')
    byid[61]['aliases'].append('LAB:SR3:CAL:M1_M2')
    for n in range(30,34):
        byid[n]['matching_policy']=2
        byid[n]['multiplier']=rat(1000)
    for n in (58,59): byid[n]['matching_policy']=9
    for policy in c['matching']:
        if policy['algorithm']!='F':
            policy['direct_before_implied_at_equal_price']=False
            policy['tie_order']=['PRICE','STAGE_PRIORITY','TIME','INSERTION_ORDINAL']
        for stage in policy['stages']:
            if stage['stage']=='THRESHOLD_PRO_RATA': stage['minimum_displayed']='10'
    for source,new in [(8,9),(5,10)]:
        policy=copy.deepcopy(next(m for m in c['matching'] if m['id']==source))
        policy['id']=new
        for stage in policy['stages']:
            if stage['stage']=='LMM':stage['options_only']=False
        c['matching'].append(policy)
    dates=['2026-12-31','2027-03-31','2027-06-30','2027-09-30']
    for n,date in zip(range(30,34),dates):
        byid[n]['lifecycle'].update(maturity=date,settlement_date=date,expiry_utc=date+'T21:00:00Z',cutoff_utc=date+'T20:59:00Z')
        next(f for f in c['factors'] if f['id']==n)['date']=date
    for n,(alias,prototype,legs) in NEW.items():
        item=copy.deepcopy(byid[prototype]);byid[n]=item;c['instruments'].append(item)
        item.update(id=iid(n),aliases=[alias],source_identifier=alias,definition_version='1',
                    quote_policy=n,exposure_basis=n,direct_allocation=2*n,implied_allocation=2*n+1,
                    legal_recipes=[],profiles=[1,2] if n<87 else [8] if n<=92 else [9],
                    lmm_ids=[1,2] if n in (95,98) else [])
        item['legs']=[dict(instrument_id=iid(k),signed_contract_ratio=str(q)) for k,q in legs]
        item['groups']=[]
        if n in (87,88,89):item['matching_policy']=2
        elif n in (95,98):item['matching_policy']=10
        else:item['matching_policy']=1
        if n>=93:
            item.update(segment=4,endpoint=4,layout_channel=4,group='FX',product='6E' if n<96 else '6C',
                        base_currency=2 if n<96 else 3,quote_currency=1)
            item['multiplier']=rat(125000 if n<96 else 100000)
            item['lifecycle']['calendar']=4
        item['admission'].update(reference=n,settlement=n)
        item['admission']['margin']['amount']=str(5000 if not legs else 20000 if n==92 else 10000)
        item['admission']['fee_policy']=1
        reference_value=(Fraction('99.9525') if n==87 else Fraction('99.9450') if n==88 else
                         Fraction('99.9400') if n==89 else Fraction('1.10') if n in (93,94) else
                         Fraction('.74') if n in (96,97) else
                         sum(q*number(anchors[k]['value']) for k,q in legs))
        anchor=dict(id=n,instrument=iid(n),value=rat(reference_value),as_of=anchors[prototype]['as_of'])
        anchors[n]=anchor;c['anchors'].append(anchor)
        scale=5 if n>=93 else 4 if n>=87 else 2
        tick=Fraction('0.00001') if n in (95,98) else Fraction('0.00005') if n>=93 else Fraction('.005') if n in (88,89) else Fraction('.0025') if n>=87 else Fraction('.01')
        low,high=('-1','1.00001') if n in (95,98) else ('.01','11') if n>=93 else ('-100','101')
        pricing=item['pricing'];pricing.update(scale=scale,lower=rat(low),upper=rat(high))
        pricing['bands']=[dict(lower=rat(low),upper=rat(high),origin=rat(0),step=rat(tick))]
        if n>=93:pricing['quote_unit']='USD_PER_EUR' if n<96 else 'USD_PER_CAD'
        item['admission'].update(sell_guard=rat(low),buy_guard=rat('1' if n in (95,98) else '10' if n>=93 else '100'))
        if not legs:
            c['factors'].append(dict(id=n,instrument=iid(n),date=item['lifecycle']['maturity'],unit='NATIVE_CONTRACT'))
            factors=[n];direction=[1]
            quote=dict(id=n,tag='OUTRIGHT',parameters={})
        else:
            factors=[k for k,q in legs];direction=[q for k,q in legs]
            quote=copy.deepcopy(quotes[prototype]);quote['id']=n
            affine=quote['parameters'].get('affine',quote['parameters'])
            affine.update(sources=[iid(k) for k,q in legs],weights=[rat(q) for k,q in legs],
                divisor=rat(1),constant=rat(0),frozen_references=[],
                ask_source_sides=['BUY' if q>0 else 'SELL' for k,q in legs],
                bid_source_sides=['SELL' if q>0 else 'BUY' for k,q in legs])
        c['quotes'].append(quote)
        c['bases'].append(dict(id=n,label=alias,factors=factors,direction=[rat(q) for q in direction],
            progress_functional=[rat(Fraction(1,direction[0]))]+[rat(0)]*(len(direction)-1)))
        item['admission']['stress_rows']=[dict(factor=k,coefficient=rat(1),limit=rat(1000000)) for k in factors]
        for implied in (False,True):
            a=copy.deepcopy(allocations[(2*prototype)+int(implied)]);a['id']=2*n+int(implied)
            a['anchors']=[k for k,q in legs] if not implied and legs else []
            c['allocations'].append(a)
    # Every strategy lifecycle follows its first maturity and earliest constituent cut.
    for i in c['instruments']:
        if i['legs']:
            front=byid[int.from_bytes(bytes.fromhex(i['legs'][0]['instrument_id'])[8:],'little')]
            i['lifecycle'].update({k:front['lifecycle'][k] for k in ('maturity','settlement_date','expiry_utc','cutoff_utc')})
    for n,date in [(87,dates[0]),(88,dates[1]),(89,dates[2]),(93,dates[0]),(94,dates[1]),(96,dates[0]),(97,dates[1])]:
        byid[n]['lifecycle'].update(maturity=date,settlement_date=date,expiry_utc=date+'T21:00:00Z',cutoff_utc=date+'T20:59:00Z')
        next(f for f in c['factors'] if f['id']==n)['date']=date
    for item in c['instruments']:
        if item['legs']:
            first=int.from_bytes(bytes.fromhex(item['legs'][0]['instrument_id'])[8:],'little')
            item['lifecycle'].update({k:byid[first]['lifecycle'][k] for k in ('maturity','settlement_date','expiry_utc','cutoff_utc')})
    for p in profiles['profiles']:
        if p['id'] in (3,6):p['matching_policies'].append(9)
        if p['id'] in (1,2):
            p['allowed_constructions']=list(dict.fromkeys(p['allowed_constructions']+['BF_FROM_CALENDARS']))
    for n,name,source in [(8,'RATES_MIXED_TICK',1),(9,'FX_CALENDAR_LAB',1)]:
        p=copy.deepcopy(next(p for p in profiles['profiles'] if p['id']==source))
        p.update(id=n,name=name,native_depth=1,display_depth=1,client_depth=1,implied_levels=2,
            source_eligibility='DIRECT_CUSTOMER',native_recipes=[],displayed_recipes=[],
            allowed_constructions=['IN','OUT','BF_FROM_CALENDARS'] if n==8 else ['IN','OUT'],
            max_legs=3 if n==8 else 2,allow_recursive=False,same_tick_only=False,
            matching_policies=[1,2] if n==8 else [1,10])
        profiles['profiles'].append(p)
    for r in rules['recipes']:
        r['publication_policy']='NATIVE_AND_REQUIRED_LEG_TRADES';r['version']=str(int(r['version'])+1)
        for source in r['sources']:source['definition_version']=byid[int.from_bytes(bytes.fromhex(source['instrument'])[8:],'little')]['definition_version']
    # Explicit recipe inventory, no automatic closure or positional ID allocation.
    def pair(first,target,direction,sources,quantum=1):
        """Author a BUY/SELL pair with independent source pricing and legal consumption."""
        for sign,rid in [(1,first),(-1,first+1)]:
            r=copy.deepcopy(rules['recipes'][0]);r.update(id=rid,version='1',target=iid(target),
                side='BUY' if sign==1 else 'SELL',direction=direction,target_quantum=str(quantum),
                quote_policy=10000+rid,allocation_policy=20000+rid,
                publication_policy='STRATEGIES_ONLY' if direction=='BF_FROM_CALENDARS' else 'NATIVE_AND_REQUIRED_LEG_TRADES',
                displayed_eligible=direction!='OUT')
            r['sources']=[dict(instrument=iid(k),quantity=str(abs(q)),side='BUY' if sign*q>0 else 'SELL',
                definition_version=byid[k]['definition_version']) for k,q in sources]
            rules['recipes'].append(r);byid[target]['legal_recipes'].append(rid)
            c['quotes'].append(dict(id=10000+rid,tag='AFFINE',parameters=dict(
                sources=[iid(k) for k,q in sources],weights=[rat(q) for k,q in sources],divisor=rat(quantum),constant=rat(0),
                frozen_references=[],ask_source_sides=['BUY' if q>0 else 'SELL' for k,q in sources],
                bid_source_sides=['SELL' if q>0 else 'BUY' for k,q in sources])))
            a=copy.deepcopy(allocations[3]);a.update(id=20000+rid,leg_price_rule='JOINT_CALENDAR_SOURCE_ECONOMICS' if direction=='BF_FROM_CALENDARS' else 'PRESERVE_SOURCE_ECONOMICS',allow_private_off_tick=direction=='BF_FROM_CALENDARS')
            c['allocations'].append(a)
            for p in profiles['profiles']:
                if p['id'] in byid[target]['profiles']:
                    p['native_recipes'].append(rid)
                    if r['displayed_eligible']:p['displayed_recipes'].append(rid)
    for first,target,direction,sources in [(27,85,'IN',[(2,1),(3,-1)]),(29,86,'IN',[(31,1),(32,-1)]),
        (31,51,'BF_FROM_CALENDARS',[(48,1),(85,-1)]),(33,63,'BF_FROM_CALENDARS',[(61,1),(86,-1)]),
        (35,90,'IN',[(87,1),(88,-1)]),(37,91,'IN',[(88,1),(89,-1)]),
        (39,92,'IN',[(87,1),(88,-2),(89,1)]),(41,92,'BF_FROM_CALENDARS',[(90,1),(91,-1)]),
        (43,95,'IN',[(93,1),(94,-1)]),(45,98,'IN',[(96,1),(97,-1)])]:pair(first,target,direction,sources)
    rid=47
    for cal,a,b in [(85,2,3),(86,31,32),(90,87,88),(91,88,89),(95,93,94),(98,96,97)]:
        pair(rid,a,'OUT',[(cal,1),(b,1)]);pair(rid+2,b,'OUT',[(a,1),(cal,-1)]);rid+=4
    pair(71,87,'OUT',[(92,1),(88,2),(89,-1)])
    pair(73,88,'OUT',[(87,1),(89,1),(92,-1)],2)
    pair(75,89,'OUT',[(92,1),(87,-1),(88,2)])
    documents.update({'catalog.json':c,'rules.json':rules,'profiles.json':profiles})
    config=documents['configuration.json']
    from shared.catalog_v2_inventory import source_identity
    software,_=source_identity()
    build_recipe=dict(software_hash=software,lock_sha256=hashlib.sha256((BASE/'dependencies.lock.json').read_bytes()).hexdigest(),
        preset_file_sha256=hashlib.sha256((ROOT/'CMakePresets.json').read_bytes()).hexdigest(),package=VERSION)
    config.update(run_id=((90).to_bytes(8,'little')+(3 if publisher else 2).to_bytes(8,'little')).hex(),run_epoch='2',config_epoch='2')
    config['software'].update(contract_version=VERSION,config_version='2',software_hash=software,dirty_tree=software,
        revision=subprocess.check_output(['git','rev-parse','HEAD'],cwd=ROOT,text=True).strip(),
        build_hash=hashlib.sha256(encoded(build_recipe).rstrip(b'\n')).hexdigest())
    config.update(correction_policy='ECONOMIC_REVERSAL_PAUSE_V1',correction_fee_policy='RETAIN_CUMULATIVE_CHARGES_V1',
        futures_cash_policy='FEES_ONLY_NO_SETTLEMENT_V1',selection=dict(instrument_ids=sorted(i['id'] for i in c['instruments']),
            profile_ids=[p['id'] for p in profiles['profiles']],publication_channel_ids=[1,2,3,4],engine_channel_ids=[]))
    limits=dict(file_bytes='8388608',event_count=65536,event_payload_bytes=4096,order_refs=65536,json_depth=32,
        horizon_ns='86400000000000',max_delay_ns='3600000000000',max_jitter_ns='3600000000000',max_outage_ns='3600000000000',
        max_stall_ns='5000000000',report_fault_count=1000000,pending_kernel_events=262144,resting_orders=8192,
        pending_feed_packets=8192,pending_feed_bytes='16777216')
    config['scenario_binding']=dict(artifact_role='SCENARIO',schema_role='SCENARIO_SCHEMA',format_version='atlas-scenario/1',
        source_clock_id=1,time_origin='AFTER_MARKET_OPEN_COMMIT',invalid_event_policy='FAIL_RUN_BEFORE_EVENT_COMMIT',
        effective_configuration_sha256=hashlib.sha256(encoded(dict(native_depth=1,matching={i['id']:i['matching_policy'] for i in c['instruments']},background=None,public_feeds=None,
            implied_tie_order='STANDARD',correction_policy=config['correction_policy'],correction_fee_policy=config['correction_fee_policy'],
            futures_cash_policy=config['futures_cash_policy'])).rstrip(b'\n')).hexdigest(),limits=limits)
    for name,value in documents.items():
        if name=='bundle.json':continue
        if value.get('schema_version')=='atlas-contracts/1.0.0':value['schema_version']=VERSION
        write(Path('foundation')/name,value)
    schema=(ROOT/'contracts/schemas/foundations-v2.schema.json').read_bytes()
    (OUT/'foundation/foundations.schema.json').write_bytes(schema)
    # Retain the exact reviewed dependency lock rather than inventing a source identity.
    original=documents['bundle.json']
    refs=[]
    for a in original['artifacts']:
        path=a['path']
        if a['role']=='CONFIG_SCHEMA':path='foundations.schema.json'
        if a['role']=='BUILD_LOCK' or not (OUT/'foundation'/path).exists():
            (OUT/'foundation'/path).write_bytes((BASE/a['path']).read_bytes())
        data=(OUT/'foundation'/path).read_bytes()
        refs.append(dict(role=a['role'],path=path,length=str(len(data)),sha256=hashlib.sha256(data).hexdigest()))
    write(Path('foundation/empty-scenario.json'),dict(schema_version='atlas-scenario/1',events=[]))
    (OUT/'foundation/scenario-v1.schema.json').write_bytes((ROOT/'contracts/scenario-v1.schema.json').read_bytes())
    for role,path in [('SCENARIO','empty-scenario.json'),('SCENARIO_SCHEMA','scenario-v1.schema.json')]:
        data=(OUT/'foundation'/path).read_bytes()
        refs.append(dict(role=role,path=path,length=str(len(data)),sha256=hashlib.sha256(data).hexdigest()))
    write(Path('foundation/bundle.json'),seal(refs,kind=original['kind'],scope='CONTRACT_ONLY',schema_version=VERSION))
    scenario=dict(schema_version='atlas-scenario/1',events=[])
    if publisher:
        scenario.update(matching={byid[30]['id']:1},events=[dict(time_ns='0',type='PLACE',ref='liquidity-'+str(n),instrument=byid[n]['id'],side='SELL',price='70',quantity='5',tif='DAY') for n in (3,30)])
        # Exact ordered native fault cases retain A-only, B-only and both-path gaps.
        for at,path,loss in [(200000000,'A',10000),(400000000,'A',0),(400000000,'B',10000),
                             (600000000,'BOTH',10000),(800000000,'BOTH',0)]:
            scenario['events'].append(dict(time_ns=str(at),type='FAULT',fault='FEED',channel='103',
                feed='INCREMENTAL',path=path,loss_bp=str(loss),delay_ns='0',jitter_ns='0'))
        for at,state in [(300000000,'HALTED'),(500000000,'OPEN'),(700000000,'HALTED'),(900000000,'OPEN')]:
            scenario['events'].append(dict(time_ns=str(at),type='STATE',instrument=byid[30]['id'],state=state))
    write(Path('scenarios/empty.json'),scenario)
    # Outer v2 bundle retains legacy observational artifacts as provenance while
    # binding new economics/configuration/scenario/layout bytes explicitly.
    from shared.native_v2 import manifest as native_manifest, audit_source
    descriptor=(ROOT/'marketlab/cme-mdp3-v13.json').read_bytes()
    (OUT/'native').mkdir(parents=True,exist_ok=True)
    (OUT/'native/cme-mdp3-v13.json').write_bytes(descriptor)
    native=native_manifest(descriptor,reference('NATIVE_BYTE_LAYOUT','native/cme-mdp3-v13.json'))
    source=(ROOT/'marketlab/cme-mdp3-v13.xml').read_bytes()
    audit_source(source,descriptor)
    (OUT/'native/templates_v13.xml').write_bytes(source)
    provenance=json.loads((ROOT/'marketlab/cme-mdp3-v13.provenance.json').read_bytes())
    assert provenance['sha256']==hashlib.sha256(source).hexdigest()
    native['source'].update(retrieval_status='AUDITED',retrieval_utc=provenance['retrieval_utc'])
    native['audited']=True
    native['publisher'].update(state='TESTED',test_references=['tools/test_native_v2.py','marketlab/tests/native_live_test.cpp'])
    native['enabled_publication_channels']=[101,102,103,201,202,203,301,302,303]
    write(Path('native/layout.json'),native)
    outer_config=copy.deepcopy(config)
    old_shared=ROOT/'scenarios/shared'
    old_outer=json.loads((old_shared/'bundle.json').read_bytes())
    old_config=json.loads((old_shared/'configuration-v1b.json').read_bytes())
    outer_config['transport']=old_config['transport']
    outer_config['selection']['instrument_ids']=sorted(i['id'] for i in c['instruments'] if
        i['kind'] in ('FUTURE','STRATEGY','FUND') and all(byid[int.from_bytes(bytes.fromhex(l['instrument_id'])[8:],'little')]['kind']=='FUTURE' for l in i['legs']))
    from shared.migrate_scenario import effective_settings
    outer_config['scenario_binding']['effective_configuration_sha256']=effective_settings(scenario,c,outer_config)
    if publisher:
        outer_config['selection']['publication_channel_ids']+=[101,102,103,201,202,203,301,302,303]
    for segment in (1,2,3):
        def endpoint(index,protocol):
            """Assign the approved noncolliding stream endpoint/session/port topology."""
            result=copy.deepcopy(config['channels'][segment-1]['path_a'])
            result.update(id=201+10*(segment-1)+index,segment=segment,address='127.0.0.1',
                port=15000+100*segment+index+1,protocol=protocol,session=201+10*(segment-1)+index)
            return result
        outer_config['channels'].append(dict(id=100+segment,segment=segment,epoch='1',format='DOCUMENTED_SUBSET',
            path_a=endpoint(0,'UDP_UNICAST'),path_b=endpoint(1,'UDP_UNICAST'),recovery=endpoint(2,'TCP'),
            native=dict(layout_id=native['layout_id'],layout_sha256=reference('NATIVE_LAYOUT','native/layout.json')['sha256'],
                source_channel_id=segment,definition_channel_id=200+segment,snapshot_channel_id=300+segment,
                instrument_ids=sorted(i['id'] for i in c['instruments'] if i['segment']==segment and i['kind'] in ('FUTURE','STRATEGY') and
                    all(byid[int.from_bytes(bytes.fromhex(l['instrument_id'])[8:],'little')]['kind']=='FUTURE' for l in i['legs'])),
                definition_a=endpoint(3,'UDP_UNICAST'),definition_b=endpoint(4,'UDP_UNICAST'),
                snapshot_a=endpoint(5,'UDP_UNICAST'),snapshot_b=endpoint(6,'UDP_UNICAST'),
                definition_interval_ns='1000000000',snapshot_interval_ns='1000000000',max_datagram_bytes=1420,
                recovery_mode='LAB_ALRC_NATIVE_CUT_V1')))
    write(Path('configuration.json'),outer_config)
    outer_refs=[]
    overrides=dict(CONFIGURATION='configuration.json',FOUNDATION_BUNDLE='foundation/bundle.json',
        NATIVE_LAYOUT='native/layout.json',SHARED_SCHEMA='shared-v2.schema.json')
    (OUT/'shared-v2.schema.json').write_bytes((ROOT/'contracts/shared-v2.schema.json').read_bytes())
    for a in old_outer['artifacts']:
        destination=overrides.get(a['role'],a['path'])
        if a['role']=='RUN_MANIFEST_PROBE':destination='legacy-run-manifest-probe.json'
        if a['role'] not in overrides:
            (OUT/destination).parent.mkdir(parents=True,exist_ok=True)
            data=(old_shared/a['path']).read_bytes()
            if a['role']=='CLOCK_REGISTRY':
                clocks=json.loads(data)
                clocks['run_id']=config['run_id']
                native_clock=copy.deepcopy(clocks['source_clocks'][0])
                native_clock.update(source_clock_id=2,channels=[101,102,103,201,202,203,301,302,303],
                    domain='EXCHANGE_REPORTED',timescale='UTC',observed_latency_eligible=False,
                    timestamp_method='FROZEN_UTC_ORIGIN_PLUS_LOGICAL',
                    event_time_semantics='Simulated native SendingTime from frozen UTC mapping; not observed delivery time')
                clocks['source_clocks'].append(native_clock)
                local_clock=copy.deepcopy(next(clock for clock in clocks['local_clocks'] if clock['host_id']==config['topology']['market_host']))
                local_clock.update(clock_id=2,domain='UTC_REALTIME',timescale='UTC',timestamp_method='FROZEN_SIMULATED_UTC_MAPPING',purpose='Native timestamp representation only; no observed wall-clock latency claim')
                clocks['local_clocks'].append(local_clock)
                market=next(h for h in config['hosts'] if h['role']=='MARKET')
                stamp=dict(host_id=market['host'],boot_id=market['boot'],clock_id=1,clock_epoch='1',domain='VIRTUAL_LOGICAL',value_ns='0')
                clocks['mappings']=[dict(mapping_id=((3).to_bytes(8,'little')+(1).to_bytes(8,'little')).hex(),
                    monotonic=stamp,realtime=dict(stamp,clock_id=2,domain='UTC_REALTIME',value_ns='1796169600000000000'),
                    valid_from='0',valid_until='86400000000000',timescale='UTC',leap_smear='NONE',offset_error_ns='0',drift_error_ns='0',version='1')]
                data=encoded(clocks)
            if a['role']=='API_REQUEST':
                request=json.loads(data);request['run_id']=config['run_id'];data=encoded(request)
            (OUT/destination).write_bytes(data)
        outer_refs.append(reference(a['role'],destination))
    outer_refs.append(reference('NATIVE_BYTE_LAYOUT','native/cme-mdp3-v13.json'))
    outer_refs.append(reference('NATIVE_SCHEMA_SOURCE','native/templates_v13.xml'))
    (OUT/'scenario-v1.schema.json').write_bytes((ROOT/'contracts/scenario-v1.schema.json').read_bytes())
    outer_refs.append(reference('SCENARIO_SCHEMA','scenario-v1.schema.json'))
    outer_refs.append(reference('SCENARIO','scenarios/empty.json'))
    write(Path('bundle.json'),seal(outer_refs,kind='SHARED_CONTRACT_BUNDLE',schema_version=VERSION,scope='CONTRACT_ONLY',
        foundation_path='foundation/bundle.json',foundation_root=json.loads((OUT/'foundation/bundle.json').read_bytes())['root'],limits=old_outer['limits']))
    runtime=copy.deepcopy(outer_config);runtime['kind']='RUN_MANIFEST'
    runtime_refs=[dict(a,path='foundation/'+a['path']) for a in refs if a['role'] not in ('SCENARIO','SCENARIO_SCHEMA')]
    for role,path in [('SHARED_SCHEMA','shared-v2.schema.json'),('NATIVE_LAYOUT','native/layout.json'),
        ('NATIVE_BYTE_LAYOUT','native/cme-mdp3-v13.json'),('NATIVE_SCHEMA_SOURCE','native/templates_v13.xml'),('LAB_SCHEMA','lab-v1.json'),
        ('SCENARIO_SCHEMA','scenario-v1.schema.json'),('SCENARIO','scenarios/empty.json'),('CLOCK_REGISTRY','clock-registry.json')]:
        runtime_refs.append(reference(role,path))
    runtime['artifacts']=runtime_refs
    write(Path('run-manifest.json'),runtime)
    write(Path('inventory.json'),dict(instrument_count=len(c['instruments']),recipe_count=len(rules['recipes']),
        new_ids=list(NEW),catalog_epoch='2',native_capability='TESTED',engine_decoder='DECLARED'))


if __name__=='__main__':
    generate()
    OUT=OUT/'publisher'
    generate(publisher=True)
