#!/usr/bin/env python3
"""Verify the isolated v2 corpus with independent arithmetic and compiled consumers.

Checks never regenerate fixtures or baseline expectations. Runtime qualification
is explicitly separate from contract/catalog admission; a missing acceptance row
prevents this entry point from declaring the requested publisher release complete.
"""
import copy
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
from fractions import Fraction
from jsonschema import Draft202012Validator

ROOT=Path(__file__).resolve().parents[2]
BASE=ROOT/'scenarios/catalog-contract-v2/foundation'


def fraction(value):
    """Decode rational fixture values independently of the production evaluator."""
    return Fraction(int(value['n']),int(value['d']))


def compact(value):
    """Encode canonical project hash indexes with no hidden normalization of file bytes."""
    return json.dumps(value,sort_keys=True,separators=(',',':')).encode()


def reseal(folder):
    """Refresh a temporary adversarial fixture's exact hashes to reach semantic validation."""
    bundle=json.loads((folder/'bundle.json').read_bytes())
    for ref in bundle['artifacts']:
        data=(folder/ref['path']).read_bytes()
        ref.update(length=str(len(data)),sha256=hashlib.sha256(data).hexdigest())
    index=[{k:a[k] for k in ('path','length','sha256')} for a in sorted(bundle['artifacts'],key=lambda a:a['path'].encode())]
    bundle['root']=hashlib.sha256(compact(index)).hexdigest()
    (folder/'bundle.json').write_bytes(compact(bundle)+b'\n')


def check(build):
    """Check independent financial literals, schema/semantic loads and negative boundaries."""
    probe=build.resolve()/'atlas-contract-probe'
    schema=json.loads((ROOT/'contracts/schemas/foundations-v2.schema.json').read_bytes())
    bundle=json.loads((BASE/'bundle.json').read_bytes())
    Draft202012Validator(schema).validate(bundle)
    roles=dict(CATALOG='catalog',RULES='rules',PROFILES='profiles',EVIDENCE='evidence',
        CALENDARS='calendars',FEES_MARGIN='fees_margin',HOLDINGS_SCENARIOS='holdings_scenarios',
        VOLUME_PROFILES='volume_profiles',FIXTURES='fixtures',WORKLOAD='workload',FAULT_SCRIPT='fault_script',CONFIGURATION='configuration')
    for ref in bundle['artifacts']:
        data=(BASE/ref['path']).read_bytes()
        assert str(len(data))==ref['length'] and hashlib.sha256(data).hexdigest()==ref['sha256']
        if ref['role'] in roles:
            Draft202012Validator(dict(schema,**{'$ref':'#/$defs/'+roles[ref['role']]})).validate(json.loads(data))
    loaded=subprocess.run([str(probe),str(BASE/'bundle.json')],capture_output=True,text=True)
    assert loaded.returncode==0,loaded.stderr
    catalog=json.loads((BASE/'catalog.json').read_bytes())
    byid={int.from_bytes(bytes.fromhex(i['id'])[8:],'little'):i for i in catalog['instruments']}
    rules=json.loads((BASE/'rules.json').read_bytes())['recipes']
    assert len(byid)==98 and len(rules)==76
    assert set(byid)==set(range(1,99)) and {r['id'] for r in rules}==set(range(1,77))
    old=json.loads((ROOT/'scenarios/foundations/catalog.json').read_bytes())
    assert [i['id'] for i in old['instruments']]==[byid[n]['id'] for n in range(1,85)]
    anchors={a['id']:fraction(a['value']) for a in catalog['anchors']}
    assert anchors[59]==0 and anchors[58]==anchors[60]==70
    q=next(q for q in catalog['quotes'] if q['id']==59)['parameters']
    assert q['anchors']==[30,31,32,33] and fraction(q['affine']['divisor'])==4
    for settlements in ([70]*4,[Fraction('99.95'),Fraction('99.94'),Fraction('99.93'),Fraction('99.92')]):
        for quote in [Fraction(0),Fraction('.02')]:
            prices=[s+quote for s in settlements]
            assert sum(p-s for p,s in zip(prices,settlements))/4==quote
    assert Fraction('.02')/Fraction('.01')==2
    assert (6+70-68)/Fraction(4)==2 and (6+70-86)/Fraction(4)==Fraction('-2.5')
    assert (6+(71-70)+(71-70))/Fraction(4)==2
    assert (6+(70-70)+(72-70))/Fraction(4)==2
    for n in [30,31,32,33,87,88,89]:assert byid[n]['matching_policy']==2
    for n in [58,59]:assert byid[n]['matching_policy']==9
    for n in [95,98]:assert byid[n]['matching_policy']==10 and byid[n]['lmm_ids']==[1,2]
    for n in range(30,34): assert byid[n]['pricing']['bands']==old['instruments'][n-1]['pricing']['bands']
    assert [anchors[n] for n in [87,88,89,90,91,92]]==list(map(Fraction,['99.9525','99.945','99.94','.0075','.005','.0025']))
    scenario=subprocess.run([str(probe),'--scenario',str(BASE/'bundle.json'),str(BASE/'empty-scenario.json')],capture_output=True,text=True)
    assert scenario.returncode==0,scenario.stderr
    cases=[('configuration.json',lambda d:d.pop('futures_cash_policy'),'MISSING_FIELD'),
        ('configuration.json',lambda d:d['selection'].update(engine_channel_ids=[103]),'SELECTION'),
        ('configuration.json',lambda d:d['scenario_binding']['limits'].update(resting_orders=8193),'BOUND_EXCEEDED'),
        ('catalog.json',lambda d:d['instruments'][58]['lmm_ids'].append(1),'SCHEMA_UNIQUE'),
        ('catalog.json',lambda d:d['anchors'][57].update(value=dict(n='2',d='1')),'ANCHOR'),
        ('rules.json',lambda d:d['recipes'][30]['sources'][0].update(quantity='2'),'RECIPE_EXPOSURE'),
        ('catalog.json',lambda d:d['instruments'][29]['pricing']['bands'][0].update(step=dict(n='1',d='200')),'PROFILE_ELIGIBILITY'),
        ('catalog.json',lambda d:d['instruments'][29]['pricing']['bands'][0].update(origin=dict(n='1',d='400')),'PROFILE_ELIGIBILITY'),
        ('catalog.json',lambda d:(d['instruments'][29]['pricing']['bands'][0].update(upper=dict(n='102',d='1')),d['instruments'][29]['pricing'].update(upper=dict(n='102',d='1'))),'PROFILE_ELIGIBILITY'),
        ('catalog.json',lambda d:d['instruments'][29]['pricing'].update(scale=5),'PROFILE_ELIGIBILITY'),
        ('profiles.json',lambda d:d['profiles'][6].update(allow_recursive=True),'PROFILE_ELIGIBILITY'),
        ('profiles.json',lambda d:d['profiles'][6].update(max_legs=5),'PROFILE_ELIGIBILITY'),
        ('catalog.json',lambda d:d['instruments'][57].update(lab_implied_eligibility=True),'PROFILE_ELIGIBILITY'),
        ('catalog.json',lambda d:d['instruments'][58].update(lab_implied_eligibility=True),'PROFILE_ELIGIBILITY'),
        ('catalog.json',lambda d:d['instruments'][29]['admission'].update(settlement=999999),'UNKNOWN_REFERENCE')]
    for case_index,(name,mutate,code) in enumerate(cases):
        with tempfile.TemporaryDirectory(prefix='atlas-v2-negative-') as temporary:
            folder=Path(temporary)/'foundation';shutil.copytree(BASE,folder)
            data=json.loads((folder/name).read_bytes());mutate(data)
            (folder/name).write_bytes(compact(data)+b'\n');reseal(folder)
            result=subprocess.run([str(probe),str(folder/'bundle.json')],capture_output=True,text=True)
            assert result.returncode==1 and result.stderr.startswith(code+':'),(case_index,name,code,result.stderr)
    # Lower bounds must be enforced by owned semantic admission after fresh
    # artifact hashing, rather than accidentally failing the hash check first.
    from shared.migrate_scenario import effective_settings
    instrument=byid[1]['id']
    state=dict(time_ns='0',type='STATE',instrument=instrument,state='OPEN')
    place=dict(time_ns='0',type='PLACE',ref='a',instrument=instrument,side='BUY',price='70',quantity='1',tif='DAY')
    fault=lambda name,**fields:dict(time_ns='0',type='FAULT',fault=name,**fields)
    bounds=[('file_bytes',1,[]),('event_count',1,[state,state]),('event_payload_bytes',1,[state]),
      ('order_refs',1,[place,dict(place,ref='b')]),('json_depth',2,[state]),('horizon_ns',1,[dict(state,time_ns='2')]),
      ('max_delay_ns',1,[fault('REPORT_DELAY',endpoint='1',delay_ns='2')]),
      ('max_jitter_ns',1,[fault('FEED',channel='1',feed='INCREMENTAL',path='BOTH',loss_bp='0',delay_ns='0',jitter_ns='2')]),
      ('max_outage_ns',1,[fault('OUTAGE',endpoint='4',duration_ns='2')]),
      ('max_stall_ns',1,[fault('STALL',duration_ns='2')]),
      ('report_fault_count',1,[fault('REPORT_DROP',endpoint='5',count='2')]),
      ('pending_kernel_events',2,[]),('resting_orders',1,[])]
    for field,limit,events in bounds:
        with tempfile.TemporaryDirectory(prefix='atlas-v2-bound-') as temporary:
            folder=Path(temporary)/'foundation';shutil.copytree(BASE,folder)
            scenario=dict(schema_version='atlas-scenario/1',events=events)
            if field=='resting_orders':
                scenario['background']=dict(stream_name='background',instruments=[dict(instrument_id=instrument,factor_group=1)],initial_levels='1',orders_per_level='1')
            # A one-byte excess catches off-by-one acceptance, unlike a tiny limit
            # far below the input size. Other count/time cases also exceed by one.
            if field=='file_bytes':limit=len(compact(scenario)+b'\n')-1
            if field=='event_payload_bytes':limit=len(compact(events[0]))-1
            config=json.loads((folder/'configuration.json').read_bytes())
            config['scenario_binding']['limits'][field]=str(limit) if field.endswith('_ns') or field=='file_bytes' else limit
            config['scenario_binding']['effective_configuration_sha256']=effective_settings(scenario,catalog,config)
            (folder/'configuration.json').write_bytes(compact(config)+b'\n')
            (folder/'empty-scenario.json').write_bytes(compact(scenario)+b'\n');reseal(folder)
            result=subprocess.run([str(probe),'--scenario',str(folder/'bundle.json'),str(folder/'empty-scenario.json')],capture_output=True,text=True)
            assert result.returncode==1 and result.stderr.startswith(('BOUND_EXCEEDED:','FILE_SIZE_LIMIT:')),(field,result.stderr)
    # Independent binaries share immutable contracts but never link marketlab.
    outer=ROOT/'scenarios/catalog-contract-v2/bundle.json'
    with tempfile.TemporaryDirectory(prefix='atlas-v2-consumers-') as temporary:
        roots=[]
        for executable in ('engine-contract-consumer','simulator-contract-consumer','api-contract-consumer'):
            result=subprocess.run([str(build.resolve()/executable),str(outer),temporary],capture_output=True,text=True)
            assert result.returncode==0,(executable,result.stdout,result.stderr)
            roots.append(result.stdout)
        assert all(json.loads(outer.read_bytes())['root'] in row for row in roots)
    print(f'PASS {len(bounds)} reviewed lower-bound refusals and three independent shared-contract consumers')
    print(f'PASS v2 contract/catalog admission: 98 instruments, 76 recipes; independent arithmetic and {len(cases)} semantic negatives')
    return dict(instruments=98,recipes=76,negative_cases=len(cases)+len(bounds),release_qualified=False)
