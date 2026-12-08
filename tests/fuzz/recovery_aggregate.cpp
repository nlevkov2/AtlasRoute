// Bounded fuzz entry point for the recovery aggregate and the receiver companion.
//
// Purpose and responsibilities
//   Drive arbitrary bytes through the JSON contract validators the receiver applies to
//   untrusted documents: the native market snapshot aggregate that an ALRC carrier
//   delivers, the receiver companion binding, and the three shared registries the
//   receiver reads through. A malformed, hostile or truncated document must produce an
//   explicit validation error rather than a crash, an unbounded allocation or a partly
//   applied state.
//
// Role in the architecture
//   This is the R6 fuzz obligation for the receiver's contract boundary. The aggregate
//   is the only JSON the receiver installs state from, so a parser defect there would
//   be a path from a recovery server straight into the book store.
//
// Ownership and assumptions
//   * Validators only. Nothing here installs state, opens a socket or reads a file, so
//     a finding is a validator defect and nothing else.
//   * The input is capped at the admitted aggregate ceiling before the validators see
//     it, because a larger document is refused on size alone and would only exercise
//     that one check.
//   * The context the aggregate is validated against is fixed and well formed. The
//     document under test is the untrusted side; a fuzzed context would test the
//     caller, not the parser.
#include <algorithm>
#include <atlas/core/config.hpp>
#include <atlas/wire/codec.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace {

// The admitted aggregate ceiling. A larger document is refused on size alone, so there
// is nothing to learn from feeding one.
constexpr std::size_t kAggregateCeiling = 4u * 1024u * 1024u;

// Build the fixed, well formed context the aggregate is validated against.
//
// The context names the expected run, channel, epoch, mode and schema identity. It is
// deliberately constant: the document is the untrusted input, and fuzzing the context
// would exercise the caller rather than the parser.
atlas::wire::NativeSnapshotContext context() {
  atlas::wire::NativeSnapshotContext value;
  // Recognizable nonzero identities. A zero identity is refused on its own, so a zero
  // context would stop every document at the same first check.
  value.run_id.fill(0x11);
  value.config_hash.fill(0x22);
  value.catalog_hash.fill(0x33);
  value.run_manifest_sha256.fill(0x44);
  value.shared_bundle_root.fill(0x55);
  value.native_layout_sha256.fill(0x66);
  return value;
}

} // namespace

// Invoke production validators only; no state is installed and no file is opened.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  const std::string_view document(reinterpret_cast<const char *>(data),
                                  std::min(size, kAggregateCeiling));
  const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t *>(document.data()),
                                            document.size());

  // The aggregate the receiver would install state from. The envelope cut it is checked
  // against is fixed and well formed for the same reason the context is: the document is
  // the untrusted side of this comparison.
  atlas::wire::ChannelCut expected;
  expected.channel_id = 101;
  expected.channel_epoch = 1;
  expected.packet_sequence = 1;
  expected.message_ordinal = 1;
  expected.event_ordinal = 1;
  (void)atlas::wire::validate_native_market_snapshot(bytes, context(), expected);

  // Every registry the receiver reads through, each under its own explicit prefix. There
  // is no implicit fallback from one registry to another, so each is driven separately
  // and a document accepted by one must not be accepted by the rest by accident.
  for (const auto *kind : {"native:NativeMarketSnapshot", "receiver:ReceiverRunBinding",
                           "receiver:ReceiverCapabilityEvidence", "mdjournal:ReceiverInput",
                           "mdjournal:ReceiverSelection", "mdjournal:ReceiverOutcome"})
    (void)atlas::validate_shared_json(kind, document);
  return 0;
}
