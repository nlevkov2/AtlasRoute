// Engine observability export: exact JSONL events with causal identities and clock scope.
//
// Purpose and responsibilities
//   The Exporter writes one JSON object per line to `<run-dir>/events.jsonl` through a
//   bounded asynchronous writer (see writer.hpp). Every line carries:
//     * `seq`: export sequence (strictly increasing, gap-free within one run);
//     * `kind`: event family (closed vocabulary documented in engine/README.md);
//     * `clock`: the explicit clock scope of `t_ns` -- clock id 3, epoch 1, domain
//       LOCAL_MONOTONIC (the engine's steady clock shared by the core, the receiver
//       reactor and the gateway reactor), plus host and boot identities;
//     * `t_ns`: the engine-monotonic time the event was applied/observed;
//     * causal identities appropriate to the kind (core input id and CoreSeq admission/
//       commit, parent/child/job/grant/wave ids, receiver observation id, packet
//       sequence, channel/epoch, gateway session/report sequence, request ids).
//   Publisher clocks (SendingTime) are exported verbatim as labelled source timestamps and
//   never mixed with engine time. Values are exact: rationals as "n/d", fixed-point
//   prices as integer coefficients with their scale named by the instrument.
//
// Failure model
//   A full or failed writer latches `failed()`; the host reports the export as incomplete
//   (it never pretends a truncated export is complete). The export is evidence, not a
//   control input: nothing in the engine reads it back.
//
// Threads: core thread only (the writer thread is internal to BoundedFileWriter).
#pragma once
#include <atlas/engine/writer.hpp>
#include <nlohmann/json.hpp>

namespace atlas::engine {

inline constexpr const char *kEngineExportSchema = "atlas-engine-export/1";

class Exporter {
public:
  // Open `path`; `capacity` bounds queued bytes. Host/boot label every line's clock.
  Exporter(const std::filesystem::path &path, std::size_t capacity, std::string host,
           std::string boot);
  // Append one event. `body` keys are merged into the line after the common header.
  void emit(std::string_view kind, std::int64_t t_ns, nlohmann::json body);
  bool close() { return writer_.close(); }
  bool failed() const { return writer_.failed(); }
  std::uint64_t lines() const noexcept { return seq_; }

private:
  BoundedFileWriter writer_;
  std::string host_, boot_;
  std::uint64_t seq_ = 0;
};

// Exact text of a rational ("n/d", or "n" when the denominator is 1).
std::string exact(const Rational &value);

} // namespace atlas::engine
