// Integrated-tree binding of the core-owned GatewayPort onto the gateway adapter.
//
// Purpose and responsibilities
//   Implement `atlas::execution::GatewayPort` (core-oms execution/include/atlas/execution/
//   gateway_port.hpp) by converting the core's records field by field into the
//   gateway's mirror records and delegating to `core_port::CorePortAdapter`; convert the
//   adapter's translated inputs back into the core's `CoreInputBody` alternatives; and
//   name the reactor-side permit claimant over the core's `PermitTable`.
//
// Build status
//   Header-only. It is built and exercised by the `order-gateway-core-integration` suite,
//   which links the real core runtime (from ATLAS_CORE_OMS_SOURCE_DIR before the merge,
//   or the in-tree atlas::core_runtime after it) with the real Client and adapter. Any
//   field rename in the core records is a compile error here, not a silent mismatch.
//
// Field fidelity
//   Every field the core consumes is carried: the complete report frame, its hash and
//   coverage proof (GatewayInputV1.previous_report_seq); the outcome revision and
//   provisional flag (TransportObserved); every fence disposition; readiness facts.
//
// Ownership
//   The core owns the permit table, publication, revocation and retirement; this file
//   only forwards. Core thread for the port methods; `CorePermitClaimer::claim` runs on
//   the reactor thread exactly as `ActivationPermits` requires.
#pragma once
#include <atlas/execution/gateway_port.hpp>
#include <atlas/order_gateway/activation_permits.hpp>
#include <atlas/order_gateway/core_port.hpp>

namespace atlas::order_gateway::integration {

// Reactor-side claim over the core's fixed permit table.
using CorePermitClaimer = PermitTableClaimer<execution::PermitTable>;

// GatewayPort implementation over the adapter (core thread).
class CoreGatewayPort final : public execution::GatewayPort {
public:
  explicit CoreGatewayPort(core_port::CorePortAdapter &adapter) noexcept : adapter_(adapter) {}

  // Convert one committed activation (with its published permit) and hand it over.
  execution::OutboxResult try_activate(const execution::ActivationEnvelopeV1 &a) override {
    core_port::Activation m;
    m.activation = a.activation.bytes();
    m.parent = a.child.child.parent;
    m.child = a.child.child.id;
    m.token = a.child.token;
    m.token_digest = a.token_digest;
    m.not_after_ns = a.not_after_ns;
    m.session = a.session;
    m.endpoint = a.endpoint;
    m.request = a.request.bytes();
    m.order = a.order;
    m.permit_slot = a.permit_slot;
    m.permit_generation = a.permit_generation;
    return static_cast<execution::OutboxResult>(adapter_.try_activate(m));
  }

  // Convert one safety control.
  execution::OutboxResult try_control(const execution::ControlIntent &c) override {
    core_port::Control m;
    m.kind = static_cast<core_port::PortControlKind>(c.kind);
    m.request = c.request.bytes();
    m.session = c.session;
    if (c.child)
      m.child = c.child->bytes();
    m.first_report = c.first_report;
    m.last_report = c.last_report;
    return static_cast<execution::OutboxResult>(adapter_.try_control(m));
  }

  // Convert one scoped fence request (the core already revoked the affected permits).
  execution::OutboxResult request_fence(const execution::FenceRequestV1 &f) override {
    core_port::Fence m;
    m.run = f.run;
    m.boot = f.boot;
    m.generation = f.generation;
    m.scope = static_cast<core_port::PortFenceScope>(f.scope);
    m.parent = f.parent;
    m.session = f.session;
    for (const auto &aid : f.affected)
      m.affected.push_back(aid.bytes());
    m.reason = f.reason;
    m.deadline_ns = f.deadline_ns;
    return static_cast<execution::OutboxResult>(adapter_.request_fence(m));
  }

private:
  core_port::CorePortAdapter &adapter_;
};

// Activation identity from adapter bytes (the adapter only emits keys it was given).
inline execution::ActivationId activation_id(const core_port::ActivationKey &key) {
  auto parsed = execution::ActivationId::parse(id_hex(key));
  return parsed ? parsed.value() : execution::ActivationId{};
}

// Convert one translated input into the core's input body; FenceIncomplete is
// diagnostic only and has no core input (the core's fence timer is authoritative).
inline std::optional<execution::CoreInputBody> to_core(const core_port::CoreInput &input) {
  using R = std::optional<execution::CoreInputBody>;
  return std::visit(
      [](const auto &v) -> R {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, core_port::GatewayInput>) {
          return execution::GatewayInputV1{v.session, v.incarnation, v.report_seq,
                                           v.frame,   v.frame_hash,  v.previous_report_seq};
        } else if constexpr (std::is_same_v<T, core_port::TransportObserved>) {
          return execution::TransportObserved{activation_id(v.activation), v.attempt, v.outcome,
                                              v.outcome_revision, v.provisional};
        } else if constexpr (std::is_same_v<T, core_port::FenceAck>) {
          execution::FenceAckV1 ack;
          ack.base = v.base;
          ack.scope = static_cast<execution::FenceScope>(v.scope);
          for (const auto &d : v.dispositions)
            ack.dispositions.push_back({activation_id(d.activation),
                                        static_cast<execution::SendDisposition>(d.disposition)});
          return ack;
        } else if constexpr (std::is_same_v<T, core_port::SessionFact>) {
          return execution::SessionFactV1{v.session, v.incarnation,
                                          static_cast<execution::SessionFactKind>(v.kind),
                                          v.latest_report_seq};
        } else {
          return std::nullopt;
        }
      },
      input);
}

// The mirror enums must keep the core's numeric values.
static_assert(static_cast<int>(execution::OutboxResult::stale) ==
              static_cast<int>(core_port::PortResult::stale));
static_assert(static_cast<int>(execution::ControlKind::account_recovery) ==
              static_cast<int>(core_port::PortControlKind::account_recovery));
static_assert(static_cast<int>(execution::ControlKind::resume) ==
              static_cast<int>(core_port::PortControlKind::resume));
static_assert(static_cast<int>(execution::FenceScope::account) ==
              static_cast<int>(core_port::PortFenceScope::account));
static_assert(static_cast<int>(execution::SendDisposition::unknown) ==
              static_cast<int>(core_port::PortDisposition::unknown));
static_assert(static_cast<int>(execution::SessionFactKind::reset) ==
              static_cast<int>(core_port::PortSessionFactKind::reset));

} // namespace atlas::order_gateway::integration
