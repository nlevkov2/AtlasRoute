// Bounded fuzz entry point for the native SBE decoder and the receiver journal reader.
//
// Purpose and responsibilities
//   Drive arbitrary bytes through every production parser that reads untrusted input on
//   the receiver's path: the native datagram decoder on both feed kinds, the receiver
//   journal header and physical record decoders, the versioned export scan, and the
//   payload schema validators. Malformed input must produce an explicit refusal with no
//   undefined behavior, no uncontrolled allocation and no state kept across inputs.
//
// Role in the architecture
//   This is the R6 fuzz obligation for the receiver's untrusted boundaries. The decoder
//   is the only component that reads bytes an exchange or a recovery server produced,
//   and the journal reader is the only component that reads bytes a previous run wrote,
//   so those two are exactly the surfaces that must not be trusted.
//
// Ownership and assumptions
//   * Production parsers only. No socket is opened, no file is read and no reducer is
//     driven, so a crash here is a parser defect and nothing else.
//   * Every entry point is pure with respect to process state, so the order of inputs
//     cannot matter and a finding reproduces from its own input alone.
//   * The input is capped before the decoders see it. A datagram beyond the receive
//     sentinel is not a datagram, so feeding one would exercise a case the transport
//     cannot deliver.
#include <algorithm>
#include <atlas/contracts/native.hpp>
#include <atlas/market_data/native_decoder.hpp>
#include <atlas/wire/receiver_journal.hpp>
#include <cstddef>
#include <cstdint>
#include <span>

// Invoke production parsers only; no sockets, files or runtime reducers are reachable.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  const std::span<const std::uint8_t> bytes(data, size);

  // The native decoder sees at most what a socket can hand it: the receive sentinel is
  // one byte past the maximum datagram, which is how an oversized datagram is detected.
  const auto datagram = bytes.subspan(0, std::min(size, atlas::market_data::kReceiveSentinelBytes));
  // Both feed kinds are driven, because the admitted template set and the group
  // expectations differ between an incremental feed and a definition or snapshot feed.
  (void)atlas::market_data::decode_native_datagram(datagram,
                                                   atlas::contracts::FeedKind::incremental);
  (void)atlas::market_data::decode_native_datagram(datagram,
                                                   atlas::contracts::FeedKind::definition);
  (void)atlas::market_data::decode_native_datagram(datagram, atlas::contracts::FeedKind::snapshot);

  // The journal reader is the other untrusted boundary: these bytes stand for a file a
  // previous run wrote, which a later reader must not trust either.
  (void)atlas::wire::decode_receiver_journal_header(bytes);
  (void)atlas::wire::decode_receiver_physical_record(bytes);
  (void)atlas::wire::export_receiver_journal(bytes);

  // Each payload identity is validated against the same bytes, so a document that
  // happens to parse under one identity cannot be smuggled in under another.
  for (const auto kind : {atlas::wire::ReceiverSchemaKind::receiver_input,
                          atlas::wire::ReceiverSchemaKind::receiver_selection,
                          atlas::wire::ReceiverSchemaKind::receiver_outcome})
    (void)atlas::wire::validate_receiver_journal_json(kind, bytes);
  return 0;
}
