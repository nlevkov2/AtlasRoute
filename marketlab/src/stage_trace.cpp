#include "marketlab/stage_trace.hpp"

#include <boost/asio/post.hpp>

#include <stdexcept>

namespace marketlab {

namespace wire = atlas::wire;

namespace {
template <class T> T must(atlas::Result<T, wire::Error> r) {
  if (!r)
    throw std::logic_error("invalid trace record");
  return r.value();
}
void write(std::ofstream &out, const wire::Bytes &bytes) {
  out.write(reinterpret_cast<const char *>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
}
} // namespace

StageTrace::StageTrace(const std::filesystem::path &file, Identity identity,
                       std::function<SimTime()> clock)
    : identity_(identity), clock_(std::move(clock)), out_(file, std::ios::binary) {
  write(out_, must(wire::encode(wire::JournalHeader{2, // trace file
                                                    identity_.run, identity_.host, identity_.boot,
                                                    identity_.producer, identity_.config_hash})));
  if (!out_.flush())
    throw std::runtime_error("cannot write trace file " + file.string());
}

std::uint64_t StageTrace::finish() {
  writer_.join();
  if (!out_.flush())
    ++lost_;
  return lost_;
}

wire::Id StageTrace::next_id() {
  // Trace IDs take their own region of the market producer's counter space.
  const auto id = atlas::CommandId::generated(identity_.prefix, (0xFFULL << 56) | ++ids_);
  return id.value().bytes();
}

void StageTrace::append(wire::JournalPayload payload, wire::Id id, std::uint64_t sequence) {
  if (queued_ >= kQueue) {
    ++lost_;
    return;
  }
  ++queued_;
  boost::asio::post(
      writer_,
      [this, bytes = must(wire::encode(wire::JournalRecord{sequence, id, std::move(payload)}))] {
        write(out_, bytes);
        if (!out_)
          ++lost_;
        --queued_;
      });
}

wire::Id StageTrace::node(wire::StageCode stage, const wire::Id &child, const wire::Id &request,
                          std::optional<wire::Id> cause, std::optional<wire::ChannelCut> cut,
                          std::string rejected, std::optional<SimTime> at) {
  // Clock 2 is the process monotonic clock; the shared registry only names the virtual clock 1.
  const wire::ClockStamp now{
      identity_.host,
      identity_.boot,
      2,
      1,
      static_cast<std::uint8_t>(wire::ClockDomainCode::local_monotonic_value),
      at ? *at : clock_(),
      {}};
  const wire::Id id = next_id();
  wire::TraceNode n;
  n.node_id = id;
  n.producer_id = identity_.producer;
  n.owner_sequence = ++sequence_;
  n.trace_id = child;
  n.stage = static_cast<std::uint16_t>(stage);
  n.stamp = now;
  n.entities.value = {{static_cast<std::uint16_t>(wire::EntityKindCode::command_value), request},
                      {static_cast<std::uint16_t>(wire::EntityKindCode::child_value), child}};
  n.outcome = static_cast<std::uint16_t>(rejected.empty() ? wire::TraceOutcomeCode::ok_value
                                                          : wire::TraceOutcomeCode::rejected_value);
  n.reason.value = std::move(rejected);
  n.cut = cut;
  append(std::move(n), id, sequence_);
  if (cause)
    append(wire::TraceEdge{*cause,
                           id,
                           static_cast<std::uint8_t>(wire::TraceEdgeKindCode::causes_value),
                           static_cast<std::uint8_t>(wire::CorrelationQualityCode::exact_value),
                           {}},
           next_id(), ++sequence_);
  return id;
}

} // namespace marketlab
