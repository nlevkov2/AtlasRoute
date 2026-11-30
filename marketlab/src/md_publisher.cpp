#include "marketlab/md_publisher.hpp"

#include <stdexcept>

namespace marketlab {

using namespace md;

MarketDataPublisher::MarketDataPublisher(std::uint16_t channel, std::uint32_t segment,
                                         std::vector<PublishedInstrument> instruments)
    : channel_(channel), segment_(segment), instruments_(std::move(instruments)),
      rpt_seq_(instruments_.size(), 0) {
    for (const auto& i : instruments_)
        if (!i.book) throw std::invalid_argument("MarketDataPublisher: missing book");
}

namespace {
// Split one event's messages into packets of at most kMaxPacketBytes; EventEnd closes the event.
// Incremental events advance *sequence and *event; snapshots pass nullptr and carry 0.
Packets packetize(std::uint16_t channel, std::vector<Message> messages, SimTime now,
                  std::uint64_t* sequence, std::uint64_t* event) {
    messages.push_back(EventEnd{event ? ++*event : 0});
    Packets out;
    Packet packet{{channel, 0, now}, {}};
    std::size_t size = kPacketHeaderBytes;
    auto flush = [&] {
        packet.header.sequence = sequence ? ++*sequence : 0;
        out.push_back(encode(packet));
        packet.messages.clear();
        size = kPacketHeaderBytes;
    };
    for (auto& m : messages) {
        if (size + encoded_size(m) > kMaxPacketBytes) flush();
        size += encoded_size(m);
        packet.messages.push_back(std::move(m));
    }
    flush();
    return out;
}
}  // namespace

Packets MarketDataPublisher::definitions(SimTime now) {
    std::vector<Message> messages;
    for (std::size_t k = 0; k < instruments_.size(); ++k) {
        const auto& i = instruments_[k];
        const InstrumentRules& r = i.book->rules();
        messages.push_back(Definition{i.instrument, segment_, r.tick, r.lot_step, r.min_price, r.max_price, i.symbol});
        messages.push_back(Status{i.instrument, rpt_seq_[k], TradingState::Open});
    }
    return packetize(channel_, std::move(messages), now, &last_sequence_, &last_event_);
}

Packets MarketDataPublisher::publish(SimTime now) {
    std::vector<Message> messages;
    for (std::size_t k = 0; k < instruments_.size(); ++k) {
        const auto& i = instruments_[k];
        const BookChanges c = i.book->take_changes();
        for (const auto& t : c.trades)
            messages.push_back(Trade{i.instrument, ++rpt_seq_[k], t.aggressor, t.price, t.qty, t.orders});
        for (const auto& l : c.levels)
            messages.push_back(BookDelta{i.instrument, ++rpt_seq_[k], l.side, l.price, l.qty, l.orders});
    }
    if (messages.empty()) return {};
    return packetize(channel_, std::move(messages), now, &last_sequence_, &last_event_);
}

Packets MarketDataPublisher::snapshot(SimTime now) const {
    std::vector<Message> messages{SnapshotCut{last_sequence_}};
    for (std::size_t k = 0; k < instruments_.size(); ++k) {
        const auto& i = instruments_[k];
        if (i.book->has_changes())
            throw std::logic_error("snapshot: unpublished book changes; not at an event boundary");
        const InstrumentRules& r = i.book->rules();
        messages.push_back(Definition{i.instrument, segment_, r.tick, r.lot_step, r.min_price, r.max_price, i.symbol});
        messages.push_back(Status{i.instrument, rpt_seq_[k], TradingState::Open});
        // Snapshot deltas carry the instrument's current rpt_seq: the next incremental is rpt_seq+1.
        for (const auto& l : i.book->levels())
            messages.push_back(BookDelta{i.instrument, rpt_seq_[k], l.side, l.price, l.qty, l.orders});
    }
    return packetize(channel_, std::move(messages), now, nullptr, nullptr);
}

}  // namespace marketlab
