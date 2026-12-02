// Pure bounded LAB parser fuzz entry point. The same arbitrary bytes exercise each
// independently framed family and economic groups; malformed data must produce an
// explicit result without state changes, undefined behavior or uncontrolled growth.
#include <atlas/wire/export.hpp>
#include <cstddef>
#include <cstdint>
// Invoke production parsers only; no sockets, files or runtime reducers are reachable.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  const std::span<const std::uint8_t> bytes(data, size);
  (void)atlas::wire::decode_gateway(bytes);
  (void)atlas::wire::decode_market(bytes);
  (void)atlas::wire::decode_recovery(bytes);
  (void)atlas::wire::decode_group(bytes);
  (void)atlas::wire::decode_journal_header(bytes);
  (void)atlas::wire::decode_journal_record(bytes);
  (void)atlas::wire::decode_journal_input(bytes);
  (void)atlas::wire::export_journal(bytes);
  return 0;
}
