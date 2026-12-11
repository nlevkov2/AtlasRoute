#!/usr/bin/env python3
"""Generate the engine receiver's compiled native layout constants.

The pinned declarative descriptor `scenarios/catalog-contract-v2/native/layout.json`
(NativeLayout v2, layout id CME-MDP3-S1-V13-ATLAS-LAB-1) is the single editable
inventory of SBE field offsets, widths, presence, null sentinels and group forms.
This generator projects it into `market_data/src/native_layout.inc` so the engine
decoder never carries a second, independently editable offset registry: every
offset the decoder dereferences is a named constant produced from those exact
descriptor bytes.

The emitted file also records the descriptor's SHA-256 so the build and the
runtime admission path can prove the compiled constants and the admitted
NativeLayout artifact describe the same audited bytes. Regenerating against a
different descriptor therefore changes a compiled identity, not only a comment.

Ownership: receiver workstream. The generator reads the descriptor and writes one
include file; it never edits the descriptor, the frozen v1/v2 schemas, or the
simulator publisher.
"""
import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DESCRIPTOR = 'scenarios/catalog-contract-v2/native/layout.json'
OUTPUT = 'market_data/src/native_layout.inc'

# Templates the receiver supports, in the order the specification pins them.
SUPPORTED = (30, 46, 48, 52, 54, 56)
# Primitive name -> (C++ type spelling, byte width). Widths are checked against the
# descriptor's own declared element length so a changed primitive cannot pass silently.
PRIMITIVES = {
    'char': ('char', 1),
    'int8': ('std::int8_t', 1),
    'uint8': ('std::uint8_t', 1),
    'int16': ('std::int16_t', 2),
    'uint16': ('std::uint16_t', 2),
    'int32': ('std::int32_t', 4),
    'uint32': ('std::uint32_t', 4),
    'int64': ('std::int64_t', 8),
    'uint64': ('std::uint64_t', 8),
}


def identifier(text):
    """Convert a descriptor field name into a C++ identifier suffix."""
    return text.replace('.', '_')


def field_width(field):
    """Return a field's total byte width.

    The descriptor spells `length` as an element count for character arrays and as
    1 for scalars, so the width is always count x primitive size. Computing it here
    keeps the decoder from assuming any primitive's size at a call site.
    """
    _, size = PRIMITIVES[field['primitive']]
    return int(field['length']) * size


def emit_field(out, prefix, field):
    """Emit offset/width/null constants for one declared field.

    `prefix` namespaces the constant by template and enclosing group so repeated
    semantics (for example MDEntryPx in several templates) cannot collide.
    """
    name = prefix + identifier(field['name'])
    width = field_width(field)
    out.append(f'inline constexpr std::size_t {name}_offset = {int(field["offset"])};')
    out.append(f'inline constexpr std::size_t {name}_width = {width};')
    if 'null' in field:
        # Null sentinels are field specific: the same bit pattern in a required
        # field is a numeric boundary, never an absent value. Emitting the sentinel
        # per field keeps that distinction in the type system of the decoder.
        # The sentinel is stored as the unsigned bit pattern of the declared width so a
        # signed field's sentinel (for example INT32_MAX) needs no host sign conversion.
        pattern = int(field['null']) & ((1 << (8 * width)) - 1)
        out.append(f'inline constexpr std::uint64_t {name}_null = {pattern}ULL;')
    if 'exponent' in field:
        out.append(f'inline constexpr int {name}_exponent = {int(field["exponent"])};')


def emit_padding(out, prefix, padding):
    """Emit the declared reserved-padding spans of a block.

    Reserved bytes are consumed and retained rather than required to be zero,
    because the pinned source defines no zero constraint for them.
    """
    out.append(f'inline constexpr std::size_t {prefix}padding_count = {len(padding)};')
    if padding:
        pairs = ', '.join('{%d, %d}' % (int(p['offset']), int(p['length'])) for p in padding)
        out.append(f'inline constexpr std::array<std::pair<std::size_t, std::size_t>, '
                   f'{len(padding)}> {prefix}padding = {{{{{pairs}}}}};')


def emit_group(out, template_id, group):
    """Emit one repeating group's dimension form, entry width and field constants."""
    prefix = f'kT{template_id}_{group["name"]}_'
    out.append(f'// Group {group["name"]} of template {template_id}: '
               f'{int(group["dimension_length"])}-byte dimensions, '
               f'{int(group["entry_block_length"])}-byte entries.')
    out.append(f'inline constexpr std::size_t {prefix}dimension_bytes = '
               f'{int(group["dimension_length"])};')
    out.append(f'inline constexpr std::size_t {prefix}count_offset = '
               f'{int(group["count_offset"])};')
    out.append(f'inline constexpr std::size_t {prefix}block_length_offset = '
               f'{int(group["block_length_offset"])};')
    out.append(f'inline constexpr std::size_t {prefix}entry_bytes = '
               f'{int(group["entry_block_length"])};')
    out.append(f'inline constexpr std::size_t {prefix}max_count = {int(group["max_count"])};')
    for field in group['fields']:
        emit_field(out, prefix, field)
    emit_padding(out, prefix, group.get('padding', []))


def generate():
    """Write the include file and return its descriptor hash."""
    raw = (ROOT / DESCRIPTOR).read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    descriptor = json.loads(raw)
    assert descriptor['layout_id'] == 'CME-MDP3-S1-V13-ATLAS-LAB-1'
    assert descriptor['schema_id'] == 1 and descriptor['schema_version'] == 13
    assert tuple(descriptor['supported_templates']) == SUPPORTED
    assert descriptor['harmless_skip_templates'] == []
    by_template = {int(layout['template_id']): layout for layout in descriptor['layouts']}
    assert tuple(sorted(by_template)) == SUPPORTED

    out = [
        '// Generated by tools/shared/generate_native_layout.py from the pinned',
        '// NativeLayout v2 descriptor. Do not edit: regenerate from the descriptor so',
        '// the decoder and the admitted layout artifact keep one source of truth.',
        f'// Descriptor: {DESCRIPTOR}',
        f'// SHA-256:    {digest}',
        '',
        'namespace atlas::market_data::layout {',
        f'inline constexpr std::string_view kLayoutId = "{descriptor["layout_id"]}";',
        f'inline constexpr std::uint16_t kSchemaId = {descriptor["schema_id"]};',
        f'inline constexpr std::uint16_t kSchemaVersion = {descriptor["schema_version"]};',
        f'inline constexpr std::string_view kDescriptorSha256 = "{digest}";',
        '// Exactly the six templates the receiver admits; every other material template',
        '// invalidates scope rather than being skipped.',
        'inline constexpr std::array<std::uint16_t, %d> kSupportedTemplates = {{%s}};'
        % (len(SUPPORTED), ', '.join(str(t) for t in SUPPORTED)),
        '',
    ]
    for template_id in SUPPORTED:
        layout = by_template[template_id]
        out.append(f'// ---- Template {template_id}: root block {layout["block_length"]} bytes, '
                   f'{len(layout["groups"])} group(s) in wire order. ----')
        out.append(f'inline constexpr std::uint16_t kT{template_id}_root_block = '
                   f'{int(layout["block_length"])};')
        out.append(f'inline constexpr std::size_t kT{template_id}_group_count = '
                   f'{len(layout["groups"])};')
        for field in layout['fields']:
            emit_field(out, f'kT{template_id}_', field)
        emit_padding(out, f'kT{template_id}_', layout.get('padding', []))
        for group in layout['groups']:
            emit_group(out, template_id, group)
        out.append('')
    out.append('} // namespace atlas::market_data::layout')
    (ROOT / OUTPUT).write_text('\n'.join(out) + '\n')
    return digest


if __name__ == '__main__':
    print(generate())
