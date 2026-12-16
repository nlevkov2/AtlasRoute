// Non-sending journal fixture exporter CLI. Produces small JSONL rows through the
// production byte codec and a separate scan result containing verified tail offsets.
// A nonzero exit identifies corrupt/truncated input, even if valid prefix rows exist.
//
// The file header's version selects the record decoder. A version-one journal or trace
// file exports exactly the datasets it always has; a version-two receiver journal
// exports its logical rows into the versioned `receiver_events` sidecar instead. There
// is no automatic downgrade and no per-record mixed parsing.
#include <atlas/wire/export.hpp>
#include <atlas/wire/receiver_journal.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
// Export only to an explicitly supplied directory, retaining separate dataset names.
int main(int argc, char **argv) {
  if (argc != 3) {
    std::cerr << "USAGE: atlas-trace-export INPUT OUTPUT_DIRECTORY\n";
    return 2;
  }
  std::ifstream file(argv[1], std::ios::binary);
  if (!file)
    return 2;
  atlas::wire::Bytes bytes{std::istreambuf_iterator<char>(file), {}};
  // A version-two receiver journal is recognized by its own header; every other input
  // keeps the unchanged version-one path, including its datasets and field validation.
  const bool receiver = bool(atlas::wire::decode_receiver_journal_header(bytes));
  auto scan =
      receiver ? atlas::wire::export_receiver_journal(bytes) : atlas::wire::export_journal(bytes);
  std::filesystem::create_directories(argv[2]);
  std::map<std::string, std::ofstream> outputs;
  for (const auto &row : scan.rows) {
    if (!outputs.contains(row.dataset))
      outputs.emplace(row.dataset, std::filesystem::path(argv[2]) / (row.dataset + ".jsonl"));
    outputs.at(row.dataset) << row.canonical_json << '\n';
  }
  std::ofstream result(std::filesystem::path(argv[2]) / "scan.json");
  result << "{\"scope\":\"CONTRACT_ONLY\",\"last_verified_offset\":\"" << scan.last_verified_offset
         << "\",\"structural_completeness\":\""
         << (scan.error == atlas::wire::Error::none ? "COMPLETE" : "INCOMPLETE")
         << "\",\"captured_completeness\":\"UNKNOWN\",\"reason\":\""
         << atlas::wire::error_name(scan.error) << "\"}\n";
  std::cout << "CONTRACT_ONLY verified_offset=" << scan.last_verified_offset
            << " records=" << scan.rows.size()
            << " format=" << (receiver ? "ATJR_V2_RECEIVER" : "ATJR_V1") << '\n';
  return scan.error == atlas::wire::Error::none ? 0 : 1;
}
