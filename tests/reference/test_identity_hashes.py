"""Independent content hashing, semantic identity and compile-rejection checks.

All expected digests use hashlib. Compile-fail snippets are paired with a positive
control so an unavailable compiler or broken include path cannot count as type safety.
"""
import hashlib
import json
import os
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
BUILD = pathlib.Path(os.environ.get('ATLAS_BUILD', ROOT/'build/linux-debug'))


class Identities(unittest.TestCase):
    """Verify byte identities and financial/sequence type isolation independently."""

    def probe(self, mode, text):
        """Call a pure stdin probe and require its successful exact output."""
        return subprocess.check_output([str(BUILD/'atlas-contract-probe'), mode], input=text).decode().strip()

    def test_sha256_block_boundaries(self):
        """Check padding boundaries, non-ASCII bytes and a million-byte standard vector."""
        for data in [b'', b'abc', b'a'*55, b'a'*56, b'a'*63, b'a'*64, b'a'*65, b'a'*1000000, 'δολάριο'.encode()]:
            self.assertEqual(self.probe('--sha256', data), hashlib.sha256(data).hexdigest())

    def test_bundle_root(self):
        """Rebuild the deterministic path/length/hash index from exact immutable bytes."""
        base = ROOT/'scenarios/foundations'
        bundle = json.loads((base/'bundle.json').read_bytes())
        index = []
        for artifact in sorted(bundle['artifacts'], key=lambda v: v['path'].encode()):
            data = (base/artifact['path']).read_bytes()
            self.assertEqual(str(len(data)), artifact['length'])
            self.assertEqual(hashlib.sha256(data).hexdigest(), artifact['sha256'])
            index.append({k: artifact[k] for k in ('path', 'length', 'sha256')})
        canonical = json.dumps(index, ensure_ascii=False, sort_keys=True, separators=(',', ':')).encode()
        self.assertEqual(hashlib.sha256(canonical).hexdigest(), bundle['root'])
        output = json.loads(subprocess.check_output([str(BUILD/'atlas-contract-probe'), str(base/'bundle.json')]))
        self.assertEqual(output['root'], bundle['root'])
        self.assertEqual(output['scope'], 'CONTRACT_ONLY')

    def test_semantic_identity(self):
        """Formatting changes file identity; normalized financial text retains semantic identity."""
        a = b'{"quantity":"1.00","headers":{"If-Match":"v1"},"client_id":"1.00"}'
        b = b'{ "client_id": "1.00", "headers":{"If-Match":"v1"}, "quantity":"1" }'
        c = b'{"quantity":"1","headers":{"If-Match":"v2"},"client_id":"1.00"}'
        self.assertNotEqual(self.probe('--sha256', a), self.probe('--sha256', b))
        self.assertEqual(self.probe('--semantic', a), self.probe('--semantic', b))
        self.assertNotEqual(self.probe('--semantic', a), self.probe('--semantic', c))
        self.assertEqual(json.loads(self.probe('--semantic', a))['client_id'], '1.00')

    def test_type_rejections(self):
        """Reject Money/Price, shares/contracts, epochs/sequences and private/order-price substitutions."""
        compiler = os.environ.get('ATLAS_CXX', '/opt/atlas/llvm/bin/clang++')
        prefix = '#include <atlas/core/quantity.hpp>\nusing namespace atlas;\n'
        snippets = ['void f(){auto a=ContractQty::make(1);}',
                    'void f(){Money m;Price p;auto x=add_values(m,p);}',
                    'void take(ContractQty);void f(){take(ShareQty::make(1).value());}',
                    'void take(PacketSeq);void f(){take(CoreSeq::make(1).value());}',
                    'void take(ConfigEpoch);void f(){take(CatalogEpoch::make(1).value());}',
                    'void take(OrderLimit);void f(){take(AllocatedPrice{});}',
                    'void take(QuotePolicyId);void f(){take(AllocationPolicyId(1));}']
        with tempfile.TemporaryDirectory() as temp:
            for i, snippet in enumerate(snippets):
                source = pathlib.Path(temp)/'type.cpp'
                source.write_text(prefix+snippet)
                result = subprocess.run([compiler, '-std=c++20', '-fsyntax-only', '-I'+str(ROOT/'core/include'), str(source)], capture_output=True)
                self.assertEqual(result.returncode == 0, i == 0, result.stderr.decode())


if __name__ == '__main__':
    unittest.main()
