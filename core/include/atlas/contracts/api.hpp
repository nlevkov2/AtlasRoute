// Pure external-request normalization, parent projection, strong configuration ETags
// and public cursor validation. Authenticated identity is supplied by the future API
// reactor; bearer tokens have no representation here. No idempotency store or server
// is implemented: normalized digests describe the semantics such a store must use.
#pragma once
#include <atlas/contracts/execution.hpp>
namespace atlas::contracts {
struct ApiContext {
  ClientId client;
  std::string scope, idempotency_key, client_request_id, operation_resource;
  std::optional<std::string> original_if_match;
  ClockStamp monotonic_origin;
  std::int64_t realtime_origin_ns{};
};
struct ParentCommandProjection {
  ParentSpec parent;
  CoreCommand command;
  std::string normalized_semantics;
};
// Validate schema and catalog names/units, normalize decimals and map schedule times
// once into the supplied run clock. The returned proposal cannot authorize a child.
Result<ParentCommandProjection, ValidationError>
project_parent_request(std::string_view json, const ApiContext &context,
                       const FoundationBundle &foundation);
// Serialize the fully typed core parent, including already-mapped clock stamps.
// This is distinct from the retry digest's original UTC semantic representation.
Result<std::string, ValidationError> serialize_parent_spec(const ParentSpec &parent);
// Hash only the canonical configuration representation. Report/fill state is not input.
std::string configuration_etag(std::string_view normalized_configuration);
// Serialize the run-qualified cursor; API sequences are unrelated to gateway reports.
std::string encode_cursor(const PublicCursor &cursor);
// Parse/validate a resume cursor against the current run and retained public history.
Result<PublicCursor, ValidationError>
decode_cursor(std::string_view text, const PublicCursor &latest, std::uint64_t first_retained);
} // namespace atlas::contracts
