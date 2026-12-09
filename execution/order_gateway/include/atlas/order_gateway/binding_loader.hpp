// Loader for the companion order-gateway binding file (`atlas-order-gateway-client/1`).
//
// Purpose and responsibilities (spec §5.2)
//   Parse the closed JSON binding that accompanies the shared contract bundle into the
//   typed `BindingInput` consumed by `admit`, plus the run/configuration/catalog
//   identities and registry identities it was written for. `admit_loaded` cross-checks
//   those identities against the loaded bundle before ordinary admission, so a binding
//   written for another run or configuration can never be admitted.
//
// Encoding rules enforced here (no hidden defaults, one effective value per setting)
//   * Closed objects: unknown fields, missing fields and duplicate keys are errors.
//   * IDs are 32 lowercase hex characters; hashes are 64 lowercase hex characters.
//   * U64 counters, byte sizes and nanoseconds are canonical decimal strings
//     (no sign, no leading zero, within 2^64-1); small bounded counts and endpoint /
//     segment numbers are JSON integers.
//   * Credentials never appear: segments carry a secret *reference* only.
//   Every error carries a JSON-pointer path; parsing collects all of them.
//
// Schema status
//   The companion schema is proposed in
//   execution/order_gateway/schema/order-gateway-binding-v1.schema.json. Promoting it to
//   contracts/ and registering it with the shared schema registry is a shared-contract
//   review item; until then this loader is the enforcing implementation.
//
// Threads: cold supervisor/configuration thread only. JSON stays private to the .cpp.
#pragma once
#include <atlas/order_gateway/config.hpp>
#include <filesystem>

namespace atlas::order_gateway {

// A parsed binding with the identities it names.
struct LoadedBinding {
  BindingInput input;
  RunId run;
  ContentHash config_hash{}, catalog_hash{};
  wire::Id account_id{};         // the futures account the binding was written for
  std::uint32_t producer_id = 0; // trace/journal producer registry identity
  std::uint32_t rx_pool_id = 0;  // must equal the compiled RX pool registry identity
  ContentHash file_hash{};       // SHA-256 of the exact bytes parsed
};

// Parse binding bytes; every structural/encoding error is reported.
Result<LoadedBinding, std::vector<AdmissionError>> parse_binding(std::string_view bytes);
// Read and parse a binding file (bounded to 1 MiB).
Result<LoadedBinding, std::vector<AdmissionError>> load_binding(const std::filesystem::path &path);
// Cross-check the binding's run/configuration/catalog/pool identities against `bundle`,
// then admit. Identity mismatches are reported together with admission errors.
Result<ClientSettings, std::vector<AdmissionError>>
admit_loaded(const SharedContractBundle &bundle, const LoadedBinding &binding,
             const CredentialResolver &credentials);

} // namespace atlas::order_gateway
