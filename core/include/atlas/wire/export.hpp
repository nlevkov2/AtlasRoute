// Binary journal/trace fixture scanning and JSONL projection. Scanning records a
// last verified byte offset; corrupt/truncated tails never become successful replay.
// Output contains owned canonical rows, not a writer thread, Parquet or capture agent.
#pragma once
#include <atlas/wire/codec.hpp>
namespace atlas::wire {
struct ExportRow {
  std::string dataset, canonical_json;
};
struct JournalScan {
  contracts::Completeness completeness{contracts::Completeness::incomplete};
  std::size_t last_verified_offset{};
  Error error{Error::need_more};
  std::vector<ExportRow> rows;
};
// Decode the common production codec and export valid records up to the first fault.
// A clean EOF is structurally complete; captured qualification still needs a seal.
JournalScan export_journal(std::span<const std::uint8_t> bytes);
} // namespace atlas::wire
