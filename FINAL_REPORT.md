# AtlasRoute: Final Project Report

IE 421, Fall 2026, Group 18

Nate Levkov, Richard Zou, Miguel Gil, Aryan Singh

## 1. Introduction and System Overview

AtlasRoute is an automated futures execution engine. It turns high-level trading instructions, such as buying 10 lots of crude oil over eight seconds or building 127 units of S&P 500 exposure, into concrete order-routing decisions. The main idea is that the best quote displayed for a contract is not always the cheapest path to a position. AtlasRoute looks for lower-cost alternatives, either by building multi-leg implied routes through exchange spreads or by combining contracts of different sizes.

Testing execution logic requires a realistic network boundary and matching behavior, so we also built a standalone simulated exchange, `atlas-marketlab`. It runs as a separate process that publishes synthetic market data over UDP in CME's MDP 3.0 wire format and accepts orders over TCP. No real money is involved, and the engine interacts with the exchange only over the network.

The complete system runs across three machines: one for the execution engine and dashboard, one for the simulated exchange, and one dedicated to packet capture. All 18 end-to-end test scenarios (1,002 individual checks) pass on a single machine, on three local servers, and on Google Cloud.

| Team member | Primary responsibilities |
|---|---|
| Nate Levkov | Engineering specification, execution engine, integration, elevator pitch |
| Richard Zou | Simulated exchange (`atlas-marketlab`) |
| Miguel Gil | API adapter, live dashboard, analytics |
| Aryan Singh | Deployment, integration, packet capture, Google Cloud automation, slides and demo |

![How the engine, exchange and recorder connect](docs/images/architecture.svg)

## 2. Implied Liquidity Routing

To show how the engine finds hidden liquidity, our crude oil scenario offers one front-month contract at $70.40 while three related instruments rest on the book:

| Instrument | Position structure | Offer |
|---|---|---|
| Ratio spread | Buy 2 Month 1, sell 1 Month 2 | $70.10 |
| Calendar spread | Buy 1 Month 2, sell 1 Month 3 | $0.20 |
| Third-month outright | Buy 1 Month 3 | $69.70 |

Buying all three together cancels out the Month 2 and Month 3 exposure, leaving two Month 1 contracts for $140.00 total, or $70.00 per lot. The exchange can match an order at that price, but it only publishes first-level implied prices in its public feed, so the $70.00 price is never advertised. AtlasRoute reconstructs the route directly from the live order books and submits a single order for two lots at $70.00.

In the live demonstration, we submit two crude buy orders separated by a trade that uses up the remaining calendar spreads:

| Demo step | Resulting fill |
|---|---|
| Buy 2 crude | 2 lots at $70.00 through the implied spread route |
| Buy the 3 remaining calendar spreads | 3 spreads at $0.20 |
| Buy 1 more crude | 1 lot at $70.40 directly on the outright book |

Once the calendar spreads are gone, the implied route no longer exists, and the engine falls back to the outright book on its own using only the public market data feed.

## 3. Multi-Contract Exposure Planning

S&P 500 futures trade in multiple contract sizes. To compare combinations evenly, AtlasRoute tracks exposure in units where one ES contract equals 100 units, MES equals 10, and NES equals 1. Given a target exposure, the planner searches the feasible contract combinations in the current books and ranks them by total cost, defined as the price difference from a fixed reference price plus fees. The shared reference matters because measuring each contract against its own quote would make the price part cancel out.

In the live demonstration, we submitted the same order to buy 127 units three times. Between the first and second orders, we bought two MES contracts so that only one MES lot was left at the best offer:

| Order | Execution mix | Computed cost |
|---|---|---|
| First order | 1 ES + 2 MES + 7 NES | $26.75 |
| Second order | 1 ES + 1 MES + 17 NES | $37.00 |
| Third order | Rejected (nothing bought) | None |

With less MES available, the planner moved to the second-best mix it had already evaluated during the first order. By the third order, the account held $959,000 in exposure against a $1,000,000 limit. Filling the order would have raised exposure to $1,403,500, so the engine rejected it.

Both demonstrations ran live on our three local servers, and every filled order took between 2 ms and 30 ms from submission to its last fill.

## 4. Execution Engine Architecture

The execution engine, `atlas-engine`, is written in C++20. Every instruction passes through the same five stages:

1. **Scheduling:** A release schedule determines how much quantity to send in each time slice. The engine supports immediate release, TWAP, and VWAP with a fixed volume profile. For a 10-lot order over eight seconds, TWAP releases 2, 3, 2, and 3 lots, while VWAP releases 1, 2, 4, and 3 lots.
2. **Planning:** The planner inspects the reconstructed order books and selects the lowest-cost combination of contracts and implied routes.
3. **Risk checks:** Before any order is sent, the ledger checks available cash, margin, fees, and exposure limits, and reserves the required funds. All amounts use exact integer arithmetic to avoid floating-point rounding errors.
4. **Order routing:** The gateway sends orders over TCP, and positions are updated as fills arrive.
5. **Liquidity confirmation:** The engine waits for the trade to appear on the public market data feed before counting on that liquidity again.

The engine follows strict startup and fault-handling rules. Trading does not begin until all market data feeds, order sessions, and log writers report healthy status. If a market data channel has a gap that can't be repaired, the engine stops trading that market while the others continue. If a fill arrives that the engine can't account for, it locks the account and rejects all further orders.

Every input is recorded to a journal. Replaying a journal through the engine must reproduce the same routing decisions and final account state, which held true for every run reported here.

## 5. Simulated Exchange

`atlas-marketlab` keeps an order book for each instrument and matches orders first in, first out, with support for pro-rata and other allocation rules where a contract calls for them. Its matching engine supports implied execution across spreads, butterflies, ratios, and strips of up to 26 legs. To check correctness independently of the C++ implementation, we wrote two standalone Python programs that verify the matching and allocation logic.

Market data is encoded using official CME MDP 3.0 message templates. Every market data packet is sent twice, on feeds A and B, so the receiver can recover when one copy is lost. A separate Python decoder rebuilds the order books directly from the packets and compares them against what the exchange published.

To exercise the engine's failure handling, test scenarios can tell the exchange to drop packets, delay messages, skip order confirmations, or deliver late fills. The exchange also includes a seeded background order generator to simulate market activity. Like the engine, exchange runs can be replayed, and the output has to match byte for byte.

## 6. Deployment and Packet Capture

We started with a Docker setup on a single machine, moved to three local servers, and then automated the deployment on Google Cloud. One script, `deploy/gcp/gcp.sh`, manages the entire cloud run: creating the network and virtual machines, building the code, running all 18 scenarios, verifying the results against the reference, and deleting all cloud resources afterward.

| Server | Size | Role |
|---|---|---|
| `atlas-exec` | 4 vCPU | Execution engine and live dashboard |
| `atlas-market` | 2 vCPU | Simulated exchange |
| `atlas-collector` | 2 vCPU | Packet capture and verification |

Traffic between the engine and the exchange is mirrored to `atlas-collector`. After each run, a verification script reads the captured packets directly, without using the engine's logs. It checks channel sequence numbers to confirm that every expected packet arrived on feed A or feed B, and counts drops, duplicates, and out-of-order packets.

On Google Cloud, we used classic Packet Mirroring rather than Network Security Integration (NSI), and sized the servers at 4/2/2 vCPUs to fit our account's 8 vCPU limit. On our local servers, traffic is mirrored using GENEVE encapsulation as defined in our specification.

During cloud testing, the collector reported out-of-order packets on the busiest market data channel. To find out whether the engine was also seeing this, we reran a scenario while capturing packets on both `atlas-exec` and `atlas-collector`. The collector recorded 15 out-of-order packets out of 458, while `atlas-exec` recorded zero, so the reordering happened on the mirrored copies and not on the live feed.

## 7. Dashboard and Analytics

The dashboard consists of a Python backend and a single web page that can display live runs or saved ones. It shows order books, orders, fills, positions, cash, fees, and the contract mixes the planner compared, along with feed gaps, locked accounts, and packet capture results.

Because the engine and exchange run on machines with different clocks, all latency numbers on the dashboard come only from timestamps on the engine's own clock.

After a run, an analytics pipeline converts the exported data into Parquet files, queries them with DuckDB, and generates an HTML report.

## 8. Results

We ran the full set of 18 scenarios in all three environments and compared every run against the single-machine reference:

| Environment | Scenarios passed | Checks passed | Replays verified | Packets dropped by the capture |
|---|---|---|---|---|
| Single machine (reference) | 18/18 | 1,002/1,002 | 18/18 | Not captured |
| Three local servers | 18/18 | 1,002/1,002 | 18/18 | 0 |
| Google Cloud (run 1) | 18/18 | 1,002/1,002 | 18/18 | 0 |
| Google Cloud (run 2) | 18/18 | 1,002/1,002 | 18/18 | 0 |

Across all 18 scenarios, the orders, fills, fees, and ending balances in both Google Cloud runs matched the single-machine reference exactly. Market data packet counts per channel were also identical across the local servers and both cloud runs. The only market data packet missing from both feeds was one that a scenario drops on purpose.

| Scenario group | What it tests |
|---|---|
| Basic trades (2) | Order submission, fills, positions, and cash |
| Two markets (2) | Crude oil and S&P 500 sessions running together |
| Contract sizes (1) | The 127-unit order |
| Implied routes (2) | The crude route, plus a control where the exchange can't match that route and only the $70.40 lot fills |
| TWAP and VWAP (4) | Release timing and slice sizes |
| Refusals (1) | Orders sent before the engine is ready, outside the price limit, or on a halted market |
| Missing confirmations (2) | The engine holds its state and doesn't assume an outcome |
| Late fills (2) | Unexpected fills are detected and the account locks |
| Feed gaps (2) | One market stops while the other keeps receiving data |

## 9. Lessons Learned

- **Integrate components early.** The exchange and the engine each passed their own tests, but the first integrated trade failed because the engine rejected every public trade message. The exchange numbers trades and book updates in one shared sequence, while the engine's receiver was only counting book updates. Neither side's tests could have caught that mismatch alone.
- **Treat intermittent test failures as real bugs.** One feed-gap scenario failed in roughly 25% of runs. Two threads were competing for the lock on a shared pool of packet memory, and when the engine lost, it silently discarded the packet. In a stress test, this lost 57 out of 3,979 packets. We fixed the cause and changed the receiver so any unreadable packet is reported.
- **Validate the monitoring tools too.** Wrapping a full-size packet in GENEVE makes it too large to send in one piece, so it gets split into fragments, and our first capture filter kept only the first one. Later, on Google Cloud, mirrored packets arrived out of order at the collector even though they had reached the engine in order. In both cases the trading system was fine and the capture setup was the problem.
- **Test clean builds from scratch.** Adding the engine broke the Docker build because its folder was missing from the list of files the build copies in. Our regular builds kept working, so we only caught it when we ran the demo build from scratch.

## 10. Limitations

- The system has only traded against `atlas-marketlab` and has never connected to a real exchange.
- The engine can't resume after it stops; each run starts a fresh session.
- VWAP uses a fixed volume profile and does not adapt to the market during the day.
- The engine currently takes text commands; the API adapter is not connected to it yet.
- Fractional ETF shares, options, and multi-currency accounts are in the specification but not in the engine demo.
- We prioritized correct results and have not tuned the engine for low latency.

## 11. Running the Project

The Google Cloud workflow requires a project with billing enabled:

```sh
deploy/gcp/gcp.sh preflight      # check account, quota and files
deploy/gcp/gcp.sh up             # network, firewall, three servers
deploy/gcp/gcp.sh mirror-up      # packet mirroring
deploy/gcp/gcp.sh mirror-check   # confirm traffic reaches the collector
deploy/gcp/gcp.sh lab            # build and deploy
deploy/gcp/gcp.sh dashboard      # optional, http://localhost:8090
deploy/gcp/gcp.sh run            # all 18 scenarios
deploy/gcp/gcp.sh verify         # compare with the reference results
deploy/gcp/gcp.sh down           # delete all cloud resources
```

Single-machine instructions are in `docs/demo/RUNBOOK.md`, and the three-server setup is in `deploy/lab/README.md`.

| Directory | Contents |
|---|---|
| `engine/`, `execution/`, `planner/`, `implied/`, `market_data/` | Execution engine |
| `marketlab/` | Simulated exchange |
| `core/`, `contracts/`, `protocol/` | Types and message formats both sides share |
| `dashboard/`, `analysis/` | Dashboard and analytics pipeline |
| `deploy/` | Docker, packet capture, local server and Google Cloud scripts |
| `scenarios/`, `evidence/` | Test scenarios and saved results |
| `docs/` | Specification and design documents |

## 12. Individual Contributions

**Nate Levkov: Specification, Execution Engine, and Integration**

- Wrote the engineering specification and defined how the system splits into components.
- Built `atlas-engine`, including the market data receiver, implied pricing, exposure planner, ledger, and order gateway.
- Wrote the 18 test scenarios and their checks.
- Managed integration merges and reran the scenarios as components came together.
- Recorded the 45-second elevator pitch.

**Richard Zou: Simulated Exchange**

- Built `atlas-marketlab`, including direct and implied matching, allocation rules, order gateways, account limits, CME MDP 3.0 encoding, and record/replay.
- Built the independent Python checkers for matching and allocation.
- Added the missing-confirmation and late-fill faults used by the test scenarios.
- Added rates futures, options, an FX triangle, and a fractional-share broker on the exchange side for future engine integration.

**Miguel Gil: API Adapter, Dashboard, and Analytics**

- Built the API adapter, live dashboard, and analytics pipeline.
- Connected the dashboard to the engine's live output, including planner choices and locked-account states.
- Added packet capture results to the dashboard and tested it on runs from the local servers.

**Aryan Singh: Deployment, Integration, Packet Capture, and Demo**

- Built the Docker setup, the three-server local deployment with GENEVE mirroring, and the Google Cloud automation script.
- Helped with integration across machines, debugging problems between the engine, exchange, and dashboard.
- Built the packet capture checker that confirms market data delivery independently of the engine's logs.
- Ran all 18 scenarios on the local servers and on Google Cloud, and traced the out-of-order packets to the mirrored copies.
- Made the slides and recorded the five-minute demo video.

Each team member owned their part of the code and worked on separate Git branches, and we tested everything together before the final merge into main. We also used AI coding assistants, mainly Claude Code, during development.

## 13. Team Information

| Name | Background | Contact |
|---|---|---|
| Nate Levkov | Computer Science and Economics, junior. Interested in finance, technology, and economics. | [GitHub](https://github.com/nlevkov2) |
| Richard Zou | Industrial Engineering, senior. Interested in fintech. | [GitHub](https://github.com/Richard-Zouzzz) |
| Miguel Gil | Industrial and Enterprise Systems Engineering, senior. Home university: UPV in Valencia, Spain (Industrial Organization Engineering). | [GitHub](https://github.com/miguelg9) |
| Aryan Singh | Computer Science and Mathematics, class of 2028. Interested in systems engineering and high-frequency trading. | [aryansingh.cc](https://aryansingh.cc) |
