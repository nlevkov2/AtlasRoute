#!/usr/bin/env python3
"""Write a lab copy of an engine-demo bundle whose endpoints use real host addresses.

Every committed bundle binds all endpoints to 127.0.0.1, so the engine and the exchange
must share one host. This writes a NEW bundle directory for a multi-host lab (home
servers or GCP VMs); the source bundle and every committed file stay byte-for-byte
unchanged.

Address rule, from how the programs use each endpoint:
  * UDP feed destinations (LAB A/B paths and native incremental/definition/snapshot
    paths): marketlab SENDS to them and the engine's receiver BINDS them -> engine host.
  * external_api: served by the engine -> engine host.
  * Everything else (order gateways, broker, ALRC recovery, REST, WebSocket): marketlab
    LISTENS and the engine connects -> market host.
  * receiver-binding peer_addresses (datagram source allowlist) -> [market host].

Identities re-derived afterwards, exactly as scenarios/engine-demo/make_bundles.py does
(its helpers are imported, not copied): the effective-configuration hash in
configuration.json and run-manifest.json, the CONFIGURATION reference and index root in
bundle.json, and the run-manifest/bundle/configuration/scenario identities in
receiver-binding.json. run_demo.py still rebinds a private copy to the measured engine
binary at run time.

Usage:
  make_lab_bundle.py --market-ip 192.0.2.20 --exec-ip 192.0.2.10 \
      [--source scenarios/engine-demo/bundles/two-segment] [--out deploy/lab/bundles/two-segment]
"""
import argparse
import importlib.util
import ipaddress
import json
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('make_bundles',
                                              ROOT / 'scenarios/engine-demo/make_bundles.py')
make_bundles = importlib.util.module_from_spec(spec)
spec.loader.exec_module(make_bundles)
encoded, reference, index_root = make_bundles.encoded, make_bundles.reference, make_bundles.index_root
effective_settings = make_bundles.effective_settings


def rebind_addresses(document, market_ip, exec_ip):
    """Rewrite every endpoint address in a configuration/run-manifest document in place."""
    changed = []

    def visit(value, path):
        if isinstance(value, dict):
            if 'address' in value and 'port' in value and 'protocol' in value:
                is_feed = str(value['protocol']).startswith('UDP')
                target = exec_ip if is_feed or path == '/external_api' else market_ip
                if value['address'] != target:
                    changed.append((path, value['address'], target))
                    value['address'] = target
            for key, child in value.items():
                visit(child, f'{path}/{key}')
        elif isinstance(value, list):
            for index, child in enumerate(value):
                visit(child, f'{path}/{index}')

    visit(document, '')
    return changed


def refresh_references(base, artifacts):
    """Recompute length/sha256 of every artifact reference from the bytes now on disk."""
    for index, artifact in enumerate(artifacts):
        artifacts[index] = {**artifact, **reference(base, artifact['role'], artifact['path'])}


def build(source, out, market_ip, exec_ip):
    if out.exists():
        shutil.rmtree(out)
    shutil.copytree(source, out)

    configuration = json.loads((out / 'configuration.json').read_bytes())
    changed = rebind_addresses(configuration, market_ip, exec_ip)
    bundle = json.loads((out / 'bundle.json').read_bytes())
    scenario_ref = next(a for a in bundle['artifacts'] if a['role'] == 'SCENARIO')
    scenario = json.loads((out / scenario_ref['path']).read_bytes())
    catalog = json.loads((out / 'foundation/catalog.json').read_bytes())
    effective = effective_settings(scenario, catalog, configuration)
    configuration['scenario_binding']['effective_configuration_sha256'] = effective
    (out / 'configuration.json').write_bytes(encoded(configuration))

    manifest = json.loads((out / 'run-manifest.json').read_bytes())
    rebind_addresses(manifest, market_ip, exec_ip)
    manifest['scenario_binding']['effective_configuration_sha256'] = effective
    refresh_references(out, manifest['artifacts'])
    (out / 'run-manifest.json').write_bytes(encoded(manifest))

    refresh_references(out, bundle['artifacts'])
    bundle['root'] = index_root(bundle['artifacts'])
    (out / 'bundle.json').write_bytes(encoded(bundle))

    binding = json.loads((out / 'receiver-binding.json').read_bytes())
    binding['peer_addresses'] = [market_ip]
    binding['source_run_manifest'] = reference(out, 'SOURCE_RUN_MANIFEST', 'run-manifest.json')
    binding['shared_bundle'] = reference(out, 'SOURCE_SHARED_BUNDLE', 'bundle.json')
    binding['shared_bundle_root'] = bundle['root']
    binding['market_configuration_sha256'] = reference(out, 'CONFIGURATION',
                                                       'configuration.json')['sha256']
    binding['scenario_sha256'] = reference(out, 'SCENARIO', scenario_ref['path'])['sha256']
    (out / 'receiver-binding.json').write_bytes(encoded(binding))

    (out / 'LAB.json').write_text(json.dumps({
        'source': str(source.relative_to(ROOT)) if source.is_relative_to(ROOT) else str(source),
        'market_ip': market_ip, 'exec_ip': exec_ip, 'root': bundle['root'],
        'effective_configuration_sha256': effective,
        'endpoints_rebound': len(changed)}, indent=2) + '\n')
    return bundle['root'], changed


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--market-ip', required=True)
    parser.add_argument('--exec-ip', required=True)
    parser.add_argument('--source', type=Path,
                        default=ROOT / 'scenarios/engine-demo/bundles/two-segment')
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    for ip in (args.market_ip, args.exec_ip):
        ipaddress.ip_address(ip)  # numeric only: the loaders refuse host names
    source = args.source.resolve()
    out = (args.out or ROOT / 'deploy/lab/bundles' / source.name).resolve()
    if out == source or source in out.parents:
        raise SystemExit('refusing to write inside the source bundle')
    root, changed = build(source, out, args.market_ip, args.exec_ip)
    feeds = sum(1 for _, _, target in changed if target == args.exec_ip)
    print(f'{out}: {len(changed)} endpoints rebound ({feeds} to engine {args.exec_ip}, '
          f'{len(changed) - feeds} to market {args.market_ip}); root {root}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
