"""Filesystem/encoding boundaries of immutable bundle loading, independently exercised.

Every case uses an owned temporary fixture copy. Traversal, symlink, byte-limit and
annotation failures must produce stable errors before any normalized output appears.
"""
import contextlib
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import tempfile
import unittest

ROOT=pathlib.Path(__file__).resolve().parents[2]
BASE=ROOT/'scenarios/foundations'
BUILD=pathlib.Path(os.environ.get('ATLAS_BUILD',ROOT/'build/linux-debug'))


@contextlib.contextmanager
def fixture():
    """Provide an isolated complete bundle; never modify the reviewed source fixture."""
    with tempfile.TemporaryDirectory(prefix='atlas-boundary-') as temporary:
        folder=pathlib.Path(temporary)
        for source in BASE.iterdir():
            if source.is_file():
                shutil.copyfile(source,folder/source.name)
        yield folder


def reseal(folder):
    """Bind deliberately altered semantic data to fresh exact independent hashlib identities."""
    descriptor=json.loads((folder/'bundle.json').read_bytes())
    for entry in descriptor['artifacts']:
        data=(folder/entry['path']).read_bytes()
        entry.update(length=str(len(data)),sha256=hashlib.sha256(data).hexdigest())
    index=[{key:entry[key] for key in ('path','length','sha256')} for entry in sorted(descriptor['artifacts'],key=lambda value:value['path'].encode())]
    encoded=json.dumps(index,sort_keys=True,separators=(',',':')).encode()
    descriptor['root']=hashlib.sha256(encoded).hexdigest()
    (folder/'bundle.json').write_text(json.dumps(descriptor))


class ConfigurationBoundaries(unittest.TestCase):
    """Verify startup rejects unsafe file acquisition and malformed/nonsemantic metadata."""

    def refused(self,folder,code,path):
        """Require the intended stable error and an empty publication stream."""
        result=subprocess.run([str(BUILD/'atlas-contract-probe'),str(folder/'bundle.json')],capture_output=True,text=True)
        self.assertEqual(result.returncode,1,result.stderr)
        self.assertEqual(result.stdout,'')
        self.assertTrue(result.stderr.startswith(code+':'+path+':'),result.stderr)

    def test_schema_scalar_semantics(self):
        """Agree on bounded integral counts and Unicode character lengths, without float finance."""
        with fixture() as folder:
            path=folder/'catalog.json'
            data=json.loads(path.read_bytes())
            data['currencies'][0]['id']=1.0
            data['instruments'][0]['aliases'][0]='é'*3000
            from jsonschema import Draft202012Validator
            schema=json.loads((BASE/'foundations.schema.json').read_bytes())
            selected=dict(schema,**{'$ref':'#/$defs/catalog'})
            Draft202012Validator(selected).validate(data)
            path.write_text(json.dumps(data))
            reseal(folder)
            result=subprocess.run([str(BUILD/'atlas-contract-probe'),str(folder/'bundle.json')],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(json.loads(result.stdout)['scope'],'CONTRACT_ONLY')

    def test_paths(self):
        """Absolute and traversing artifact paths fail before opening any external file."""
        for path in ('../catalog.json','/etc/passwd'):
            with self.subTest(path=path),fixture() as folder:
                descriptor=json.loads((folder/'bundle.json').read_bytes())
                descriptor['artifacts'][0]['path']=path
                (folder/'bundle.json').write_text(json.dumps(descriptor))
                self.refused(folder,'PATH_ESCAPE','/artifacts/'+path)

    def test_symlink_escape(self):
        """A relative name cannot escape the bundle through a symlink."""
        with fixture() as folder:
            path=folder/'catalog.json'
            path.unlink()
            path.symlink_to('/etc/passwd')
            self.refused(folder,'PATH_ESCAPE','/artifacts/catalog.json')

    def test_oversized_file(self):
        """An oversized artifact fails its byte budget before parsing or hash publication."""
        with fixture() as folder:
            (folder/'catalog.json').write_bytes(b' '*8388609)
            self.refused(folder,'FILE_SIZE_LIMIT','/artifacts/catalog.json')

    def test_encoding(self):
        """Reject a BOM and malformed UTF-8 in the root descriptor explicitly."""
        for prefix,code in ((b'\xef\xbb\xbf','INVALID_UNICODE'),(b'\xff','INVALID_JSON')):
            with self.subTest(code=code),fixture() as folder:
                path=folder/'bundle.json'
                path.write_bytes(prefix+path.read_bytes())
                self.refused(folder,code,'/bundle')

    def test_annotations_only_strings(self):
        """Annotations cannot conceal nested executable behavior behind an allowed field name."""
        with fixture() as folder:
            path=folder/'catalog.json'
            data=json.loads(path.read_bytes())
            data['instruments'][0]['annotations']={'executable':{'enabled':True}}
            path.write_text(json.dumps(data))
            reseal(folder)
            self.refused(folder,'SCHEMA_TYPE','/instruments/0/annotations/executable')


if __name__=='__main__':
    unittest.main()
