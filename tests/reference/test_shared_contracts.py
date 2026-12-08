"""Independent focused Task 1B protocol/schema/evidence verification.

The byte decoder is separately written from the published field tables; it does not
import production traversal/registry generators. Complete 1C randomized adversarial
qualification and external affected-consumer review remain separately recorded.
"""
import copy
import hashlib
import importlib.util
import json
import os
import pathlib
import struct
import subprocess
import tempfile
import unittest
from fractions import Fraction
from jsonschema import Draft202012Validator
ROOT=pathlib.Path(__file__).resolve().parents[2]
BASE=ROOT/'scenarios/shared'
BUILD=pathlib.Path(os.environ.get('ATLAS_BUILD',ROOT/'build/linux-debug'))


def compact(v):
    """Encode restricted canonical JSON independently of the C++ serializer."""
    return json.dumps(v,sort_keys=True,ensure_ascii=False,separators=(',',':')).encode()


def load(p):
    """Read a checked-in JSON artifact as owned test data."""
    return json.loads(p.read_bytes())


class IndependentReader:
    """Bounds-checked read-side reference, independent of the C++ codec visitor."""
    def __init__(self,data):
        """Retain immutable bytes and an explicit byte cursor."""
        self.data=data;self.at=0

    def take(self,n):
        """Reject short data before slicing or allocating nested values."""
        assert 0<=n<=len(self.data)-self.at
        b=self.data[self.at:self.at+n];self.at+=n;return b

    def number(self,fmt):
        """Decode one standard-width little-endian primitive."""
        return struct.unpack('<'+fmt,self.take(struct.calcsize('<'+fmt)))[0]

    def fields(self,table):
        """Follow a separately transcribed ordered record table."""
        return [self.field(t) for t in table.split()]

    def field(self,t):
        """Decode strict optionals, lengths, identity bytes and reduced rationals."""
        if t in ('B','H','I','Q','q'):return self.number(t)
        if t=='id':
            v=self.take(16);assert any(v);return v.hex()
        if t=='hash':
            v=self.take(32);assert any(v);return v.hex()
        if t=='rat':
            n,d=self.number('q'),self.number('q');assert d>0 and Fraction(n,d).numerator==n and Fraction(n,d).denominator==d;return Fraction(n,d)
        if t.startswith('?'):
            flag=self.number('B');assert flag in (0,1);return self.field(t[1:]) if flag else None
        if t.startswith('blob'):
            n=self.number('I');assert n<=int(t[4:]);return self.take(n)
        if t.startswith('text'):
            n=self.number('H');assert n<=int(t[4:]);v=self.take(n).decode('utf8');assert '\0' not in v;return v
        if t.startswith('vec:'):
            _,name,maximum=t.split(':');n=self.number('H');assert n<=int(maximum);return [self.field(name) for _ in range(n)]
        return self.fields(TABLE[t])


TABLE={
'money':'I q','limits':'Q H I I I I I I H I','cut':'I Q Q I Q','fence':'id vec:cut:128','recovery':'id Q Q Q Q','state':'Q Q Q B ?H B money','leg':'id B Q','original':'Q H blob60000','posting':'id q rat I','settlement':'I rat money rat','view':'H id q rat I B','source':'I Q B q','stamp':'id id I Q B q ?id','entity':'H id'}
GATEWAY=['id id Q Q hash hash blob256','id id Q Q Q hash limits','id id id Q Q B B B Q q','id id','id ?id','id Q Q H','Q ?Q','?id ?id ?Q H text256','id id ?id ?Q state ?fence','id id id I H H hash blob60000','id id id id I ?id H','id Q Q vec:original:1024 B','id H ?id','id Q fence','id id I H vec:leg:26','id id id B','id id','id id B ?q ?q B','id ?Q','id id recovery H H hash blob60000']
MARKET=['id H H hash blob1024','id Q Q B B B ?H ?q ?Q','id Q Q ?id q Q B ?source ?id B','?id ?I H B H ?B Q','I Q']
RECOVERY=['vec:id:128 ?cut','id cut H H hash blob60000','id cut hash','H text256']
JOURNAL=['H blob33554426','id I Q id ?Q H stamp vec:entity:128 H text256 ?cut ?q','id id B B text256','id stamp stamp q q text64 text64 Q Q Q','I Q stamp text64 text128 B text256 Q Q Q Q Q B ?Q ?Q ?Q text128 B','Q I id Q stamp','id stamp stamp ?id','I Q Q I id vec:id:16 hash','id hash Q Q B','id I H H H hash blob60000']
GROUP='id id I id Q rat Q Q vec:posting:128 vec:settlement:64 vec:money:8 ?fence vec:view:128'


def decode_independent(family,data):
    """Assert framing offsets and consume every payload byte using independent tables."""
    r=IndependentReader(data)
    if family=='gateway':
        length,version,tag=r.number('I'),r.number('H'),r.number('H');assert length==len(data) and version==1
        r.fields('id Q Q I');r.fields(GATEWAY[tag-1])
    elif family=='market':
        assert r.take(4)==b'ALMD';assert r.number('I')==len(data);assert r.number('H')==1;assert r.number('H')==0;r.fields('id I Q Q');count=r.number('H')
        for _ in range(count):
            start=r.at;n=r.number('I');tag=r.number('H');assert r.number('H')==0;assert r.number('Q')>0;r.fields(MARKET[tag-1]);assert r.at-start==n
    elif family=='recovery':
        assert r.take(4)==b'ALRC';assert r.number('I')==len(data);assert r.number('H')==1;tag=r.number('H');r.fields('id I Q id');r.fields(RECOVERY[tag-1])
    elif family=='journal':
        assert r.number('I')==len(data);assert r.number('H')==1;tag=r.number('H');r.fields('Q id');n=r.number('I');assert n==len(data)-40;r.fields(JOURNAL[tag-1]);r.number('I')
    elif family=='group':r.fields(GROUP)
    elif family=='journal_header':
        assert r.take(4)==b'ATJR';assert r.number('H')==1;assert r.number('H') in (1,2);r.fields('id id id I hash')
    else:raise AssertionError(family)
    assert r.at==len(data)


class SharedContracts(unittest.TestCase):
    """Execute byte, schema, immutable binding and evidence-focused acceptance checks."""
    @classmethod
    def setUpClass(cls):
        """Load released fixtures and enforce the expected independent schema dialect."""
        cls.schema=load(ROOT/'contracts/shared-v1.schema.json')
        Draft202012Validator.check_schema(cls.schema)
        cls.vectors=load(BASE/'golden-vectors.json')['vectors']

    def validate(self,name,value):
        """Select one dependency-complete definition using the full schema engine."""
        Draft202012Validator(dict(self.schema,**{'$ref':'#/$defs/'+name})).validate(value)

    def batch(self,requests):
        """Ask production code about many independent byte cases in one process."""
        lines=''.join(f'{family} {raw.hex()}\n' for family,raw in requests)
        result=subprocess.run([str(BUILD/'shared-wire-probe')],input=lines,text=True,capture_output=True,check=True)
        return [line.split() for line in result.stdout.splitlines()]

    def test_all_tags_independent_bytes(self):
        """Require independent decode and exact production re-encode for every wire tag."""
        reference=importlib.util.spec_from_file_location('independent_golden',ROOT/'tests/shared/golden_vectors.py');module=importlib.util.module_from_spec(reference);reference.loader.exec_module(module)
        self.assertEqual(self.vectors,module.build_vectors())
        requests=[]
        for v in self.vectors:
            raw=bytes.fromhex(v['hex']);decode_independent(v['family'],raw);requests.append((v['family'],raw))
        for (family,raw),out in zip(requests,self.batch(requests),strict=True):
            self.assertEqual(out,['FRAME_READY',str(len(raw)),raw.hex()],family)
        self.assertEqual({v['type'] for v in self.vectors if v['family']=='gateway'},set(range(1,21)))

    def test_fragment_concat_and_corruption(self):
        """Check every split of representative frames and representative material failures."""
        requests=[];expected=[]
        for family in ('gateway','market','recovery','journal'):
            v=next(v for v in self.vectors if v['family']==family);raw=bytes.fromhex(v['hex'])
            for n in range(len(raw)):
                requests.append((family,raw[:n]));expected.append('NEED_MORE')
            requests.append((family,raw+raw));expected.append('FRAME_READY')
            bad=bytearray(raw);offset=0 if family in ('gateway','journal') else 4;struct.pack_into('<I',bad,offset,1000000);requests.append((family,bad));expected.append('LENGTH')
            bad=bytearray(raw);offset=4 if family in ('gateway','journal') else 8;struct.pack_into('<H',bad,offset,2);requests.append((family,bad));expected.append('VERSION')
            bad=bytearray(raw);offset=6 if family in ('gateway','journal') else 10
            if family=='market':offset=54
            struct.pack_into('<H',bad,offset,999);requests.append((family,bad));expected.append('TYPE')
        for out,want in zip(self.batch(requests),expected,strict=True):self.assertEqual(out[0],want)
        requests=[]
        for v in self.vectors:
            if v['family']=='journal':
                bad=bytearray.fromhex(v['hex']);bad[-1]^=1;requests.append(('journal',bad))
        self.assertTrue(all(v[0]=='CRC32C' for v in self.batch(requests)))
        uds=bytearray.fromhex(next(v['hex'] for v in self.vectors if v['family']=='gateway' and v['type']==15));struct.pack_into('<H',uds,80,65535)
        self.assertEqual(self.batch([('gateway',uds)])[0][0],'DOMAIN')

    def test_closed_schema_examples_and_cpp(self):
        """Validate all positive examples and independent unknown-field negatives in both languages."""
        probe=BUILD/'atlas-contract-probe'
        for example in load(BASE/'schema-examples.json'):
            name,v=example['schema'],example['value'];self.validate(name,v)
            result=subprocess.run([str(probe),'--shared-json',name],input=compact(v),capture_output=True)
            self.assertEqual(result.returncode,0,result.stderr)
            bad=copy.deepcopy(v);bad['unknown_material_field']=True
            with self.assertRaises(Exception):self.validate(name,bad)
            result=subprocess.run([str(probe),'--shared-json',name],input=compact(bad),capture_output=True)
            self.assertNotEqual(result.returncode,0)
        # Native quantities share Task 1A's signed-i64 range, unlike u64 counters.
        self.validate('NativeQuantity',str(2**63-1))
        for invalid_quantity in ('-1',str(2**63),str(2**64-1)):
            with self.assertRaises(Exception):self.validate('NativeQuantity',invalid_quantity)
        for name,path in [('NativeLayout','native-layout.json'),('PoolLimits','limits.json'),('SharedBundle','bundle.json')]:self.validate(name,load(BASE/path))

    def test_openapi_reference_and_endpoint_completeness(self):
        """Resolve every OpenAPI/schema reference locally and check all master endpoints."""
        api=load(ROOT/'contracts/openapi.json');self.assertEqual(api['openapi'],'3.1.1');self.assertEqual(api['security'],[{'bearer':[]}])
        expected={'/v1/run':{'get'},'/v1/instruments':{'get'},'/v1/instruments/definitions':{'post'},'/v1/instruments/{id}/rfq':{'post'},'/v1/instructions':{'post'},'/v1/instructions/{id}':{'get'},'/v1/instructions/{id}/configuration':{'get','patch'},'/v1/instructions/{id}/pause':{'post'},'/v1/instructions/{id}/resume':{'post'},'/v1/instructions/{id}/cancel':{'post'},'/v1/instructions/{id}/orders':{'get'},'/v1/snapshot':{'get'},'/v1/events':{'get'},'/health/live':{'get'},'/health/ready':{'get'}}
        self.assertEqual({p:set(m) for p,m in api['paths'].items()},expected)
        def walk(v,root,base):
            """Resolve only local checked-in references; no remote schema acquisition."""
            if isinstance(v,dict):
                if '$ref' in v:
                    path,_,fragment=v['$ref'].partition('#');target=load(base/path) if path else root
                    for token in fragment.strip('/').split('/') if fragment else []:target=target[token.replace('~1','/').replace('~0','~')]
                for child in v.values():walk(child,root,base)
            elif isinstance(v,list):
                for child in v:walk(child,root,base)
        walk(api,api,ROOT/'contracts');walk(self.schema,self.schema,ROOT/'contracts')
        for methods in api['paths'].values():
            for method,operation in methods.items():
                if method in ('post','patch'):self.assertIn({'$ref':'#/components/parameters/Idempotency'},operation['parameters'])
        self.assertEqual(api['x-bounds']['reserved_safety_keys'],1024)
        command=load(BASE/'core-command.json');command['operation']='PauseParent';command['body']={}
        with self.assertRaises(Exception):self.validate('CoreCommand',command)
        command['resource_id']=load(BASE/'api-examples.json')['snapshot']['instructions'][0]['instruction_id'];self.validate('CoreCommand',command)

    def test_bundle_bindings_compatibility_and_failure(self):
        """Verify exact hashes twice, immutable nested 1A identity and corruption rejection."""
        bundle=load(BASE/'bundle.json');index=[]
        for a in bundle['artifacts']:
            raw=(BASE/a['path']).read_bytes();self.assertEqual(str(len(raw)),a['length']);self.assertEqual(hashlib.sha256(raw).hexdigest(),a['sha256']);index.append({k:a[k] for k in ('path','length','sha256')})
        self.assertEqual(hashlib.sha256(compact(sorted(index,key=lambda a:a['path'].encode()))).hexdigest(),bundle['root'])
        self.assertEqual(bundle['foundation_root'],load(ROOT/'scenarios/foundations/bundle.json')['root'])
        for source,snapshot in [('protocol/lab-v1.json','lab-v1.json'),('contracts/shared-v1.schema.json','shared-v1.schema.json'),('contracts/openapi.json','openapi.json'),('contracts/domain-v1.json','domain-v1.json'),('contracts/analytics-v1.json','analytics-v1.json'),('contracts/operational-enums-v1.json','operational-enums-v1.json'),('contracts/ownership-v1.json','ownership-v1.json'),('contracts/api-behavior-v1.json','api-behavior-v1.json')]:self.assertEqual((ROOT/source).read_bytes(),(ROOT/'contracts/baselines'/snapshot).read_bytes())
        probe=BUILD/'atlas-contract-probe';result=subprocess.run([str(probe),'--shared',str(BASE/'bundle.json')],capture_output=True);self.assertEqual(result.returncode,0,result.stderr)
        result=subprocess.run([str(probe),'--run-manifest',str(BASE/'run-manifest.json')],capture_output=True);self.assertNotEqual(result.returncode,0);self.assertIn(b'TRADING_CAPABILITY_UNAVAILABLE',result.stderr)
        with tempfile.TemporaryDirectory() as tmp:
            import shutil
            folder=pathlib.Path(tmp)/'bundle';shutil.copytree(BASE,folder);(folder/'limits.json').write_bytes(b'{}')
            result=subprocess.run([str(probe),'--shared',str(folder/'bundle.json')],capture_output=True);self.assertNotEqual(result.returncode,0);self.assertIn(b'HASH_MISMATCH',result.stderr)

    def test_evidence_dag_ranges_clocks_and_exporter(self):
        """Independently check DAG fan-in/out, half-open byte links, nulls and corrupt tails."""
        obs=load(BASE/'observability.json');nodes={n['node_id']:n for n in obs['nodes']};indegree={n:0 for n in nodes};next_={n:[] for n in nodes}
        for e in obs['edges']:
            self.assertIn(e['source'],nodes);self.assertIn(e['destination'],nodes);next_[e['source']].append(e['destination']);indegree[e['destination']]+=1
        ready=[n for n,d in indegree.items() if not d];count=0
        while ready:
            n=ready.pop();count+=1
            for child in next_[n]:
                indegree[child]-=1
                if indegree[child]==0:ready.append(child)
        self.assertEqual(count,len(nodes));self.assertTrue(any(n['outcome']=='UNSENT' for n in nodes.values()))
        packets={(p['capture_id'],p['packet_ordinal']):p for p in obs['packets']}
        for a in obs['associations']:
            packet=packets[a['capture_id'],a['packet_ordinal']];self.assertTrue(int(packet['payload_offset'])<=int(a['packet_begin'])<int(a['packet_end'])<=int(packet['captured_length']))
            self.assertEqual(int(a['message_end'])-int(a['message_begin']),int(a['packet_end'])-int(a['packet_begin']))
            raw=(BASE/packet['object_id']).read_bytes();begin=int(packet['data_offset'])+int(a['packet_begin']);end=int(packet['data_offset'])+int(a['packet_end'])
            self.assertEqual(raw[begin:end],bytes(range(100))[int(a['message_begin']):int(a['message_end'])])
        g=obs['marketlab_stage_identity'];self.assertEqual((int(g['g1'])-int(g['g0']))+(int(g['o0'])-int(g['g1'])),int(g['o0'])-int(g['g0']));self.assertIsNone(g['rejected_ome']);self.assertIsNone(obs['measurements'][0]['value_ns']);self.assertIsNone(obs['health'][0]['capture_drops'])
        header=bytes.fromhex(next(v['hex'] for v in self.vectors if v['family']=='journal_header'));records=b''.join(bytes.fromhex(v['hex']) for v in self.vectors if v['family']=='journal')
        with tempfile.TemporaryDirectory() as tmp:
            folder=pathlib.Path(tmp);source=folder/'fixture.atjr';source.write_bytes(header+records)
            result=subprocess.run([str(BUILD/'atlas-trace-export'),str(source),str(folder/'good')],capture_output=True);self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(load(folder/'good/scan.json')['last_verified_offset'],str(len(header+records)))
            exported=[json.loads(line) for line in (folder/'good/events.jsonl').read_text().splitlines()];node=next(v for v in exported if v['record_type']==2)
            self.assertEqual(node['stamp']['domain'],'VIRTUAL_LOGICAL');self.assertNotIn('mapping_id',node['stamp']);self.assertEqual(node['outcome'],'OK')
            props=self.schema['$defs']['TraceNode']['properties'];self.validate('TraceNode',{k:v for k,v in node.items() if k in props})
            edge=json.loads((folder/'good/links.jsonl').read_text().splitlines()[0]);self.assertEqual(edge['kind'],'CAUSES');self.assertEqual(edge['quality'],'EXACT')
            source.write_bytes((header+records)[:-1]);result=subprocess.run([str(BUILD/'atlas-trace-export'),str(source),str(folder/'bad')],capture_output=True);self.assertNotEqual(result.returncode,0);self.assertEqual(load(folder/'bad/scan.json')['structural_completeness'],'INCOMPLETE')
        # Engine-facing material schemas cannot disclose simulator hidden truth or tokens.
        for name in ('ParentRequest','CoreCommand','Candidate','CompleteMarketEvent','EconomicGroup'):
            self.assertNotIn('truth',json.dumps(self.schema['$defs'][name]).lower());self.assertNotIn('authorization',json.dumps(self.schema['$defs'][name]).lower())

    def test_jsonl_fixture_export_and_endpoint_examples(self):
        """Require all six exact JSONL datasets and validate endpoint embedded examples."""
        api=load(ROOT/'contracts/openapi.json')
        configuration=load(BASE/'api-endpoint-examples.json')['ConfigurationProjection'];expected={k:v for k,v in configuration.items() if k!='etag'}
        self.assertEqual(configuration['etag'],'"'+hashlib.sha256(compact(expected)).hexdigest()+'"')
        for methods in api['paths'].values():
            for operation in methods.values():
                if 'requestBody' in operation:
                    c=operation['requestBody']['content']['application/json'];name=c['schema']['$ref'].rsplit('/',1)[1];self.validate(name,c['example'])
                for response in operation['responses'].values():
                    for mime,c in response.get('content',{}).items():
                        if mime=='application/json' and 'example' in c:self.validate(c['schema']['$ref'].rsplit('/',1)[1],c['example'])
                        if mime=='text/event-stream':self.validate('PublicEvent',json.loads(next(line[6:] for line in c['example'].splitlines() if line.startswith('data: '))))
        with tempfile.TemporaryDirectory() as tmp:
            out=pathlib.Path(tmp)
            subprocess.run([os.sys.executable,str(ROOT/'tools/shared/export_fixture_bundle.py'),'--bundle',str(BASE/'bundle.json'),'--build',str(BUILD),'--output',str(out)],check=True,capture_output=True)
            manifest=load(out/'manifest.json');self.assertEqual({a['dataset'] for a in manifest['artifacts']},{'runs','packets','events','links','orders','health_clocks'})
            for artifact in manifest['artifacts']:
                raw=(out/artifact['path']).read_bytes();self.assertEqual(hashlib.sha256(raw).hexdigest(),artifact['sha256']);self.assertEqual(len(raw.splitlines()),artifact['rows'])
            self.assertEqual(manifest['packet_completeness'],'UNKNOWN')
        # Explicit acquisition inputs are mandatory and cannot accidentally download a directory.
        result=subprocess.run([os.sys.executable,str(ROOT/'tools/shared/acquire_native_layout.py'),'--url','https://www.cmegroup.com/ftp/SBEFix/Production/','--expected-sha256','12'*32,'--output','/tmp/not-created-native.xml'],capture_output=True)
        self.assertNotEqual(result.returncode,0);self.assertIn(b'ACQUISITION_ARGUMENT',result.stderr)



if __name__=='__main__':unittest.main()
