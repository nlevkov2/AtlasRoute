# Simulator scenarios

Scripted markets for `atlas-marketlab --scenario FILE`, format `marketlab-scenario/1`. They belong to the simulator, not to the frozen v1 contracts: `fault_script` and `workload` there admit no events. The engine never reads these files. The format is temporary: scenario events are to move into the shared contracts once those can express them.

Top-level keys: `schema_version`, `events`, and optionally `background`, `native_depth`, `matching`, `public_feeds`, `implied_tie_order`, `options`, `fx` and `description`. Unknown keys are refused. Integers are decimal strings.

| Event `type` | Other keys |
|---|---|
| `PLACE` | `ref` (unique order name), `instrument` (catalog alias), `side` `BUY`/`SELL`, `price` (decimal quote), `quantity`, `tif` `DAY`/`IOC`; optional `display` (largest visible slice) and `lmm` (market maker `1` or `2`) |
| `CANCEL` | `ref` of an earlier `PLACE`; cancelling an order that already filled does nothing |
| `STATE` | `instrument`, `state` `CLOSED`/`PREOPEN`/`OPEN`/`HALTED`/`EXPIRED` |
| `RFQ` | `instrument`: starts that option strategy's activation; fails the run while an option of its group is not `OPEN` |

`FAULT` events carry `fault` and exactly these keys:

| `fault` | Keys | Effect |
|---|---|---|
| `FEED` | `channel`, `path` `A`/`B`/`BOTH`, `loss_bp`, `delay_ns`, `jitter_ns` | Path settings until the next change |
| `DISCONNECT` | `endpoint` | Drops the connection |
| `OUTAGE` | `endpoint`, `duration_ns` | Drops it and refuses new ones |
| `REPORT_DELAY` | `endpoint`, `delay_ns` | Delays outgoing frames, in order; `0` ends it |
| `REPORT_DUPLICATE` | `endpoint`, `count` | Sends the next writes other than heartbeats twice |
| `REPORT_DROP` | `endpoint`, `count` | Loses the next writes other than heartbeats |
| `PARTIAL_WRITE` | `endpoint` | Sends half of the next write, then drops the connection |
| `FORWARDING_HOLD` | `endpoint`, `delay_ns` | Holds incoming frames before they apply |
| `STALE_HOLDINGS` | `stale` `TRUE`/`FALSE` | Freezes the fund record |
| `STALL` | `duration_ns` (at most 5 s) | Blocks the whole simulator |
| `FENCE_DROP` | `endpoint`, `count` | Never fences the next `count` children that trade and end: no PublicationFence is sent, replayed or shown in a status reply. `count` replaces the endpoint's remaining budget, so `0` cancels drops not yet spent |
| `LATE_GROUP` | `endpoint` | Repeats the endpoint's latest client execution under a new execution ID after its terminal report, raising cumulative quantity; posted to the account, never fenced. With nothing to repeat, the run fails |

Report faults never touch the gateway: its reports stay sequenced and replayable. `FENCE_DROP` and `LATE_GROUP` are the exception: they change what the gateway produces, so they apply in the exchange and a journal replay repeats them. Besides `marketlab-scenario/1`, both are admitted by the shared `atlas-scenario/2` format (`contracts/scenario-v2.schema.json`, proposed), which only a v3 (`atlas-contracts/3.0.0`) owning bundle may bind; the shared `atlas-scenario/1` contract does not admit them.

`public_feeds` sets the WebSocket and REST `profile` (`PRECISE` or `CONFLATED`), with optional `interval_ns`, `delay_ns` and `jitter_ns`.

`CORRECT` events take `endpoint` and correct its latest client execution: without `price` they bust it, with `price` (decimal quote) they replace it. Fees and order progress stay. With nothing to correct, the run fails.

`implied_tie_order` `REVERSED` flips the order of equally priced implied routes, to measure how much that choice matters.

Reopening an instrument with `STATE` `OPEN` trades resting orders that implied liquidity crossed meanwhile, at the implied price.

Every event has `time_ns`, counted from the market open. Equal times run in file order. Placing an order while its instrument is not `OPEN` fails the run.

On `LAB:OIL_FUND`, `PLACE` adds a broker quote (quantity in 0.001 shares) and `STATE` `CLOSED` ends the DAY session.

`background` turns the seeded background market on. It requires `seed` and accepts `shock_down_bp`, `shock_up_bp`, `add_bp`, `cancel_bp`, `marketable_bp`, `min_lots`, `max_lots`, `min_ticks`, `max_ticks`, `initial_levels`, `orders_per_level` and `add_latency_ms`. Without `background` only the script trades.

`fx` `TRUE` adds the FX spot and link books to the FX segment and converts between each pair's future, spot and link (`fx-triangle.json`). The FX segment runs only in such a scenario.

`options` `TRUE` adds the catalog's options and option strategies to their segment (`option-rfq.json`). Their implied routes match only while the strategy is active: an `RFQ` starts the profile's wait, then its window. A deadline takes effect with the first event at or after it.

`native_depth` is how deep the exchange composes implied routes: `0` direct only, `1` (default) or `2`. Published implied depth stays at depth 1.

`matching` maps catalog aliases to the matching algorithm to use instead of the assigned one, for example `{"LAB:CL:M01": "K"}`. The stages come from the catalog policy of that name. Published definitions still name the assigned policy, so use this only to exercise the exchange.

Record a run with `--journal FILE`. Check that it reproduces exactly with `--replay FILE --scenario SCENARIO`.

Shared v2 runs use the separately hash-bound `atlas-scenario/1` format. Legacy files retain this explicit compatibility path. Use [the migration guide](../../docs/contracts/catalog-contract-v2-migration.md) to produce a new scenario/manifest directory, preserve source provenance and resolve ambiguous policy letters explicitly.
