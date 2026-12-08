// Independently compiled market-data receiver contract consumer.
//
// Purpose and responsibilities
//   Read the receiver's two published contracts — the `atlas-md-receiver/1` companion
//   binding and the version-two journal payloads — through the shared contract library
//   alone, and report a canonical projection of what was read. This proves the
//   contracts are consumable by a program that is not the receiver.
//
// Role in the architecture
//   This is the R6 independent-consumer obligation. It deliberately links only
//   `atlas::config` and `atlas::trace`: no receiver library, no receiver header and no
//   simulator target. If the companion or the journal payloads could only be read by
//   code inside `market_data/`, they would not be contracts, and this program would not
//   compile.
//
// Ownership and assumptions
//   * The receiver's own admission logic is not reachable here. This program validates
//     documents against the trusted registries and nothing more, so it cannot
//     accidentally depend on receiver behaviour to make a document parse.
//   * Reading a companion says nothing about readiness. A document that validates is a
//     well formed binding, not an admitted or ready component, and this program does
//     not claim otherwise.
#include <atlas/core/config.hpp>
#include <atlas/wire/receiver_journal.hpp>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace {

// Read one artifact's exact bytes, or an empty optional when it cannot be read.
std::optional<std::string> read_bytes(const char *path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    return std::nullopt;
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

} // namespace

// Validate the companion binding and, when given, a journal file, then report what was
// read. A nonzero exit identifies which contract refused the input.
int main(int argc, char **argv) {
  if (argc < 2 || argc > 3) {
    std::cerr << "USAGE: atlas-receiver-consumer RECEIVER_BINDING [RECEIVER_JOURNAL]\n";
    return 2;
  }
  const auto binding = read_bytes(argv[1]);
  if (!binding) {
    std::cerr << "FILE_IO:" << argv[1] << '\n';
    return 1;
  }
  // The companion is validated through the trusted `receiver:` registry. There is no
  // implicit fallback to another registry, so a document that is not a companion is
  // refused rather than read as something else.
  auto checked = atlas::validate_shared_json("receiver:ReceiverRunBinding", *binding);
  if (!checked) {
    std::cerr << checked.error().code << ":" << checked.error().path << '\n';
    return 1;
  }
  // The canonical form is reported, not the input bytes, so a noncanonical input is
  // visible as a difference rather than passed along.
  std::cout << "{\"companion_bytes\":" << binding->size()
            << ",\"companion_canonical_bytes\":" << checked.value().size()
            << ",\"companion_canonical\":"
            << (*binding == checked.value() ? "true" : "false")
            // The registry this document was validated against is named explicitly, so
            // the projection says which contract accepted it rather than only that one
            // did. The receiver's own schema-identity accessors are deliberately not
            // reachable from here: this program links no receiver library.
            << ",\"companion_registry\":\"receiver:ReceiverRunBinding\""
            << ",\"journal_file_version\":" << atlas::wire::kReceiverFileVersion
            << ",\"journal_file_kind\":" << atlas::wire::kReceiverFileKind;

  if (argc == 3) {
    const auto journal = read_bytes(argv[2]);
    if (!journal) {
      std::cerr << "FILE_IO:" << argv[2] << '\n';
      return 1;
    }
    const std::span<const std::uint8_t> bytes(
        reinterpret_cast<const std::uint8_t *>(journal->data()), journal->size());
    auto header = atlas::wire::decode_receiver_journal_header(bytes);
    if (!header) {
      std::cerr << "JOURNAL_HEADER:" << atlas::wire::error_name(header.error) << '\n';
      return 1;
    }
    // The scan validates framing, CRC, fragmentation and every payload against the
    // trusted closed schemas, so a consumer gets whole validated rows or an explicit
    // incompleteness — never a row with missing fields.
    const auto scan = atlas::wire::export_receiver_journal(bytes);
    std::cout << ",\"journal_rows\":" << scan.rows.size()
              << ",\"journal_last_verified_offset\":" << scan.last_verified_offset
              << ",\"journal_complete\":"
              << (scan.completeness == atlas::contracts::Completeness::complete ? "true" : "false")
              << ",\"journal_reason\":\"" << atlas::wire::error_name(scan.error) << '"';
    if (scan.error != atlas::wire::Error::none) {
      // Trace loss is reported as a failure of this consumer too: an incomplete journal
      // cannot be presented as a complete read.
      std::cout << ",\"receiver_component_ready\":false,\"engine_trading_ready\":false}\n";
      return 1;
    }
  }
  // Reading a contract is not readiness. This consumer never promotes either.
  std::cout << ",\"receiver_component_ready\":false,\"engine_trading_ready\":false}\n";
  return 0;
}
