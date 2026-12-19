# AtlasRoute Final Report

IE 421, Fall 2026, Group 18

Nate Levkov, Richard Zou, Miguel Gil, Aryan Singh

## What we built

AtlasRoute is a futures execution engine. A strategy hands it an instruction like "buy 10 lots of crude over the next 8 seconds" or "get 127 units of S&P exposure," and the engine figures out which contracts to trade, at what price, and when. The main idea is that the price on the screen isn't always the best one you can get. The engine looks for cheaper ways to reach the same position, either by trading through spreads (implied liquidity) or by mixing different contract sizes.

Since we needed an exchange to test against, we built one ourselves. `atlas-marketlab` runs as a separate program that publishes market data over UDP in CME's MDP 3.0 format and takes orders over TCP. The market is synthetic with no real money involved, and the engine can only see the exchange over the network.

We run the system across three servers: one for the engine, one for the exchange, and one that records the packets moving between them. All 18 of our test scenarios pass (1,002 checks in total) whether we run them on a single machine, on three local servers, or on Google Cloud.

| Person | Area |
|---|---|
| Nate Levkov | Specification, execution engine, integration, slides |
| Richard Zou | Simulated exchange |
| Miguel Gil | API adapter, live dashboard, analytics |
| Aryan Singh | Deployment, packet capture, local server and Google Cloud runs |

![How the engine, exchange and recorder connect](architecture.svg)

## Finding a better price

In our crude demo, there is one first-month contract offered outright at $70.40. At the same time, three other instruments are available on the book:

| Instrument | What you get | Offer |
|---|---|---|
| Ratio spread | Buy 2 of month 1, sell 1 of month 2 | 70.10 |
| Calendar spread | Buy 1 of month 2, sell 1 of month 3 | 0.20 |
| Third month | Buy 1 of month 3 | 69.70 |

If you buy all three, months 2 and 3 cancel each other out, leaving 2 first-month contracts for 140.00 total, or $70.00 each. The exchange can match an order at that price, but it never advertises it in the market data because it only publishes the first level of implied prices. Our engine works that route out directly from the books it receives and sends one order for 2 lots at $70.00.

During our live demo, we buy crude twice and clear out the remaining calendar spreads in between:

| Step | Fill |
|---|---|
| Buy 2 crude | 2 at $70.00 through the spreads |
| Buy the 3 calendar spreads that are left | 3 at $0.20 |
| Buy 1 more crude | 1 at $70.40 directly |

Once the calendar spread is gone, that cheaper route disappears, and the engine switches on its own using only the market data.

## Picking the contracts

S&P 500 futures come in multiple sizes, so we track exposure in units where ES is 100, MES is 10, and NES is 1. When given a target, the planner searches through the combinations that are available and compares their cost, which we define as the distance from a fixed reference price plus fees. Using a fixed reference matters here, because measuring each contract against its own quote would make the price part cancel out.

In the same demo, we submitted one order (buy 127 units) three times. Between the first and second orders, we bought 2 MES so that only one was left at the best price.

| Order | Result | Cost |
|---|---|---|
| First | 1 ES + 2 MES + 7 NES | $26.75 |
| Second | 1 ES + 1 MES + 17 NES | $37.00 |
| Third | Refused, nothing bought | none |

That second mix had been the runner-up on the first order. By the third order, the account already held $959,000 of exposure against a $1,000,000 limit, so the engine refused it because the order would have taken exposure to $1,403,500.

Both demos ran live on our three local servers. Every order that filled took between 2 and 30 ms, from submitting it to its last fill.

## Inside the engine

We wrote `atlas-engine` in C++20, and every instruction goes through the same steps:

1. A schedule decides how much quantity to release right now. It can send everything at once, use TWAP, or use VWAP with a fixed volume profile. For 10 lots over 8 seconds, TWAP released 2, 3, 2, 3, while VWAP released 1, 2, 4, 3.
2. The planner looks at the current books and picks the contracts and routes to trade.
3. Before anything goes out, the ledger checks cash, margin, fees, and limits and reserves the money. All amounts are exact integers, never floating point.
4. The gateway sends the orders, and incoming fills update our positions.
5. The engine waits until the public market data also shows the trade before counting on that liquidity again.

The engine only starts trading once every feed, order session, and log writer is healthy. If a feed has a gap it can't repair, the engine stops trading that market while letting the others keep running. If it receives a fill it can't account for, it locks the account and refuses any new orders.

Every input is also written to a journal. Replaying that journal back through the engine has to produce the same decisions and the same final state, which held true for every run in this report.

## The simulated exchange

`atlas-marketlab` keeps an order book for each contract and matches orders first in, first out, while also supporting pro-rata and other allocation rules when a contract calls for them. It handles implied matching across spreads, butterflies, ratios, and strips of up to 26 legs, and we have two separate Python programs that check the matching and allocation logic.

For market data, the exchange uses CME's official message templates. Every packet goes out twice, on feeds A and B, so the engine can use the other copy if one gets lost. A separate Python decoder rebuilds every book straight from the packets and compares it against what the exchange published.

To test the engine's failure handling, a scenario can also tell the exchange to drop packets, delay messages, skip a confirmation, or send a fill late. The exchange can add background orders from a seeded generator as well. Its runs can be replayed too, and the output has to match byte for byte.

## Deployment and packet capture

We ran the system in Docker on one machine first, then moved to three local servers, and finally ran it on Google Cloud. One script, `deploy/gcp/gcp.sh`, handles the cloud run from start to finish: it creates the network and servers, builds the code, runs the scenarios, checks the results, and deletes everything when it is done.

| Server | Size | Job |
|---|---|---|
| `atlas-exec` | 4 vCPU | Engine and dashboard |
| `atlas-market` | 2 vCPU | Simulated exchange |
| `atlas-collector` | 2 vCPU | Packet capture |

The recorder receives mirrored copies of the engine's traffic. After each run, a script reads the capture and checks the sequence numbers on every channel to confirm that each packet arrived on feed A or B, while also counting drops, duplicates, and packets out of order. None of this relies on the engine's logs.

On Google Cloud we used classic Packet Mirroring instead of NSI, and smaller 4/2/2 vCPU servers because our account was limited to 8 vCPUs. Our local servers mirror the same traffic wrapped in GENEVE, which is what our specification called for.

On Google Cloud, the recorder saw some packets arrive out of order on the busiest channel. To check whether the engine was seeing that too, we reran a scenario and captured on both servers at the same time. The recorder had 15 of 458 packets out of order while the engine's server had 0, so the reordering happened on the mirrored copies, not on the engine's feed.

## Dashboard and analytics

The dashboard consists of a Python server and one web page. You can use it to follow a live run or open a saved one, and it displays the books, orders, fills, positions, cash, fees, and the mixes the planner compared, along with feed losses, locked accounts, and the capture check results.

Because the engine and the exchange run on machines with different clocks, the dashboard only measures latency between timestamps from the engine's own clock.

On the analytics side, the pipeline turns exported run data into Parquet, queries it with DuckDB, and writes out an HTML report.

## Results

| Where | Scenarios | Checks | Replays verified | Packets dropped by the capture |
|---|---|---|---|---|
| One machine (reference) | 18/18 | 1,002/1,002 | 18/18 | not captured |
| Three local servers | 18/18 | 1,002/1,002 | 18/18 | 0 |
| Google Cloud, first run | 18/18 | 1,002/1,002 | 18/18 | 0 |
| Google Cloud, second run | 18/18 | 1,002/1,002 | 18/18 | 0 |

Across all 18 scenarios, the orders, fills, fees, and final balances on Google Cloud matched the single-machine reference both times. The number of market data packets on each channel was also the same on the local servers and in both cloud runs. The only market data packet missing from both feeds was one that a scenario drops on purpose.

| Scenarios | What they test |
|---|---|
| Basic trades (2) | Order, fill, final position and cash |
| Two markets (2) | Crude and S&P sessions running together |
| Contract sizes (1) | The 127-unit order |
| Implied routes (2) | The crude route, plus a control where the exchange can't match it and only the $70.40 lot fills |
| TWAP and VWAP (4) | Release times and sizes |
| Refusals (1) | Orders sent too early, outside the price limit or on a halted market |
| Missing confirmations (2) | The engine holds and doesn't guess |
| Late fills (2) | The account locks |
| Feed gaps (2) | One market stops and the other keeps its data |

## Limits

- The system has never connected to a real exchange.
- If the engine stops, it can't resume; each run starts fresh.
- VWAP doesn't adapt to the market during the day.
- The engine takes text commands. Our API adapter isn't connected to it yet.
- Fractional ETF shares, options, and multiple currencies are in the specification, but they aren't included in the engine demo.
- We focused on correct results and haven't tuned the engine for low latency.

## Running it

```sh
# Google Cloud (needs a project with billing enabled)
deploy/gcp/gcp.sh preflight      # check account, quota and files
deploy/gcp/gcp.sh up             # network, firewall, three servers
deploy/gcp/gcp.sh mirror-up      # packet mirroring
deploy/gcp/gcp.sh mirror-check   # confirm the recorder sees the traffic
deploy/gcp/gcp.sh lab            # build and deploy
deploy/gcp/gcp.sh dashboard      # optional, http://localhost:8090
deploy/gcp/gcp.sh run            # all 18 scenarios
deploy/gcp/gcp.sh verify         # compare with the reference results
deploy/gcp/gcp.sh down           # delete everything
```

For other setups, `docs/demo/RUNBOOK.md` covers running on one machine, and `deploy/lab/README.md` covers running on three of your own servers.

| Folder | Contents |
|---|---|
| `engine/`, `execution/`, `planner/`, `implied/`, `market_data/` | The execution engine |
| `marketlab/` | The simulated exchange |
| `core/`, `contracts/`, `protocol/` | Types and message formats both sides share |
| `dashboard/`, `analysis/` | Dashboard and analytics |
| `deploy/` | Docker, packet capture, local server and Google Cloud deployment |
| `scenarios/`, `evidence/` | Test scenarios and saved results |
| `docs/` | Specification and design documents |

## Individual contributions

### Nate Levkov

Nate wrote the engineering specification and designed how the system splits into components. He built the execution engine, including the market data receiver, implied pricing, the planner, the ledger, and the order gateway, and he wrote the 18 scenarios along with their checks. He also merged everyone's work, rerunning the scenarios as each part came in, and put together the slides.

### Richard Zou

Richard built the simulated exchange, including direct and implied matching, allocation rules, order gateways, account limits, the CME market data encoding, and record/replay. He wrote the independent Python checkers for matching and allocation and added the missing-confirmation and late-fill faults used by the engine scenarios. His exchange also includes rates futures, options, an FX triangle, and a fractional-share broker, though the engine demo doesn't use them (future work).

### Miguel Gil

Miguel built the API adapter, the live dashboard, and the analytics pipeline. The dashboard reads the engine's real output, including the planner's choices and the locked-account states. He also connected the packet capture results to the dashboard and tested it on runs from the local servers.

### Aryan Singh

I handled the deployment and the packet capture, including the Docker setup, the three-server local deployment with GENEVE mirroring, and the Google Cloud script that takes a project from empty to verified results and then deletes everything. I wrote the capture check that confirms from the recorded packets that the market data arrived. I ran all 18 scenarios on the local servers and multiple runs on Google Cloud with every check passing, traced the out-of-order packets back to the mirrored copies, and built and recorded the demo.

We kept one owner for each part of the code, worked on separate branches, and tested everything together before the final merge. We also used AI coding assistants, mainly Claude Code.

## About the team

| Name | About | Contact |
|---|---|---|
| Nate Levkov | [fill in: major, year, interests] | [fill in: email, LinkedIn] |
| Richard Zou | [fill in: major, year, interests] | [fill in: email, LinkedIn] |
| Miguel Gil | [fill in: major, year, interests] | [fill in: email, LinkedIn] |
| Aryan Singh | Computer Science and Mathematics, class of 2028. Interested in systems engineering and high-frequency trading. | [aryansingh.cc](https://aryansingh.cc) |
