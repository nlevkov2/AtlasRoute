"""Author the receiver fuzz seed corpora from committed artifacts and real framing.

The seeds are checked in so the smoke run is reproducible. Each is either a committed
artifact used exactly as it is, or a document assembled here from the specification's
field tables; none is a recording of the receiver's output.
"""
import hashlib
import pathlib
import struct
import sys

# The repository root, so the generator can be run from anywhere.
root = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 \
    else pathlib.Path(__file__).resolve().parents[2]


def write(folder, name, payload):
    """Write one seed, creating its corpus directory."""
    target = root / 'tests/fuzz/corpus' / folder
    target.mkdir(parents=True, exist_ok=True)
    (target / name).write_bytes(payload)


def packet(messages, sequence=1):
    """Frame a CME MDP 3.0 binary packet: a u32 sequence, a u64 sending time, messages."""
    return struct.pack('<IQ', sequence, 1_700_000_000_000_000_000) + b''.join(messages)


def message(template, block, body, schema=1, version=13):
    """Frame one SBE message: a u16 block length, template, schema and version."""
    return struct.pack('<HHHH', block, template, schema, version) + body


def journal_header(kind=3, version=2, producer=8):
    """Frame a 92-byte ATJR header: magic, version, kind, three ids, producer, hash."""
    return (b'ATJR' + struct.pack('<HH', version, kind) + bytes(range(0x10, 0x20)) +
            bytes(range(0x30, 0x40)) + bytes(range(0x50, 0x60)) +
            struct.pack('<I', producer) + bytes(range(0x70, 0x90)))


def crc32c(data):
    """Compute CRC32C (Castagnoli), which is what the record trailer carries."""
    table = []
    for i in range(256):
        value = i
        for _ in range(8):
            value = (value >> 1) ^ (0x82F63B78 if value & 1 else 0)
        table.append(value)
    value = 0xFFFFFFFF
    for byte in data:
        value = table[(value ^ byte) & 0xFF] ^ (value >> 8)
    return value ^ 0xFFFFFFFF


def record(tag, owner, payload, record_id=None):
    """Frame one physical journal record with its length, tag, owner, id and CRC."""
    identity = record_id or bytes(range(0x90, 0xA0))
    body = struct.pack('<I', len(payload)) + payload
    total = 4 + 2 + 2 + 8 + 16 + len(body) + 4
    out = (struct.pack('<IHH', total, 2, tag) + struct.pack('<Q', owner) + identity + body)
    return out + struct.pack('<I', crc32c(out))


def logical(schema_kind, document):
    """Build one logical body: the schema identity, the JSON length, the JSON."""
    raw = document.encode()
    return struct.pack('<IH', 0, 0)[:0] + struct.pack('<H', schema_kind) + \
        struct.pack('<I', len(raw)) + raw


# --- native decoder seeds -------------------------------------------------------------
# A twelve-byte packet with no message is the smallest valid datagram; it is the seed
# that pins the header boundary.
write('native', 'packet-header-only', packet([]))
# A security status message, which is the shortest admitted template.
write('native', 'security-status', packet([message(30, 32, bytes(32))]))
# An incremental refresh with a plausible group dimension at its defined offsets.
write('native', 'incremental-refresh',
      packet([message(46, 11, bytes(11) + struct.pack('<HB', 32, 1) + bytes(32))]))
# A snapshot full refresh, which carries the recovery-adjacent template.
write('native', 'snapshot-refresh', packet([message(52, 60, bytes(60))]))
# A definition message, the largest admitted template.
write('native', 'definition-future', packet([message(54, 280, bytes(280))]))
# Two messages in one packet, which is the shape a batch arrives in.
write('native', 'two-messages',
      packet([message(30, 32, bytes(32)), message(30, 32, bytes(32))]))
# An unadmitted template, so the refusal path is seeded as well as the accepting one.
write('native', 'unknown-template', packet([message(99, 16, bytes(16))]))
# A header-only journal file and a header plus one direct record, so the journal reader
# has both its boundaries seeded.
write('native', 'journal-header-only', journal_header())
seal = ('{"channel_ids":[101],"data":{"last_input_ordinal":"1",'
        '"last_verified_owner_sequence":"1","packet_completeness":"COMPLETE",'
        '"trace_completeness":"COMPLETE"},"emitted_at":{"boot_id":"' + 'a' * 32 +
        '","clock_epoch":"1","clock_id":3,"domain":"LOCAL_MONOTONIC","host_id":"' +
        'b' * 32 + '","value_ns":"12"},"input_ordinal":"1","instrument_ids":[],'
        '"kind":"SEAL","reason":"SEALED","receiver_effective_hash":"' + 'd' * 64 +
        '","result":"OK","run_id":"' + 'c' * 32 +
        '","schema_version":"atlas-md-receiver-journal/1","trace_ids":[]}')
write('native', 'journal-one-outcome', journal_header() + record(13, 1, logical(9, seal)))
# A version-one header, so the dispatch refusal is reachable from the corpus.
write('native', 'journal-version-one', journal_header(kind=1, version=1))

# --- recovery aggregate and companion seeds -------------------------------------------
# The committed recovery sample, used exactly as it is. It is the real shape the receiver
# refuses under the legacy mode, which makes it the most valuable single seed.
committed = root / 'evidence/catalog-contract-v2/native-live-observations.jsonl.recovery.json'
write('recovery-aggregate', 'committed-recovery-sample', committed.read_bytes())
# The committed companion binding and its capability evidence.
publisher = root / 'scenarios/catalog-contract-v2/publisher'
for name in ('receiver-binding.json', 'receiver-capability-evidence.json',
             'receiver-acceptance-evidence.json'):
    write('recovery-aggregate', name, (publisher / name).read_bytes())
# The three journal payload documents, so each registry has a document that reaches past
# its first structural check.
write('recovery-aggregate', 'journal-outcome.json', seal.encode())
# Minimal documents that exercise the parser's own boundaries rather than the schemas'.
for name, text in (('empty', ''), ('open-brace', '{'), ('null', 'null'),
                   ('deep-array', '[' * 64 + ']' * 64),
                   ('bare-object', '{"schema_version":"atlas-native-market-snapshot/2"}')):
    write('recovery-aggregate', name, text.encode())

print('seeded', sum(1 for _ in (root / 'tests/fuzz/corpus/native').iterdir()), 'native and',
      sum(1 for _ in (root / 'tests/fuzz/corpus/recovery-aggregate').iterdir()),
      'aggregate inputs')
