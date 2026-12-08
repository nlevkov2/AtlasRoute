#include "marketlab/live_exchange.hpp"

#include <atlas/core/config.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <thread>

namespace marketlab {

namespace asio = boost::asio;
using asio::ip::tcp;
using Json = nlohmann::json;

TruthLog::TruthLog(const std::filesystem::path &file) {
  std::filesystem::remove(file); // never inherit another file's permissions
  out_.open(file, std::ios::binary);
  std::filesystem::permissions(file, std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write);
  if (!out_)
    throw std::runtime_error("cannot write truth file " + file.string());
}

void TruthLog::finish() {
  if (!out_.flush())
    throw std::runtime_error("truth file is incomplete: write failed");
}

LiveExchange::LiveExchange(asio::io_context &io, const atlas::SharedContractBundle &shared,
                           Exchange &exchange, SegmentServer::Clock clock, InputJournal *journal,
                           StageTrace *trace, TruthLog *truth, Options options)
    : io_(io), shared_(shared), exchange_(exchange), clock_(std::move(clock)), truth_(truth),
      kernel_(io, shared.configuration.run.bytes(), clock_, journal), drain_(io) {
  const auto &run = shared.configuration;
  const auto address = [](const atlas::EndpointBinding &b) {
    return asio::ip::make_address(b.address);
  };
  const auto shifted = [&](const atlas::EndpointBinding &b) {
    return static_cast<unsigned short>(b.port + options.port_offset);
  };
  const auto listen = [&](const atlas::EndpointBinding &b) {
    return tcp::endpoint(address(b), options.ephemeral_ports ? 0 : shifted(b));
  };
  const auto serve = [&](const atlas::EndpointBinding &b) {
    const std::uint32_t id = b.id.value();
    auto &s = servers_[id] =
        std::make_unique<SegmentServer>(io, listen(b), exchange_.gateway(id), clock_);
    s->admit_through([this, id](InputKind kind, auto bytes, auto apply) {
      kernel_.admit(kind, id, std::move(bytes), std::move(apply));
    });
    s->on_event([this, id] { return exchange_.committed(id); });
    exchange_.gateway(id).trace(trace);
  };

  public_ = std::make_unique<PublicFeeds>(io, listen(run.websocket), listen(run.rest), shared,
                                          exchange_, clock_);
  for (auto &[id, endpoint] : exchange_.endpoints()) {
    const auto binding = std::find_if(run.segments.begin(), run.segments.end(),
                                      [&, id = id](const auto &b) { return b.id.value() == id; });
    if (binding == run.segments.end())
      throw std::invalid_argument("run manifest has no gateway for the endpoint");
    serve(*binding);
    const auto &channel = channel_binding(shared, id);
    const std::uint32_t number = channel.id.value();
    const auto rng = [&](const char *name) {
      const auto &s = random_stream(shared, name);
      return Rng(s.seed, s.stream, number);
    };
    auto &feed = feeds_[number] =
        std::make_unique<ABFeed>(io, FeedPath{{address(channel.path_a), shifted(channel.path_a)}},
                                 FeedPath{{address(channel.path_b), shifted(channel.path_b)}},
                                 rng("a-faults"), rng("b-faults"));
    if (truth_)
      feed->on_decision = [this, number](char path, std::span<const std::uint8_t> packet,
                                         bool dropped, SimTime delay) {
        std::uint64_t sequence = 0; // ALMD header, offset 40
        for (std::size_t k = 0; k < 8; ++k)
          sequence |= static_cast<std::uint64_t>(packet[40 + k]) << (8 * k);
        truth_->write(Json{{"type", "packet"},
                           {"channel", number},
                           {"path", std::string(1, path)},
                           {"packet_sequence", std::to_string(sequence)},
                           {"dropped", dropped},
                           {"delay_ns", std::to_string(delay)}}
                          .dump());
      };
    endpoint.feed = [this, &feed = *feed](const Packets &packets) {
      if (tap)
        tap(packets);
      feed.send(packets);
      public_->publish(packets);
    };
    recoveries_[number] = std::make_unique<RecoveryServer>(
        io, listen(channel.recovery), [&endpoint](std::span<const std::uint8_t> request) {
          return endpoint.publisher->recover(request);
        });
  }
  serve(run.broker);
  exchange_.on_reports = [this](std::uint32_t id, const Frames &f) { servers_.at(id)->push(f); };
  public_->health = [this] { return health(); };
  exchange_.on_fault = [this](const Fault &f) { apply(f); };
  if (truth_)
    exchange_.truth([this](const std::string &line) { truth_->write(line); });
}

void LiveExchange::start() {
  exchange_.start(kernel_, clock_); // before any socket can deliver input
  for (auto &[id, s] : servers_)
    s->start();
  for (auto &[id, r] : recoveries_)
    r->start();
  public_->start();
}

void LiveExchange::apply(const Fault &f) {
  using K = Fault::Kind;
  switch (f.kind) {
  case K::Feed:
    if (f.path_a)
      feeds_.at(f.endpoint)->configure('A', f.delay, f.jitter, f.loss_bp);
    if (f.path_b)
      feeds_.at(f.endpoint)->configure('B', f.delay, f.jitter, f.loss_bp);
    return;
  case K::Disconnect:
    return servers_.at(f.endpoint)->disconnect();
  case K::Outage:
    return servers_.at(f.endpoint)->outage(f.duration);
  case K::ReportDelay:
    return servers_.at(f.endpoint)->delay_reports(f.delay);
  case K::ReportDuplicate:
    return servers_.at(f.endpoint)->duplicate_reports(f.count);
  case K::ReportDrop:
    return servers_.at(f.endpoint)->drop_reports(f.count);
  case K::PartialWrite:
    return servers_.at(f.endpoint)->break_next_write();
  case K::ForwardingHold:
    return kernel_.hold(f.endpoint, f.delay);
  case K::StaleHoldings:
    return public_->stale_holdings(f.stale);
  case K::Stall:
    std::this_thread::sleep_for(std::chrono::nanoseconds(f.duration));
    return;
  }
}

std::string LiveExchange::health() {
  const auto &run = shared_.configuration;
  const auto identity = trace_identity(shared_);
  const auto &stats = kernel_.stats();
  const bool behind = stats.last_late > 10'000'000;
  Json out{{"run_id", atlas::id_hex(run.run.bytes())},
           {"boot_id", atlas::id_hex(identity.boot)},
           {"producer_id", identity.producer},
           {"health_sequence", std::to_string(++health_sequence_)},
           {"observed",
            {{"host_id", atlas::id_hex(identity.host)},
             {"boot_id", atlas::id_hex(identity.boot)},
             {"clock_id", 2}, // the process monotonic clock, as in the stage trace
             {"clock_epoch", "1"},
             {"domain", "LOCAL_MONOTONIC"},
             {"value_ns", std::to_string(clock_())}}},
           {"component", "marketlab"},
           {"scope", "exchange"},
           {"state", sealing_ ? "STOPPING"
                     : behind ? "DEGRADED"
                              : "READY"},
           {"reason", sealing_ ? "run is being sealed"
                      : behind ? "the latest timer ran more than 10 ms late"
                               : ""},
           {"queue_high_water", std::to_string(stats.max_pending)},
           {"pool_high_water", "0"},
           {"loss_count", "0"},
           {"last_sealed_watermark", "0"},
           {"spool_bytes", "0"},
           {"upload_state", "IDLE"},
           {"captured_length", nullptr},
           {"original_length", nullptr},
           {"capture_drops", nullptr},
           {"counter_unavailable_reason", "the simulator captures no packets"},
           {"clock_quality", "EXACT_LOCAL"}};
  const auto checked = atlas::validate_shared_json("Health", out.dump());
  if (!checked)
    throw std::logic_error("health record does not match its shared schema");
  return checked.value();
}

void LiveExchange::seal(SimTime drain, std::function<void()> done) {
  if (sealing_)
    return close();
  sealing_ = true;
  done_ = std::move(done);
  kernel_.admit(InputKind::Seal, 0, {}, [this, drain](auto, SimTime now, SimTime) {
    exchange_.seal(now);
    sealed_ = true;
    drained(clock_() + drain);
    return true;
  });
}

void LiveExchange::drained(SimTime until) {
  undelivered_ = std::any_of(servers_.begin(), servers_.end(),
                             [](const auto &s) { return !s.second->idle(); });
  if (!undelivered_ || clock_() >= until) {
    asio::post(io_, [this] { close(); }); // after the sealing event itself was journaled
    return;
  }
  drain_.expires_after(std::chrono::milliseconds(5));
  drain_.async_wait([this, until](boost::system::error_code ec) {
    if (!ec && !closed_)
      drained(until);
  });
}

void LiveExchange::close() {
  if (closed_)
    return;
  closed_ = true;
  drain_.cancel();
  kernel_.stop();
  public_->stop();
  for (auto &[id, r] : recoveries_)
    r->stop();
  for (auto &[id, s] : servers_)
    s->stop();
  if (done_)
    done_();
}

std::string LiveExchange::result(const std::vector<RunArtifact> &artifacts,
                                 bool trace_complete) const {
  Json files = Json::array(), cuts = Json::array(), reasons = Json::array();
  for (const auto &a : artifacts) {
    std::ifstream in(a.file, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    if (!in)
      throw std::runtime_error("cannot read artifact " + a.file.string());
    const std::string hash = atlas::hash_hex(atlas::sha256(bytes));
    files.push_back({{"role", a.role},
                     {"path", a.file.filename().string()},
                     {"object_id", hash},
                     {"sha256", hash},
                     {"length", std::to_string(bytes.size())},
                     {"first_watermark", "0"},
                     {"last_watermark", std::to_string(bytes.size())}, // byte offsets
                     {"sealed", true},
                     {"uploaded", false},
                     {"privacy", a.role == "TRUTH" ? "RESTRICTED_TRUTH" : "PRIVATE"},
                     {"retention_days", shared_.configuration.capture.retention_days}});
  }
  for (const auto &[id, e] : exchange_.endpoints()) {
    const auto &c = e.publisher->cut();
    cuts.push_back({{"channel_id", c.channel_id},
                    {"channel_epoch", std::to_string(c.channel_epoch)},
                    {"packet_sequence", std::to_string(c.packet_sequence)},
                    {"message_ordinal", c.message_ordinal},
                    {"event_ordinal", std::to_string(c.event_ordinal)}});
  }
  if (!sealed_)
    reasons.push_back("run closed before it was sealed");
  if (undelivered_)
    reasons.push_back("reports were still queued when the drain ended");
  if (!trace_complete)
    reasons.push_back("no complete stage trace");
  const bool sealed = sealed_ && !undelivered_;
  const std::string out = Json{
      {"run_id", atlas::id_hex(shared_.configuration.run.bytes())},
      {"configuration_root", atlas::hash_hex(config_hash(shared_))},
      {"lifecycle", sealed ? "SEALED" : "FAILED"},
      {"qualification", "CORRECTNESS_ONLY"},
      {"packet_completeness", "UNKNOWN"}, // nothing here captures packets
      {"trace_completeness", trace_complete ? "COMPLETE" : "UNKNOWN"},
      {"artifacts", std::move(files)},
      {"unresolved_children", Json::array()}, // sealing ends every working order
      {"final_public_cuts", std::move(cuts)},
      {"quality_reasons", std::move(reasons)},
      {"success", sealed}}.dump();
  const auto checked = atlas::validate_shared_json("RunResult", out);
  if (!checked)
    throw std::logic_error("run result does not match its shared schema");
  return checked.value();
}

} // namespace marketlab
