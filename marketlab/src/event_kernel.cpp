#include "marketlab/event_kernel.hpp"

#include <algorithm>
#include <utility>

namespace marketlab {
namespace {

// std heap functions build a max-heap; "later" sorts lower so the earliest event is on top.
bool later(const Event &a, const Event &b) {
  if (a.time != b.time)
    return a.time > b.time;
  return a.ordinal > b.ordinal;
}

} // namespace

EventKernel::EventKernel(RunId run_id, std::size_t capacity, bool keep_log)
    : run_id_(run_id), capacity_(capacity), keep_log_(keep_log) {
  heap_.reserve(capacity_);
}

Ordinal EventKernel::schedule(SimTime t, std::uint16_t type, std::uint32_t source,
                              std::uint64_t payload, std::vector<Ordinal> parents) {
  if (t < now_)
    throw KernelError("schedule: time precedes committed logical time");
  if (heap_.size() >= capacity_)
    throw KernelError("schedule: event heap capacity exceeded");
  const Ordinal ordinal = next_ordinal_++;
  heap_.push_back(Event{t, ordinal, type, source, std::move(parents), payload});
  std::push_heap(heap_.begin(), heap_.end(), later);
  live_.insert(ordinal);
  return ordinal;
}

Ordinal EventKernel::admit_external(SimTime observed, std::uint16_t type, std::uint32_t source,
                                    std::uint64_t payload, std::vector<Ordinal> parents) {
  return schedule(std::max(observed, now_), type, source, payload, std::move(parents));
}

bool EventKernel::cancel(Ordinal ordinal) { return live_.erase(ordinal) > 0; }

void EventKernel::compact() {
  std::erase_if(heap_, [this](const Event &e) { return !live_.contains(e.ordinal); });
  std::make_heap(heap_.begin(), heap_.end(), later);
}

bool EventKernel::drop_cancelled_top() {
  while (!heap_.empty() && !live_.contains(heap_.front().ordinal)) {
    std::pop_heap(heap_.begin(), heap_.end(), later);
    heap_.pop_back();
  }
  return !heap_.empty();
}

std::optional<SimTime> EventKernel::next_time() {
  if (!drop_cancelled_top())
    return std::nullopt;
  return heap_.front().time;
}

bool EventKernel::step(const Handler &handler) {
  if (in_handler_)
    throw KernelError("step: re-entrant call from a handler");
  if (!drop_cancelled_top())
    return false;

  std::pop_heap(heap_.begin(), heap_.end(), later);
  Event event = std::move(heap_.back());
  heap_.pop_back();
  live_.erase(event.ordinal);
  now_ = event.time;
  if (keep_log_)
    log_.push_back(CommittedEvent{committed_, event});
  ++committed_;

  in_handler_ = true;
  try {
    handler(event, *this);
  } catch (...) {
    in_handler_ = false;
    throw;
  }
  in_handler_ = false;
  return true;
}

std::uint64_t EventKernel::run(const Handler &handler, SimTime until) {
  std::uint64_t committed = 0;
  while (drop_cancelled_top() && heap_.front().time <= until) {
    step(handler);
    ++committed;
  }
  return committed;
}

} // namespace marketlab
