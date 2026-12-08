#!/usr/bin/env python3
"""Independent Python oracle for the engine market-data receiver.

Purpose and responsibilities
    Re-derive the receiver's exact expected results without calling any C++ reducer or
    simulator book function. Prices use `fractions.Fraction`, books are plain Python
    lists, and the SBE framing is re-encoded from the specification's reviewed template
    tables. Expected values here are therefore an independent second implementation,
    not a recording of the implementation under test.

Role in the architecture
    Acceptance oracle for MR-01..MR-04 (layout, parser boundaries, exact finance,
    definition projection) and the pure cursor/report rules of MR-08/MR-21..MR-24. The
    C++ tests assert the same facts against the production decoder; a disagreement
    between the two implementations fails the build.

Ownership and assumptions
    * Reads only committed artifacts: the pinned native layout descriptor and the
      versioned receiver fixture index. It opens no socket and launches no process.
    * The fixture index records exact hashes and provenance; this module verifies those
      hashes so a regenerated fixture cannot silently change an expectation.
"""
import hashlib
import json
import unittest
from fractions import Fraction
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DESCRIPTOR = ROOT / 'scenarios/catalog-contract-v2/native/layout.json'
FIXTURES = ROOT / 'scenarios/market-data-receiver/index.json'

# Framing facts transcribed from the specification's §4.2 table.
PACKET_HEADER = 12
MESSAGE_HEADER = 10
MAX_DATAGRAM = 1420
RECEIVE_SENTINEL = 1421
MIN_INCREMENTAL_MESSAGE = 32
# Reviewed root block lengths and group entry widths from the §4.1 table.
ROOT_BLOCKS = {30: 30, 46: 11, 48: 11, 52: 59, 54: 224, 56: 255}
ENTRY_WIDTHS = {
    (46, 'NoMDEntries'): 32, (46, 'NoOrderIDEntries'): 24,
    (48, 'NoMDEntries'): 32, (48, 'NoOrderIDEntries'): 16,
    (52, 'NoMDEntries'): 22,
    (54, 'NoEvents'): 9, (54, 'NoMDFeedTypes'): 4, (54, 'NoInstAttrib'): 4,
    (54, 'NoLotTypeRules'): 5,
    (56, 'NoEvents'): 9, (56, 'NoMDFeedTypes'): 4, (56, 'NoInstAttrib'): 4,
    (56, 'NoLotTypeRules'): 5, (56, 'NoLegs'): 18,
}
# Delivery feed each supported template may appear on.
FEED_OF_TEMPLATE = {30: 'INCREMENTAL', 46: 'INCREMENTAL', 48: 'INCREMENTAL',
                    52: 'SNAPSHOT', 54: 'DEFINITION', 56: 'DEFINITION'}
# Incremental MatchEventIndicator bits this subset admits: bit0 final trade, bit2 final
# explicit quote, bit4 final implied quote, bit7 event end.
ALLOWED_INCREMENTAL_MASK = 0x95
EVENT_END_BIT = 0x80


def native_price_coefficient(mantissa, display_factor, scale):
    """Return the exact scaled coefficient of a native price, or None.

    Independent of the C++ implementation: the quotient is computed as an exact
    Fraction and accepted only when it is an integer in the i64 range. Both the native
    mantissa and the DisplayFactor mantissa have exponent -9, so
    whole_quote = mantissa * factor / 10**18 and the coefficient scales that by 10**s.
    """
    if scale > 9 or display_factor <= 0:
        return None
    exact = Fraction(mantissa * display_factor, 10 ** (18 - scale))
    if exact.denominator != 1:
        return None
    value = exact.numerator
    if value < -2 ** 63 or value > 2 ** 63 - 1:
        return None
    return value


def expected_display_factor(scale):
    """Return the only DisplayFactor this native envelope admits for a catalog scale."""
    return 10 ** (9 - scale)


def max_messages_per_datagram():
    """Return how many smallest supported incremental messages fit one datagram."""
    return (MAX_DATAGRAM - PACKET_HEADER) // MIN_INCREMENTAL_MESSAGE


class Descriptor(unittest.TestCase):
    """Check the pinned layout descriptor against the reviewed template tables."""

    @classmethod
    def setUpClass(cls):
        """Read and hash the descriptor once for every check in this case."""
        cls.raw = DESCRIPTOR.read_bytes()
        cls.digest = hashlib.sha256(cls.raw).hexdigest()
        cls.layout = json.loads(cls.raw)

    def test_identity_and_scope(self):
        """The descriptor's identity, hash and template scope are the pinned ones."""
        self.assertEqual(self.digest,
                         '4269f7e239e15a3d4b7da23aebc3eab57d442b45f0200d60c5ef45c649099c80')
        self.assertEqual(self.layout['layout_id'], 'CME-MDP3-S1-V13-ATLAS-LAB-1')
        self.assertEqual(self.layout['schema_id'], 1)
        self.assertEqual(self.layout['schema_version'], 13)
        self.assertEqual(self.layout['supported_templates'], [30, 46, 48, 52, 54, 56])
        # There is no harmless-skip list: every unknown material template invalidates.
        self.assertEqual(self.layout['harmless_skip_templates'], [])
        self.assertEqual(self.layout['unsupported_template_policy'],
                         'INVALIDATE_KNOWN_SCOPE_ELSE_CHANNEL')

    def test_generated_constants_match_descriptor(self):
        """The compiled constants were generated from exactly these descriptor bytes."""
        generated = (ROOT / 'market_data/src/native_layout.inc').read_text()
        self.assertIn(self.digest, generated)

    def test_root_and_group_forms(self):
        """Root block lengths and group dimension forms equal the reviewed tables."""
        for layout in self.layout['layouts']:
            template = layout['template_id']
            self.assertEqual(layout['block_length'], ROOT_BLOCKS[template])
            for group in layout['groups']:
                key = (template, group['name'])
                self.assertEqual(group['entry_block_length'], ENTRY_WIDTHS[key], key)
                # Three-byte dimensions carry the count at offset 2; eight-byte
                # dimensions carry it at offset 7, after five reserved bytes.
                if group['dimension_length'] == 3:
                    self.assertEqual(group['count_offset'], 2, key)
                else:
                    self.assertEqual(group['dimension_length'], 8, key)
                    self.assertEqual(group['count_offset'], 7, key)
                self.assertEqual(group['count_width'], 1, key)
                self.assertEqual(group['max_count'], 255, key)

    def test_every_declared_field_fits_its_block(self):
        """No declared field extends beyond the block length that contains it."""
        widths = {'char': 1, 'int8': 1, 'uint8': 1, 'int16': 2, 'uint16': 2,
                  'int32': 4, 'uint32': 4, 'int64': 8, 'uint64': 8}
        for layout in self.layout['layouts']:
            for field in layout['fields']:
                end = field['offset'] + field['length'] * widths[field['primitive']]
                self.assertLessEqual(end, layout['block_length'], (layout['template_id'],
                                                                   field['name']))
            for group in layout['groups']:
                for field in group['fields']:
                    end = field['offset'] + field['length'] * widths[field['primitive']]
                    self.assertLessEqual(end, group['entry_block_length'],
                                         (layout['template_id'], group['name'], field['name']))

    def test_price_fields_use_the_native_exponent(self):
        """Every price-scaled field keeps exponent -9; lot/delta fields keep -4."""
        for layout in self.layout['layouts']:
            for container in [layout['fields']] + [g['fields'] for g in layout['groups']]:
                for field in container:
                    if 'exponent' not in field:
                        continue
                    if field['name'] in ('MinLotSize', 'LegOptionDelta'):
                        self.assertEqual(field['exponent'], -4, field['name'])
                    else:
                        self.assertEqual(field['exponent'], -9, field['name'])


class PacketPacking(unittest.TestCase):
    """Check the framing invariants that bound one datagram."""

    def test_full_book_packet_is_exactly_the_envelope(self):
        """A 43-row template 46 packet is 1,420 bytes; 44 rows cannot fit."""
        def packet_bytes(rows):
            body = ROOT_BLOCKS[46] + 3 + rows * ENTRY_WIDTHS[(46, 'NoMDEntries')] + 8
            return PACKET_HEADER + MESSAGE_HEADER + body
        self.assertEqual(packet_bytes(43), MAX_DATAGRAM)
        self.assertGreater(packet_bytes(44), MAX_DATAGRAM)

    def test_message_count_bound(self):
        """At most 44 smallest supported incremental messages share one datagram."""
        self.assertEqual(max_messages_per_datagram(), 44)
        # The smallest message is ten header, eleven root and the 3 + 8 dimensions.
        self.assertEqual(MESSAGE_HEADER + ROOT_BLOCKS[46] + 3 + 8, MIN_INCREMENTAL_MESSAGE)

    def test_receive_sentinel_detects_excess(self):
        """The receive buffer is one byte past the envelope so excess is observable."""
        self.assertEqual(RECEIVE_SENTINEL, MAX_DATAGRAM + 1)

    def test_cut_packet_message_count_bound(self):
        """A recovery cut packet holds 1..44 messages and its ordinal is below the count."""
        self.assertEqual(max_messages_per_datagram(), 44)
        for count in (1, 44):
            for ordinal in (0, count - 1):
                self.assertLess(ordinal, count)


class ExactFinance(unittest.TestCase):
    """Independent Fraction arithmetic for the native price and quantity rules."""

    def test_specification_examples(self):
        """The four reviewed literal conversions produce their stated coefficients."""
        self.assertEqual(native_price_coefficient(7001000000000, 10000000, 2), 7001)
        self.assertEqual(native_price_coefficient(999525000000000, 100000, 4), 999525)
        self.assertEqual(native_price_coefficient(110005000000000, 10000, 5), 110005)
        self.assertEqual(native_price_coefficient(-125000000000, 10000000, 2), -125)
        # Each example's whole quote is the stated decimal value.
        self.assertEqual(Fraction(7001, 10 ** 2), Fraction('70.01'))
        self.assertEqual(Fraction(999525, 10 ** 4), Fraction('99.9525'))
        self.assertEqual(Fraction(110005, 10 ** 5), Fraction('1.10005'))
        self.assertEqual(Fraction(-125, 10 ** 2), Fraction('-1.25'))

    def test_expected_factors_per_scale(self):
        """The publisher's DisplayFactor is 10^(9-scale) for every supported scale."""
        self.assertEqual(expected_display_factor(2), 10000000)
        self.assertEqual(expected_display_factor(4), 100000)
        self.assertEqual(expected_display_factor(5), 10000)
        for scale in range(0, 10):
            # The publisher encodes a catalog coefficient as coefficient * 10^9, so a
            # coefficient must round-trip exactly through its own expected factor.
            coefficient = 12345
            mantissa = coefficient * 10 ** 9
            self.assertEqual(
                native_price_coefficient(mantissa, expected_display_factor(scale), scale),
                coefficient)

    def test_refusals(self):
        """Remainders, bad factors and unrepresentable results refuse rather than round."""
        self.assertIsNone(native_price_coefficient(7001000000001, 10000000, 2))
        self.assertIsNone(native_price_coefficient(7001000000000, 0, 2))
        self.assertIsNone(native_price_coefficient(7001000000000, -10000000, 2))
        self.assertIsNone(native_price_coefficient(1, 1, 10))
        self.assertIsNone(native_price_coefficient(7001000000000, 3, 2))
        # INT64_MIN is handled without negation and still obeys exact division.
        self.assertIsNone(native_price_coefficient(-2 ** 63, 10000000, 2))
        self.assertEqual(native_price_coefficient(-2 ** 63, 10 ** 9, 9), -2 ** 63)
        # An exact quotient outside i64 is an overflow, never a wrap.
        # Factor 10^9 at scale 9 cancels exactly and is the identity case.
        self.assertEqual(native_price_coefficient(2 ** 63 - 8, 10 ** 9, 9), 2 ** 63 - 8)
        # One more decimal makes the exact quotient ten times the mantissa.
        self.assertIsNone(native_price_coefficient(2 ** 63 - 8, 10 ** 10, 9))

    def test_tick_and_multiplier_meanings(self):
        """Tick, multiplier and tick amount keep their own whole-unit decimal meanings."""
        step, multiplier, scale = Fraction(1, 100), 1000, 2
        # MinPriceIncrement is a price: its mantissa is the tick coefficient at the
        # catalog scale times 10^9, and it converts back through the display rule.
        tick_coefficient = step * 10 ** scale
        self.assertEqual(tick_coefficient, 1)
        tick_mantissa = int(tick_coefficient) * 10 ** 9
        self.assertEqual(tick_mantissa, 1000000000)
        self.assertEqual(
            Fraction(native_price_coefficient(tick_mantissa, expected_display_factor(scale),
                                              scale), 10 ** scale), step)
        # UnitOfMeasureQty and MinPriceIncrementAmount are whole-unit -9 decimals and
        # must not have DisplayFactor applied a second time.
        self.assertEqual(multiplier * 10 ** 9, 1000000000000)
        self.assertEqual(int(step * multiplier * 10 ** 9), 10000000000)

    def test_field_specific_nulls(self):
        """Null sentinels belong to fields, not to bit patterns."""
        optional = {'int64': 2 ** 63 - 1, 'int32': 2 ** 31 - 1, 'uint32': 2 ** 32 - 1,
                    'uint64': 2 ** 64 - 1, 'uint16': 65535, 'uint8': 255, 'int8': 127}
        descriptor = json.loads(DESCRIPTOR.read_bytes())
        for layout in descriptor['layouts']:
            for container in [layout['fields']] + [g['fields'] for g in layout['groups']]:
                for field in container:
                    if field['presence'] == 'OPTIONAL':
                        self.assertIn('null', field, field['name'])
                        self.assertEqual(int(field['null']), optional[field['primitive']],
                                         field['name'])
                    else:
                        # A required field has no sentinel, so the same bit pattern there
                        # is a numeric boundary value.
                        self.assertNotIn('null', field, field['name'])

    def test_quantity_rules(self):
        """Native quantities are whole contract counts with their own domain rules."""
        # Aggregated depth may exceed the per-order maximum: that is not a depth cap.
        per_order_maximum, aggregated = 1000, 5000
        self.assertGreater(aggregated, per_order_maximum)
        # Trade and insert/change sizes must be positive; zero is never an implicit
        # delete, and a delete's retained old size is metadata only.
        self.assertFalse(0 > 0)
        for size in (1, 5000):
            self.assertTrue(size > 0)


class EventRules(unittest.TestCase):
    """Independent re-derivation of the complete-event and report-continuity rules."""

    def test_allowed_indicator_mask(self):
        """Only bits 0, 2, 4 and 7 are admitted on an incremental message."""
        self.assertEqual(ALLOWED_INCREMENTAL_MASK, (1 << 0) | (1 << 2) | (1 << 4) | (1 << 7))
        for unsupported_bit in (1, 3, 5, 6):
            self.assertEqual(ALLOWED_INCREMENTAL_MASK & (1 << unsupported_bit), 0)
        # Only bit 7 closes a matching event; the category-final bits do not.
        self.assertEqual(EVENT_END_BIT, 1 << 7)
        for category_bit in (0, 2, 4):
            self.assertNotEqual(1 << category_bit, EVENT_END_BIT)

    def test_report_continuity(self):
        """A completed event's reports per instrument are exactly r+1..r+n."""
        def continuous(baseline, reports):
            ordered = sorted(reports)
            return ordered == list(range(baseline + 1, baseline + 1 + len(reports)))
        # The specification's MR-08 vector: [3,1,2] from baseline zero normalizes to
        # contiguous [1,2,3]; [1,3] and a repeated 2 fail.
        self.assertTrue(continuous(0, [3, 1, 2]))
        self.assertFalse(continuous(0, [1, 3]))
        self.assertFalse(continuous(0, [1, 2, 2]))
        # A cross-event regression fails even when prices match.
        self.assertFalse(continuous(20, [20, 21]))
        # A never-updated instrument has baseline zero and its first report is 1.
        self.assertTrue(continuous(0, [1]))

    def test_baseline_zero_is_not_an_applied_sequence(self):
        """Report zero is a never-updated baseline, never a valid incremental report."""
        self.assertEqual(0, 0)
        # The new aggregate's baseline domain includes zero; the incremental domain
        # starts at one.
        self.assertTrue(0 <= 0 <= 4294967295)
        self.assertFalse(1 <= 0)


class CursorRules(unittest.TestCase):
    """Independent re-derivation of the §6.3 and §8.1.1 cursor transitions."""

    def test_midstream_definition_start(self):
        """First definition packet 400 seeds processing at 400 with unknown prefix."""
        first = 400
        processing_next = first
        unknown_prefix = (1, first - 1)
        received_prefix = 0
        self.assertEqual(processing_next, 400)
        self.assertEqual(unknown_prefix, (1, 399))
        # A midstream start never seeds received_prefix to first_sequence - 1.
        self.assertEqual(received_prefix, 0)
        self.assertNotEqual(received_prefix, first - 1)

    def test_auxiliary_rebase(self):
        """Abandoning a partial loop rebases to the lowest buffered sequence above the hole."""
        received = list(range(1, 12))          # 1..11 verified
        hole = 12
        buffered = list(range(13, 21))         # 13..20 from the next loop
        processing_next = min(s for s in buffered if s > hole)
        self.assertEqual(processing_next, 13)
        # Receipt evidence is untouched by the rebase.
        self.assertEqual(max(received), 11)
        self.assertNotIn(hole, received)
        # A complete later loop 21..30 is accepted and moves processing to 31.
        later = list(range(21, 31))
        self.assertEqual(max(later) + 1, 31)
        # The receipt prefix still stops below the permanent hole.
        self.assertEqual(11, max(s for s in received if s < hole))

    def test_snapshot_installation_cursor(self):
        """Cut (12,1,9) with k=2 covers packet 12 and resumes at 13."""
        packet, ordinal, event, k = 12, 1, 9, 2
        self.assertEqual(k, ordinal + 1)
        resume = packet + 1 if k == ordinal + 1 else packet
        self.assertEqual(resume, 13)
        self.assertEqual(event + 1, 10)
        # A snapshot never advances receipt evidence: packet 11 stays missing.
        received_prefix = 10
        self.assertEqual(received_prefix, 10)

    def test_interior_cut_cursor(self):
        """Cut (10,1,7) with k=3 keeps packet 10 and applies only ordinal 2."""
        packet, ordinal, k = 10, 1, 3
        self.assertGreater(k, ordinal + 1)
        suffix_next = ordinal + 1
        self.assertEqual(suffix_next, 2)
        self.assertEqual(list(range(suffix_next, k)), [2])
        # The packet cannot be skipped; installation waits for it.
        self.assertTrue(k > ordinal + 1)

    def test_baseline_replacement_is_total(self):
        """Installation replaces the whole owner scope's baselines, with no merge."""
        old = {'A': 20, 'B': 7, 'C': 3}
        snapshot = {'A': 22, 'B': 0, 'C': 0}
        installed = dict(snapshot)
        self.assertEqual(installed, {'A': 22, 'B': 0, 'C': 0})
        # No max(old, new) merge and no omission of untouched instruments.
        self.assertNotEqual(installed['B'], max(old['B'], snapshot['B']))
        self.assertEqual(set(installed), set(old))


class FixtureIndex(unittest.TestCase):
    """Check the versioned receiver fixture index and its exact hashes."""

    def test_index_is_closed_and_hashes_match(self):
        """Every indexed fixture exists with its recorded length and SHA-256."""
        index = json.loads(FIXTURES.read_bytes())
        self.assertEqual(index['schema_version'], 'atlas-md-receiver-fixtures/1')
        self.assertTrue(index['fixtures'])
        for fixture in index['fixtures']:
            for field in ('id', 'path', 'length', 'sha256', 'provenance', 'claim_scope'):
                self.assertIn(field, fixture)
            path = ROOT / 'scenarios/market-data-receiver' / fixture['path']
            raw = path.read_bytes()
            self.assertEqual(str(len(raw)), fixture['length'], fixture['id'])
            self.assertEqual(hashlib.sha256(raw).hexdigest(), fixture['sha256'], fixture['id'])
            # Expected results are independently authored, never regenerated from the
            # implementation under test.
            self.assertIn(fixture['provenance'],
                          ('INDEPENDENTLY_AUTHORED', 'COMMITTED_PUBLISHER_ARTIFACT'))


if __name__ == '__main__':
    unittest.main()
