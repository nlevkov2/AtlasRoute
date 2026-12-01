# Task 1A stable failures

Pure arithmetic returns `Result<T, NumericError>` and is `noexcept`. `PARSE`, `PRECISION`, `DOMAIN`, `UNIT_MISMATCH`, `DIVIDE_BY_ZERO`, `OVERFLOW`, `INEXACT` and `CAPACITY` distinguish grammar, storage and unit failures. Formatting allocates an owned string and still returns explicit precision errors. No saturation, wraparound, automatic currency conversion or floating-point fallback is allowed.

Cold configuration returns `ValidationError {code,path,detail}`. The path is a JSON pointer for structural/numeric fields, or a documented semantic registry path when validation spans several fields. Details explain the problem but are not stable machine identifiers. CLI failures write `CODE:PATH:DETAIL` to stderr, return nonzero and emit no partially normalized records.

| Codes | Meaning |
|---|---|
| `INVALID_JSON`, `INVALID_UNICODE`, `DUPLICATE_KEY`, `NESTING_LIMIT` | Strict parser refused input |
| `SCHEMA_TYPE`, `SCHEMA_ENUM`, `SCHEMA_PATTERN`, `SCHEMA_BOUND`, `SCHEMA_VARIANT`, `SCHEMA_CONDITION`, `MISSING_FIELD`, `UNKNOWN_FIELD` | Closed schema violation |
| `SCHEMA_IDENTITY`, `SCHEMA_REFERENCE` | Unsupported validator identity/reference |
| `FILE_IO`, `FILE_CHANGED`, `FILE_SIZE_LIMIT`, `PATH_ESCAPE`, `MISSING_ARTIFACT` | Bounded bundle acquisition failed |
| `HASH_MISMATCH`, `BUNDLE_ROOT`, `DUPLICATE_ARTIFACT` | Immutable identity/integrity failure |
| `INVALID_ID`, `INVALID_EPOCH`, `DUPLICATE_ID`, `DUPLICATE_ALIAS`, `DUPLICATE_SOURCE`, `UNKNOWN_REFERENCE` | Identity/registry violation |
| `IDENTITY_METADATA`, `CAPABILITY_METADATA`, `EVIDENCE_METADATA` | Incomplete provenance/capability identity |
| `CURRENCY`, `QUANTITY_DOMAIN`, `ECONOMICS`, `LIFECYCLE`, `CALENDAR`, `OPTION_DEFINITION`, `ANCHOR` | Invalid economics/lifecycle context |
| `TICK_DOMAIN`, `ROUNDING_POLICY`, `PRICE_GUARD`, `POLICY_PARAMETERS`, `POLICY_DIVISOR`, `ALLOCATION_POLICY`, `MATCHING_POLICY`, `FX_POLICY` | Invalid closed policy or financial convention |
| `LEG_RATIO`, `DEFINITION_CYCLE`, `CROSS_SEGMENT`, `EXPOSURE_BASIS`, `PROGRESS_MAPPING`, `RECIPE_PARAMETERS`, `RECIPE_TARGET`, `SUBSTITUTION`, `HOLDINGS`, `VOLUME_PROFILE` | Invalid static graph/units/progress |
| `PROFILE_BOUND`, `PROFILE_PARAMETERS`, `PROFILE_ELIGIBILITY`, `FINANCIAL_ADMISSION` | Unsafe declared profile or admission envelope |
| `BOUND_EXCEEDED`, `BOUND_RELATION`, `POOL_BUDGET`, `TRANSPORT_LIMIT` | Representational/admitted capacity refusal |
| `SEGMENT_MAPPING`, `CHANNEL_BINDING`, `ENDPOINT_COLLISION`, `ENDPOINT_PROTOCOL`, `PRNG_STREAM`, `PRODUCER_PREFIX`, `HOST_IDENTITY`, `SECRET_REFERENCE`, `ACCOUNT_BALANCE`, `ACCOUNT_POSITION`, `ACCOUNT_LIMIT` | Invalid immutable run boundaries |
| `CONTRACT_ONLY`, `OPERATIONAL_BINDINGS_UNAVAILABLE` | Contract metadata cannot claim trading readiness; actual 1B schema bindings remain required |

Search-budget exhaustion, runtime overload, synchronization and execution failure statuses belong to Task 1B and future reducers. They are never represented as a successful partial configuration or numeric overflow fallback.
