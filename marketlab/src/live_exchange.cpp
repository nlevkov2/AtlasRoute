// Open manifest-selected simulator delivery only after endpoint, port and native
// role admission. Translate each complete source LAB event once for native UDP;
// WebSocket/public volume consumes LAB only. Truth reads format-specific sequence
// offsets, and queued/failed sends remain visible in run completeness.
#include "marketlab/live_exchange.hpp"

#include <atlas/core/config.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>

namespace marketlab {

namespace asio = boost::asio;
using asio::ip::tcp;
using Json = nlohmann::json;

// Create an owner-private truth artifact without inheriting permissive file modes.
TruthLog::TruthLog(const std::filesystem::path &file) {
  std::filesystem::remove(file); // never inherit another file's permissions
  out_.open(file, std::ios::binary);
  std::filesystem::permissions(file, std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write);
  if (!out_)
    throw std::runtime_error("cannot write truth file " + file.string());
}

// Flush the owned output and refuse incomplete persistent evidence.
void TruthLog::finish() {
  if (!out_.flush())
    throw std::runtime_error("truth file is incomplete: write failed");
}

// Validate every delivery binding before constructing listeners, then attach each
// selected format to the same owner and shared bounded A/B delivery budget.
LiveExchange::LiveExchange(asio::io_context &io, const atlas::SharedContractBundle &shared,
                           Exchange &exchange, SegmentServer::Clock clock, InputJournal *journal,
                           StageTrace *trace, TruthLog *truth, Options options)
    : io_(io), shared_(shared), exchange_(exchange), clock_(std::move(clock)), truth_(truth),
      kernel_(
          io, shared.configuration.run.bytes(), clock_, journal, exchange.kernel_capacity(),
          shared.configuration.v2
              ? std::min<std::size_t>(16, std::max<std::size_t>(1, exchange.kernel_capacity() / 4))
              : 0),
      drain_(io) {
  const auto &run = shared.configuration;
  // Validate the entire shifted registry before creating the first listener.
  std::set<std::tuple<std::string, unsigned, atlas::Protocol>> flows;
  const auto check_endpoint = [&](const atlas::EndpointBinding &endpoint) {
    const auto port = static_cast<std::uint32_t>(endpoint.port) + options.port_offset;
    if (port == 0 || port > 65535)
      throw std::invalid_argument("PORT_OVERFLOW: shifted endpoint");
    if (!flows.emplace(endpoint.address, port, endpoint.protocol).second)
      throw std::invalid_argument("DUPLICATE_ENDPOINT: shifted flow");
  };
  for (const auto &endpoint : run.segments)
    check_endpoint(endpoint);
  check_endpoint(run.broker);
  check_endpoint(run.websocket);
  check_endpoint(run.rest);
  for (const auto &channel : run.channels) {
    check_endpoint(channel.path_a);
    check_endpoint(channel.path_b);
    check_endpoint(channel.recovery);
  }
  if (run.v2) {
    feed_budget_->packet_limit = run.v2->limits.pending_feed_packets;
    feed_budget_->byte_limit = run.v2->limits.pending_feed_bytes;
    for (const auto &binding : run.v2->native) {
      check_endpoint(binding.definition_a);
      check_endpoint(binding.definition_b);
      check_endpoint(binding.snapshot_a);
      check_endpoint(binding.snapshot_b);
      if (std::find(run.v2->publication_channels.begin(), run.v2->publication_channels.end(),
                    binding.incremental) != run.v2->publication_channels.end()) {
        if (!run.v2->native_audited || !run.v2->publisher_tested)
          throw std::invalid_argument(
              "PUBLISHER_CAPABILITY_UNAVAILABLE: audited native publisher required");
        if (!run.v2->native_utc_origin)
          throw std::invalid_argument("CLOCK_BINDING: native UTC origin required");
      }
    }
  }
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
                                 rng("a-faults"), rng("b-faults"), feed_budget_);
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
  if (run.v2)
    for (const auto &binding : run.v2->native) {
      if (std::find(run.v2->publication_channels.begin(), run.v2->publication_channels.end(),
                    binding.incremental) == run.v2->publication_channels.end())
        continue;
      auto endpoint = std::find_if(
          exchange_.endpoints().begin(), exchange_.endpoints().end(), [&](const auto &entry) {
            return entry.second.publisher->cut().channel_id == binding.source.value();
          });
      if (endpoint == exchange_.endpoints().end())
        throw std::invalid_argument("CHANNEL_SELECTION: source endpoint not running");
      auto &stream = native_[binding.incremental.value()];
      stream.binding = binding;
      stream.publisher = endpoint->second.native.get();
      if (!stream.publisher)
        throw std::logic_error("native publisher owner missing");
      stream.definition_timer = std::make_unique<asio::steady_timer>(io);
      stream.snapshot_timer = std::make_unique<asio::steady_timer>(io);
      for (const auto &resolved : run.v2->channels)
        if (resolved.incremental_channel_id == binding.incremental) {
          const auto number = resolved.channel_id.value();
          const auto &a = random_stream(shared, "a-faults"), &b = random_stream(shared, "b-faults");
          auto &feed = feeds_[number] = std::make_unique<ABFeed>(
              io, FeedPath{{address(resolved.path_a), shifted(resolved.path_a)}},
              FeedPath{{address(resolved.path_b), shifted(resolved.path_b)}},
              Rng(a.seed, a.stream, number), Rng(b.seed, b.stream, number), feed_budget_);
          if (truth_)
            feed->on_decision = [this, number](char path, std::span<const std::uint8_t> packet,
                                               bool dropped, SimTime delay) {
              if (packet.size() < 12)
                throw std::logic_error("short native packet");
              std::uint32_t sequence = 0;
              for (std::size_t index = 0; index < 4; ++index)
                sequence |= static_cast<std::uint32_t>(packet[index]) << (8 * index);
              truth_->write(Json{{"type", "packet"},
                                 {"channel", number},
                                 {"path", std::string(1, path)},
                                 {"packet_sequence", std::to_string(sequence)},
                                 {"dropped", dropped},
                                 {"delay_ns", std::to_string(delay)}}
                                .dump());
            };
        }
      const auto channel =
          std::find_if(run.channels.begin(), run.channels.end(),
                       [&](const auto &value) { return value.id == binding.incremental; });
      recoveries_[binding.incremental.value()] = std::make_unique<RecoveryServer>(
          io, listen(channel->recovery),
          [&stream, &source = *endpoint->second.publisher](std::span<const std::uint8_t> request) {
            return stream.publisher->recover(request, source);
          });
    }
  exchange_.on_native = [this](std::uint32_t channel, const Packets &packets) {
    feeds_.at(channel)->send(packets);
  };
  serve(run.broker);
  exchange_.on_reports = [this](std::uint32_t id, const Frames &f) { servers_.at(id)->push(f); };
  public_->health = [this] { return health(); };
  exchange_.on_fault = [this](const Fault &f) { apply(f); };
  if (truth_)
    exchange_.truth([this](const std::string &line) { truth_->write(line); });
}

// Begin owner admission before sockets can introduce external inputs.
void LiveExchange::start() {
  exchange_.start(kernel_, clock_); // before any socket can deliver input
  for (auto &[id, s] : servers_)
    s->start();
  for (auto &[id, r] : recoveries_)
    r->start();
  public_->start();
  // Post after OPEN is admitted so loops cannot precede complete opening state.
  asio::post(io_, [this] {
    for (auto &[id, stream] : native_) {
      (void)stream;
      native_loop(id, true);
      native_loop(id, false);
    }
  });
}

// Apply ordered fault settings only to subsequently admitted transport work.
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
  case K::FenceDrop: // applied by Exchange::scripted
  case K::LateGroup:
    return;
  }
}

// Describe current simulator delivery state without claiming packet capture qualification.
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

// Stop new admission and terminate working orders at one ordered boundary.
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

// Wait within the seal deadline for outstanding report delivery and delayed market-data sends
// before closing owners.
void LiveExchange::drained(SimTime until) {
  undelivered_ = std::any_of(servers_.begin(), servers_.end(),
                             [](const auto &s) { return !s.second->idle(); });
  const bool sending = feed_budget_->pending_packets != 0; // e.g. a FEED fault's delay
  if ((!undelivered_ && !sending) || clock_() >= until) {
    asio::post(io_, [this] { close(); }); // after the sealing event itself was journaled
    return;
  }
  drain_.expires_after(std::chrono::milliseconds(5));
  drain_.async_wait([this, until](boost::system::error_code ec) {
    if (!ec && !closed_)
      drained(until);
  });
}

// Cancel owner timers and close delivery services exactly once.
void LiveExchange::close() {
  if (closed_)
    return;
  closed_ = true;
  drain_.cancel();
  for (auto &[id, stream] : native_) {
    (void)id;
    stream.definition_timer->cancel();
    stream.snapshot_timer->cancel();
  }
  kernel_.stop();
  public_->stop();
  for (auto &[id, r] : recoveries_)
    r->stop();
  for (auto &[id, s] : servers_)
    s->stop();
  if (done_)
    done_();
}

// Describe actual seal, delivery and artifact completeness without fabricating capture evidence.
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
  bool publication_failed = feed_budget_->pending_packets != 0 || feed_budget_->exhausted != 0;
  for (const auto &[id, feed] : feeds_) {
    (void)id;
    publication_failed |= feed->stats_a().failed != 0 || feed->stats_b().failed != 0;
  }
  if (publication_failed)
    reasons.push_back("publication sends pending, failed or exhausted");
  for (const auto &[id, stream] : native_) {
    (void)id;
    const auto &cut = stream.publisher->cut();
    cuts.push_back({{"channel_id", cut.channel_id},
                    {"channel_epoch", std::to_string(cut.channel_epoch)},
                    {"packet_sequence", std::to_string(cut.packet_sequence)},
                    {"message_ordinal", cut.message_ordinal},
                    {"event_ordinal", std::to_string(cut.event_ordinal)}});
  }
  const bool sealed = sealed_ && !undelivered_ && !publication_failed;
  Json document = Json{{"run_id", atlas::id_hex(shared_.configuration.run.bytes())},
                       {"configuration_root", atlas::hash_hex(config_hash(shared_))},
                       {"lifecycle", sealed ? "SEALED" : "FAILED"},
                       {"qualification", "CORRECTNESS_ONLY"},
                       {"packet_completeness", "UNKNOWN"}, // nothing here captures packets
                       {"trace_completeness", trace_complete ? "COMPLETE" : "UNKNOWN"},
                       {"artifacts", std::move(files)},
                       {"unresolved_children", Json::array()}, // sealing ends every working order
                       {"final_public_cuts", std::move(cuts)},
                       {"quality_reasons", std::move(reasons)},
                       {"success", sealed}};
  if (shared_.configuration.v2) {
    document["stream_packet_watermarks"] = Json::array();
    for (const auto selected : shared_.configuration.v2->publication_channels) {
      std::uint64_t sequence = 0, epoch = 1;
      for (const auto &c : shared_.configuration.channels) // native streams too, not only LAB
        if (c.id == selected)
          epoch = c.epoch.value();
      bool found = false;
      for (const auto &[id, endpoint] : exchange_.endpoints()) {
        (void)id;
        const auto &cut = endpoint.publisher->cut();
        if (cut.channel_id == selected.value()) {
          sequence = cut.packet_sequence;
          epoch = cut.channel_epoch;
          found = true;
        }
      }
      for (const auto &[id, stream] : native_) {
        (void)id;
        if (stream.binding.incremental == selected) {
          sequence = stream.publisher->cut().packet_sequence;
          found = true;
        }
        if (stream.binding.definition == selected) {
          sequence = stream.publisher->definition_sequence();
          found = true;
        }
        if (stream.binding.snapshot == selected) {
          sequence = stream.publisher->snapshot_sequence();
          found = true;
        }
      }
      if (!found)
        throw std::logic_error("CHANNEL_SELECTION: no publication watermark owner");
      document["stream_packet_watermarks"].push_back(
          {{"channel_id", selected.value()},
           {"channel_epoch", std::to_string(epoch)},
           {"last_canonical_sequence", std::to_string(sequence)}});
    }
  }
  const auto checked = atlas::validate_shared_json(
      shared_.configuration.v2 ? "v2:RunResult" : "RunResult", document.dump());
  if (!checked)
    throw std::logic_error("run result does not match its shared schema");
  return checked.value();
}

// Auxiliary emission is admitted to the same owner kernel and journal as client
// inputs, so replay reproduces native bytes and sequence/cut domains exactly.
void LiveExchange::native_loop(std::uint32_t channel, bool definitions) {
  if (closed_ || sealing_)
    return;
  kernel_.at(clock_(), definitions ? InputKind::NativeDefinition : InputKind::NativeSnapshot,
             channel, [this, channel, definitions](auto, SimTime now, SimTime) {
               if (closed_ || sealing_)
                 return false;
               exchange_.native_loop(channel, definitions, now);
               auto &stream = native_.at(channel);
               const auto interval = definitions ? stream.binding.definition_interval_ns
                                                 : stream.binding.snapshot_interval_ns;
               auto &timer = definitions ? *stream.definition_timer : *stream.snapshot_timer;
               timer.expires_after(std::chrono::nanoseconds(interval));
               timer.async_wait([this, channel, definitions](boost::system::error_code error) {
                 if (!error)
                   native_loop(channel, definitions);
               });
               return true;
             });
}

} // namespace marketlab
