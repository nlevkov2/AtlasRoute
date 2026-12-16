// Reactor-side claim of the core's per-activation dispatch permits.
//
// Purpose and responsibilities
//   The core (core-oms gateway_port.hpp) publishes one atomic permit per committed
//   activation {ENABLED, CLAIMED, REVOKED, RETIRED} and revokes permits inside fences.
//   The reactor must claim the permit immediately before the first byte of that child's
//   new-order frame; claim and revoke are single compare-exchanges on one word, so a
//   failed claim never becomes a send and a successful claim is always reported by the
//   following fence acknowledgement. This header is the transport's view of that table:
//   a narrow claim interface, plus a header-only adapter over any table with the core's
//   `claim(Permit{slot, generation}, digest)` shape. It does not include the core header,
//   so the gateway library builds without the core runtime and the core keeps ownership
//   of publication, revocation and retirement.
//
// Relation to DispatchGate
//   DispatchGate is the gateway's coarse session/parent/run view; the permit is the
//   core's exact child-level permission. When a descriptor carries a permit the reactor
//   requires BOTH: the gate first (it may refuse cheaply), the permit last, so a claimed
//   permit is always followed by an initiated write or an exact zero-byte outcome.
//
// Threads
//   `claim` is called only on the reactor (host) thread. Implementations must be
//   nonblocking and noexcept.
#pragma once
#include <array>
#include <atlas/core/identity.hpp>
#include <cstdint>

namespace atlas::order_gateway {

// Reference to one core-published permit generation and the digest it was published for.
struct ActivationPermitRef {
  std::uint32_t slot = 0;
  std::uint64_t generation = 0;
  std::array<std::uint8_t, 32> digest{};
};

// Narrow claim interface over the core's permit table.
class ActivationPermits {
public:
  virtual ~ActivationPermits() = default;
  // Atomically move ENABLED→CLAIMED for exactly this generation and digest; false when
  // revoked, retired, stale or the digest differs (no send may begin).
  virtual bool claim(const ActivationPermitRef &permit) noexcept = 0;
};

// Adapter over a table with the core's interface: `Table::Permit{slot, generation}` and
// `bool claim(Permit, const ContentHash &) noexcept`. The table outlives the adapter.
template <class Table> class PermitTableClaimer final : public ActivationPermits {
public:
  explicit PermitTableClaimer(Table &table) noexcept : table_(table) {}
  // Forward one claim to the core table's single compare-exchange.
  bool claim(const ActivationPermitRef &permit) noexcept override {
    ContentHash digest;
    digest.bytes = permit.digest;
    return table_.claim(typename Table::Permit{permit.slot, permit.generation}, digest);
  }

private:
  Table &table_;
};

} // namespace atlas::order_gateway
