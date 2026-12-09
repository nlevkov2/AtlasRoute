# Engine order gateway client

Engine-side LAB v1 order gateway client (spec: `docs/specs/order-gateway-client.md`).
It drives up to four segment sessions (endpoints 1–4) from the engine core. Endpoint 5
(broker) is excluded.

## Layout and ownership

| Piece | Thread | Owns |
|---|---|---|
| `config` (`admit`, `check_order_route`) | any (pure) | Admission of the shared bundle plus the binding, routing and the capability profile |
| `framing` (`FrameAssembler`, `WriteProgress`) | reactor | Exact framing and stream ranges; bytes-before-errors write cursors; outcome classification |
| `credits` (`TokenBucket`) | reactor | Integer pacing estimates (a resumed session starts at zero; the urgent reserve is kept) |
| `dispatch_gate` (`DispatchGate`) | core publishes, reactor claims | The atomic start claim against the current immutable authorization view |
| `session` (`SessionReducer`) | core | Ready validation, three report cursors, replay/snapshot recovery, integrity, core timers |
| `io` (`OrderGatewayIo`, reactor service) | host thread | Sockets, attempts, lanes, the RX pool, heartbeats, fences and staged retirement |
| `client` (`Client`) | core | The nonblocking facade: one total event order, readiness gating, resume authorization, RX payload ownership and deferred safety controls |
| `core_port` (`CorePortAdapter`) | core | Mirror of the core `GatewayPort` records: exact activation→child binding, permit claims, fence dispositions, session facts |
| `binding_loader` (`parse_binding`, `admit_loaded`) | cold (pure) | The closed companion binding file and its run/config/catalog/pool identity cross-check |
| `journal` (`JournalRecorder`) | core | Bounded, owned journal records of received bytes, transport facts and core decisions (proposed schema) |
| `integration/core_gateway_port.hpp` | core | Header-only binding of `core_port` to the core runtime's `execution::GatewayPort` / `PermitTable`. Built by the boundary suite. |
| `engine_io/` (`EngineIoHost`) | host thread | One shared `io_context` thread with bounded turns and staged QUIESCE→CLOSE→RETIRE stop |

Only the reactor touches sockets and connection state. The client never mutates OMS,
ledger or risk. Every `ClientEvent` is a transport or session fact, or an original
report, that the core's reducers apply.

## Semantics implemented

- **Sessions and handshake**
  - Asynchronous connect, read and write with absolute, non-extending deadlines: connect, handshake, incomplete frame, frame write, liveness, read stall and fence.
  - Connect uses requested/header epoch 0 for a new session and the established epoch on resume, with the same session and client IDs. Connect/Ready use sequence 0.
  - Ready validation covers run, endpoint, epoch, session, account, catalog epoch, capability hash, the exact heartbeat parameters and `0 < next_command_seq ≤ frontier+1`.
- **Sequencing**
  - Directional command sequencing starts at the server's `next_command_seq`.
  - A sequence is claimed at frame start, so controls overtake queued new orders without holes. Exhaustion fails the session; it never wraps.
- **Credits and heartbeats**
  - Credits are the lower of policy and Ready limits. A resumed estimate starts at zero. Recovery controls keep an 8-token urgent reserve.
  - Heartbeats bypass business credits: one echo per distinct heartbeat ID, plus an idle heartbeat.
- **Writes and buffers**
  - Serialized writes: one frame per connection at a time, never interleaved. Partial writes resume at the exact suffix.
  - Per-operation buffer lifetime: attempts are preallocated, and storage is reused only after every connect/read/write completion has run.
- **Transport outcomes**
  - Outcomes are revisioned. A close with a pending write gives a provisional `TRANSPORT_FAILED_UNKNOWN`; the callback then publishes the final zero/partial/full classification.
- **Segment state**
  - Independent segment state: per-session rings, buckets, duplicate cache and reconnect episode.
  - An attempt is either current or retiring, never a third.
- **Inbound reports**
  - Physical receipt per incarnation, with a direct-mapped digest cache for duplicate and conflict detection. Unverifiable duplicates are flagged.
  - The reducer keeps an interval-set coverage of original reports (sparse replay covers whole ranges), ordered exactly-once delivery, and core-applied coverage.
- **Recovery and resume**
  - Replay paging uses fresh request IDs and a frozen upper cut. An empty-replay Reject or a RecoveryRequired leads to an account snapshot, staged via `ChunkAssembly`.
  - The fixed 5 s recovery episode leads to BLOCKED. Reconnects never renew it.
  - New orders resume only after the core calls `authorize_resume`. The reactor also requires the resume directive for that exact incarnation.
  - A reconnect never resends queued intents; they become `unsent`.
- **Dispatch fences**
  - The core publishes the revoked view first, then raises the latch.
  - The reactor removes affected unstarted children and closes a connection mid-way through an affected new frame. It waits for outstanding writes, then publishes cursors, per-attempt outcomes and the acknowledgement.
  - At the fixed deadline it closes and reports `FENCE_INCOMPLETE`, which never yields a valid `FenceAck`.
- **Reconnect**
  - Bounded: an immediate retry, then 100 ms and 200 ms backoff, 3 attempts. Integrity, identity, epoch and capability faults never retry blindly.
- **Shutdown**
  - Bounded: quiesce (queued new intents become unsent), close, then retire every operation, then `shutdown_ack`.
- **Lifecycle faults**
  - A full lifecycle lane latches a capacity-independent fault that blocks all new starts.
- **RX payload ownership** (`OwnedPool`, try-lock based)
  - The reactor records the generation the core owns per slot. `read_payload`/`release_payload` return `ok`, `contended` (record matches, lock lost) or `stale` (record mismatch: never retried).
  - The client keeps the handle until release succeeds, retries pending releases before each dequeue, and processes each payload exactly once. A stale handle latches `ownership_fault` and closes the view.
  - Reactor-side releases that lose the lock go to a bounded deferred ring retried every turn; occupancy is counted from acquisition to the real release, and retirement waits until the ring is empty.
- **Snapshot install**
  - Installation requires the complete `RecoveryCut` (session ID, epoch, applied-command, included-report, account revision) to match the staged candidate. A mismatch changes nothing and keeps the candidate.
  - A shared account (two sessions on one account) never requests or installs a scalar snapshot: it faults `SHARED_ACCOUNT_RECOVERY_UNAVAILABLE` and blocks, pending the account-wide recovery contract.
- **Safety-lane exhaustion**
  - `authorize_resume` checks, pushes, then commits: a dropped directive is reported as refused and changes no state.
  - Automatic recovery controls that do not fit are deferred FIFO (16 entries, 8 lane slots reserved for safety) and retried each dequeue. They expire at the recovery-episode bound into `BLOCKED_RECONCILIATION`, so readiness stays fail-closed.
- **Gateway/core boundary** (contract in the core's `execution/INTEGRATION.md` §2.7–2.8)
  - Reports reach the core as `GatewayInputV1` carrying the **complete** canonical original frame. That is the 44-byte header with the original wire sequence, followed by the exact body. For a direct report these are byte-for-byte the received frame; a replayed original gives the frame first emitted. The SHA-256 is computed over exactly those bytes.
  - Each report carries the reducer's coverage proof `previous_report_seq`. Heartbeats, replay wrappers and snapshot chunks are covered positions inside a proof: they are never forwarded or renumbered.
  - The core refuses to apply when coverage cannot be established. The gateway owns replay, so a core `replay` control is refused.
  - `TransportObserved` keeps `outcome_revision` and `provisional = !final`.
  - Readiness:
    - `reconciliation_complete` becomes the core's `SessionFactV1{ready}`.
    - The core answers with a `resume` control, which the adapter executes as `authorize_resume` (READY_NEW).
    - A reconnect clears readiness on both sides, and the new incarnation must earn a fresh resume.
- **Core dispatch integration** (`core_port`)
  - Each activation binds to exactly one child. Stale run/boot/generation, an expired activation, a child mismatch or a reused activation is refused.
  - The reactor claims the core permit last, after encoding and immediately before the sequence commit. A failed claim releases the gate and gives `unsent`.
  - Fence acknowledgements carry one disposition per affected activation: revoked-unclaimed, zero, partial, full or unknown. `FENCE_INCOMPLETE` is passed through and is never an ack.

## Tests

`ctest -L order_gateway`:

| Suite | What it covers |
|---|---|
| `framing` | Framing, stream ranges, bad lengths, write classification, buckets |
| `dispatch` | Scope checks, revocation, slot reuse, a two-thread claim race |
| `session` | Ready validation, ordering, replay, snapshot trigger, integrity, deadlines |
| `config` | Admission of the shared bundle and routing |
| `transport` | Real loopback sockets against the independent `scripted_peer` (POSIX sockets, no Asio, no marketlab) |
| `safety` | Pool contention/stale handles, ingress stall and pool back-pressure, kernel write stalls with exact outcomes, partial slices, fence deadline → `FENCE_INCOMPLETE`, two-session fairness, shutdown with outstanding writes and held handles, safety-lane exhaustion |
| `core_port` | Activation binding, permit claims, fence dispositions and stale rejection against a permit-table double. Readiness/resume translation, and the complete received frame plus coverage proof for reports. |
| `core-integration` (label `integration`) | The **real** core runtime and OMS reducers, driven by the real Client, adapter and `core_gateway_port.hpp`, over loopback to the scripted peer. Covers readiness, an ack and fill with a heartbeat between reports, a replayed original over a hole containing a heartbeat, provisional UNKNOWN then final ZERO_BYTES with duplicate/stale revisions, refusal when coverage is lost, and the reconnect resume. Finance is the core's `FakeFinance`. |
| `journal` | Journaled round trip with exact raw bytes and hashes, hash-only redaction, bounded drop-and-latch |

The `session` suite also covers each `RecoveryCut` field independently, successful install with successor delivery, and shared-account refusal. The `config` suite covers the binding file (closed, canonical, identity cross-check).

Transport and safety tests use ephemeral ports, never the shared manifest ports. All of them run against the scripted peer: **none of this is live-simulator coverage.**

Write-stall tests raise pacing because loopback in the pinned container queues about 557 KB before `EAGAIN`, whatever `SO_SNDBUF`/`SO_RCVBUF` say. Contention is injected through `IoFaultInjection`, a test-only counter set.

The boundary suite is built when the core runtime is available:
- after the branches merge, the in-tree `atlas::core_runtime` target;
- before the merge, `-DATLAS_CORE_OMS_SOURCE_DIR=<core-oms checkout>`, which compiles that checkout's `execution/src` read-only.

Without either, CMake prints that the suite is not built; it is never reported as passing.

In the provisional/zero test, the activation is real and is held unstarted by the gateway's real credit limit. The reactor's revision sequence is injected at the adapter input. A genuine kernel stall here needs about 557 KB queued, which is more than 4,000 core children; the reactor's own emission on real sockets is covered by the `safety` suite.

## Not yet implemented or verified

- **External registrations**
  - Binding schema: `schema/order-gateway-binding-v1.schema.json` is a proposal. Promoting it to `contracts/` and the shared schema registry needs shared-contract review. Until then `binding_loader.cpp` is what enforces it.
  - Journal: `GatewayJournalInput/1` has no registered file kind or stage in the shared journal/export dispatcher. Records carry a string schema identity, and `to_json_line` is diagnostic, not ATJR. No writer drains the recorder in production yet.
- **Core integration**
  - No production engine host exists yet. Today only the boundary suite instantiates `CoreGatewayPort` / `CorePermitClaimer` and pumps `ClientEvent`s into `CoreRuntime`, with `ack_applied` after each commit; the host must do the same.
  - Shared-account recovery needs the account-wide (v3 vector) recovery contract. Until then it stays blocked by design.
- **Untested paths**
  - No live simulator harness or run.
  - TSan cannot run in the emulated amd64 container: the runtime fails at startup. That is neither a pass nor a race finding.
