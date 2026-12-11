"""Independent JSON Schema/C++ parity checks for isolated v2 representations.

Exercise every scripted action and fault shape without claiming runtime support.
Legacy bytes are never regenerated. The full pinned jsonschema implementation is
independent of the C++ restricted interpreter and uses the checked-in v2 schema.
"""
import copy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import unittest
import tempfile
import importlib.util

from jsonschema import Draft202012Validator

ROOT = Path(__file__).resolve().parents[2]


class CatalogV2Shapes(unittest.TestCase):
    """Compare trusted schema dispatch with the independent representation oracle."""

    @classmethod
    def setUpClass(cls):
        """Resolve the configured Linux probe and load immutable schema bytes once."""
        cls.schema = json.loads((ROOT / 'contracts/shared-v2.schema.json').read_bytes())
        cls.probe = Path(os.environ.get('ATLAS_BUILD', ROOT / 'build/linux-debug')) / 'atlas-contract-probe'
        if not cls.probe.exists():
            raise unittest.SkipTest('configured C++ contract probe unavailable')

    def agrees(self, kind, value, expected):
        """Require both independent validators to agree with the literal expected verdict."""
        schema = dict(self.schema, **{'$ref': '#/$defs/' + kind})
        python_ok = Draft202012Validator(schema).is_valid(value)
        result = subprocess.run([str(self.probe), '--shared-json', 'v2:' + kind],
                                input=json.dumps(value).encode(), capture_output=True)
        self.assertEqual(python_ok, expected, (kind, value))
        self.assertEqual(result.returncode == 0, expected, result.stderr.decode())

    def test_schema_documents(self):
        """All newly delivered schemas must themselves be valid draft-2020-12 schemas."""
        for name in ('shared-v2', 'scenario-v1', 'native-layout-v2', 'account-recovery-v2'):
            Draft202012Validator.check_schema(json.loads((ROOT / 'contracts' / (name + '.schema.json')).read_bytes()))

    def test_all_actions_and_faults(self):
        """Pin exact variant fields, including all ten faults and empty scenarios."""
        instrument = '01000000000000000100000000000000'
        actions = [
            dict(type='PLACE',ref='order-1',instrument=instrument,side='BUY',price='70.00',quantity='5',tif='DAY'),
            dict(type='CANCEL',ref='order-1'),
            dict(type='STATE',instrument=instrument,state='OPEN'),
            dict(type='CORRECT',endpoint='4',target='LATEST_CLIENT_EXECUTION'),
        ]
        faults = {
            'FEED':dict(channel='203',feed='DEFINITION',path='BOTH',loss_bp='0',delay_ns='0',jitter_ns='0'),
            'DISCONNECT':dict(endpoint='5'), 'OUTAGE':dict(endpoint='4',duration_ns='1'),
            'REPORT_DELAY':dict(endpoint='1',delay_ns='1'),
            'REPORT_DUPLICATE':dict(endpoint='2',count='1'),
            'REPORT_DROP':dict(endpoint='3',count='1'), 'PARTIAL_WRITE':dict(endpoint='5'),
            'FORWARDING_HOLD':dict(endpoint='4',delay_ns='1'),
            'STALE_HOLDINGS':dict(stale='TRUE'), 'STALL':dict(duration_ns='1')}
        actions += [dict(type='FAULT',fault=k,**v) for k,v in faults.items()]
        self.agrees('Scenario',dict(schema_version='atlas-scenario/1',events=[]),True)
        for action in actions:
            event = dict(action,time_ns='0')
            self.agrees('ScenarioEvent',event,True)
            invalid = dict(event,unexpected=True)
            self.agrees('ScenarioEvent',invalid,False)
            invalid = dict(event,time_ns='-1')
            self.agrees('ScenarioEvent',invalid,False)
            invalid = copy.deepcopy(event)
            del invalid[next(k for k in event if k not in ('type','time_ns'))]
            self.agrees('ScenarioEvent',invalid,False)
        self.agrees('ScenarioEvent',dict(type='FAULT',fault='UNKNOWN',time_ns='0'),False)

    def agrees_v3(self, kind, value, expected):
        """Like `agrees`, against the proposed v3 schema and the probe's `v3:` registry."""
        schema = json.loads((ROOT / 'contracts/shared-v3.schema.json').read_bytes())
        python_ok = Draft202012Validator(dict(schema, **{'$ref': '#/$defs/' + kind})).is_valid(value)
        result = subprocess.run([str(self.probe), '--shared-json', 'v3:' + kind],
                                input=json.dumps(value).encode(), capture_output=True)
        self.assertEqual(python_ok, expected, (kind, value))
        self.assertEqual(result.returncode == 0, expected, result.stderr.decode())

    def test_scenario_v2_faults(self):
        """atlas-scenario/2 (v3 only) adds FENCE_DROP and LATE_GROUP to every v1 event shape."""
        scenario_v2 = json.loads((ROOT / 'contracts/scenario-v2.schema.json').read_bytes())
        Draft202012Validator.check_schema(scenario_v2)
        self.assertEqual(scenario_v2['$ref'], '#/$defs/ScenarioV2')
        new = [dict(type='FAULT', fault='FENCE_DROP', endpoint='1', count='0', time_ns='0'),
               dict(type='FAULT', fault='FENCE_DROP', endpoint='2', count='1000000', time_ns='5'),
               dict(type='FAULT', fault='LATE_GROUP', endpoint='1', time_ns='0')]
        for event in new:
            self.agrees_v3('ScenarioEventV2', event, True)
            # Not part of atlas-scenario/1 in either owning vocabulary.
            self.agrees('ScenarioEvent', event, False)
            self.agrees_v3('ScenarioEvent', event, False)
            self.agrees_v3('ScenarioEventV2', dict(event, unexpected=True), False)
            missing = copy.deepcopy(event)
            del missing['endpoint']
            self.agrees_v3('ScenarioEventV2', missing, False)
        # Every v1 shape stays valid in format two.
        self.agrees_v3('ScenarioEventV2', dict(type='FAULT', fault='REPORT_DROP', endpoint='3',
                                               count='1', time_ns='0'), True)
        for bad in (dict(new[0], count='01'), dict(new[0], count='-1'), dict(new[0], endpoint='0'),
                    {k: v for k, v in new[0].items() if k != 'count'}, dict(new[2], count='1')):
            self.agrees_v3('ScenarioEventV2', bad, False)
        self.agrees_v3('ScenarioV2', dict(schema_version='atlas-scenario/2', events=new), True)
        self.agrees_v3('ScenarioV2', dict(schema_version='atlas-scenario/1', events=[]), False)
        self.agrees_v3('Scenario', dict(schema_version='atlas-scenario/2', events=[]), False)
        # The scenario-v2 root is the compiled shared-v3 vocabulary with only its identity
        # and root reference changed: core loads ScenarioV2 from shared_v3_schema.inc, so a
        # drifting root file would validate scenarios differently from the core. Compared
        # parsed (minus $id/$ref) and byte for byte after swapping those two members.
        shared_v3_bytes = (ROOT / 'contracts/shared-v3.schema.json').read_bytes()
        scenario_v2_bytes = (ROOT / 'contracts/scenario-v2.schema.json').read_bytes()
        shared_v3 = json.loads(shared_v3_bytes)
        identity = lambda document: {k: v for k, v in document.items() if k not in ('$id', '$ref')}
        self.assertEqual(identity(scenario_v2), identity(shared_v3))
        root = '"$id":"https://atlasroute.invalid/contracts/{}.schema.json","$ref":"#/$defs/{}"'
        self.assertEqual(shared_v3_bytes.count(root.format('shared-v3', 'SharedBundle').encode()), 1)
        self.assertEqual(scenario_v2_bytes,
                         shared_v3_bytes.replace(root.format('shared-v3', 'SharedBundle').encode(),
                                                 root.format('scenario-v2', 'ScenarioV2').encode()))
        # Only the v3 binding names format two; the released v2 binding does not.
        self.assertEqual(json.loads((ROOT / 'contracts/shared-v3.schema.json').read_bytes())
                         ['$defs']['ScenarioBinding']['properties']['format_version'],
                         {'enum': ['atlas-scenario/1', 'atlas-scenario/2']})
        self.assertEqual(self.schema['$defs']['ScenarioBinding']['properties']['format_version'],
                         {'const': 'atlas-scenario/1'})

    def test_selection_bounds_and_identity(self):
        """Distinct channels/instruments and nonempty publication selection are mandatory."""
        selection=dict(instrument_ids=['01000000000000000100000000000000'],profile_ids=[1],
                       publication_channel_ids=[103,203,303],engine_channel_ids=[])
        self.agrees('Selection',selection,True)
        self.agrees('Selection',dict(selection,publication_channel_ids=[103,103]),False)
        self.agrees('Selection',dict(selection,engine_channel_ids=[0]),False)
        self.agrees('Selection',dict(selection,publication_channel_ids=[]),False)
        self.agrees('Selection',dict(selection,profile_ids=list(range(1,130))),False)

    def test_v2_recovery_policy_and_futures_cash(self):
        """Require explicit accounting policies and reject futures principal settlements."""
        recovery=json.loads((ROOT/'scenarios/shared/account-recovery.json').read_bytes())
        recovery.update(format_version=2,children=[],executions=[],corrections=[],pending_corrections=[],
            accounting_revision='1',correction_policy='ECONOMIC_REVERSAL_PAUSE_V1',
            correction_fee_policy='RETAIN_CUMULATIVE_CHARGES_V1',futures_cash_policy='FEES_ONLY_NO_SETTLEMENT_V1')
        del recovery['terminal_residuals']
        self.agrees('AccountRecovery',recovery,True)
        instrument='01000000000000000100000000000000'
        group=dict(execution_id=instrument,child_id=instrument,group_version=1,instrument_id=instrument,
            target_quantity='5',target_price=dict(n='70',d='1'),cumulative_target_quantity='5',target_leaves='0',
            posting_legs=[dict(instrument_id=instrument,quantity_domain='CONTRACT',signed_position_steps='5',
                allocated_price=dict(n='70',d='1'),allocation_policy_id=2,posting_role='POSITION')],
            settlements=[],cumulative_fees=[dict(amount='5',currency=1)],allocation_views=[])
        frozen=dict(content_sha256=hashlib.sha256(json.dumps(group,sort_keys=True,separators=(',',':')).encode()).hexdigest(),group=group)
        recovery['executions']=[dict(origin_execution_id=instrument,child_id=instrument,instrument_id=instrument,
            quantity_domain='CONTRACT',original_group=frozen,historical_target_quantity='5',status='ACTIVE',
            active_group=copy.deepcopy(frozen),economic_target_quantity='5',applied_correction_ids=[])]
        self.agrees('AccountRecovery',recovery,True)
        invalid=copy.deepcopy(recovery);del invalid['futures_cash_policy']
        self.agrees('AccountRecovery',invalid,False)
        invalid=copy.deepcopy(recovery)
        settlement=dict(currency_id=1,exact=dict(n='-350000',d='1'),rounded=dict(amount='-350000',currency=1),residual=dict(n='0',d='1'))
        invalid['executions'][0]['original_group']['group']['settlements']=[settlement]
        self.agrees('AccountRecovery',invalid,False)
        invalid['account_scope']='BROKER'
        self.agrees('AccountRecovery',invalid,True)
        invalid=copy.deepcopy(recovery)
        invalid['executions'][0]['status']='BUSTED'
        self.agrees('AccountRecovery',invalid,False)

    def test_stream_watermarks_are_distinct_from_actionable_cuts(self):
        """V2 results require canonical delivery high-waters including zero-output streams."""
        result=dict(run_id='5a000000000000000200000000000000',configuration_root='1'*64,lifecycle='SEALED',
            qualification='CORRECTNESS_ONLY',packet_completeness='UNKNOWN',trace_completeness='UNKNOWN',
            artifacts=[],unresolved_children=[],final_public_cuts=[],quality_reasons=[],success=True)
        self.agrees('RunResult',result,False)
        result['stream_packet_watermarks']=[dict(channel_id=203,channel_epoch='1',last_canonical_sequence='0')]
        self.agrees('RunResult',result,True)
        self.agrees('RunResult',dict(result,stream_packet_watermarks=[dict(channel_id=203,channel_epoch='0',last_canonical_sequence='1')]),False)

    def test_explicit_migration_and_policy_ambiguity(self):
        """Preserve literal script order/bytes, derive a new run and refuse ambiguous T policies."""
        script=ROOT/'tools/shared/migrate_scenario.py'
        spec=importlib.util.spec_from_file_location('atlas_migrate_scenario',script)
        module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
        catalog=json.loads((ROOT/'scenarios/catalog-contract-v2/foundation/catalog.json').read_bytes())
        manifest=json.loads((ROOT/'scenarios/catalog-contract-v2/run-manifest.json').read_bytes())
        source=dict(schema_version='marketlab-scenario/1',events=[
            dict(time_ns='1',type='PLACE',ref='alpha',instrument='LAB:CL:M01',side='BUY',price='70',quantity='3',tif='DAY'),
            dict(time_ns='2',type='CANCEL',ref='alpha'),
            dict(time_ns='0',type='STATE',instrument='LAB:CL:M01',state='OPEN')])
        migrated,_=module.migrate(source,catalog,manifest,{},None)
        self.assertEqual([e['time_ns'] for e in migrated['events']],['1','2','0'])
        ambiguous=dict(source,matching={'LAB:AB:DIRECT':'T'})
        with self.assertRaisesRegex(ValueError,'POLICY_AMBIGUITY'):
            module.migrate(ambiguous,catalog,manifest,{},None)
        explicit,_=module.migrate(ambiguous,catalog,manifest,{'LAB:AB:DIRECT':9},None)
        self.assertEqual(list(explicit['matching'].values()),[9])
        with self.assertRaisesRegex(ValueError,'AMBIGUOUS_FLOW_CONTEXT'):
            module.archive_stream('unknown','DEFINITION',[])
        with tempfile.TemporaryDirectory(prefix='atlas-migration-check-') as temporary:
            folder=Path(temporary);original=json.dumps(source,indent=2).encode();(folder/'old.json').write_bytes(original)
            result=subprocess.run([str(Path(os.sys.executable)),str(script),'--source',str(folder/'old.json'),
                '--catalog',str(ROOT/'scenarios/catalog-contract-v2/foundation/catalog.json'),
                '--manifest',str(ROOT/'scenarios/catalog-contract-v2/run-manifest.json'),'--output',str(folder/'new')],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual((folder/'old.json').read_bytes(),original)
            self.assertEqual((folder/'new/legacy-scenario.json').read_bytes(),original)
            output=json.loads((folder/'new/run-manifest.json').read_bytes())
            self.assertNotEqual(output['run_id'],manifest['run_id'])
            checked=subprocess.run([str(self.probe),'--run-contract-only',str(folder/'new/run-manifest.json')],capture_output=True,text=True)
            self.assertEqual(checked.returncode,0,checked.stderr)
