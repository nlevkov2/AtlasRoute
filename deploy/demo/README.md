# Local demo stack

One command starts the simulated exchange with packet capture, checks it, and seals the run into
a folder of hashed artifacts. The stack has the same layout we will deploy to GCP (spec §6.2), so
it doubles as the fallback for recording the demo if the cloud run slips.

Owner: Aryan (deployment, capture and end-to-end demo run).

## Quick start

Docker with BuildKit (Docker Desktop, Colima or native Linux) and the locked caches at the repo root:

```sh
python3 tools/bootstrap      # one-time: locked toolchain archives (~1.3 GB)
python3 tools/bootstrap_os   # one-time: locked Ubuntu packages
cd deploy/demo
./demo.sh build              # toolchain image (one-time) + demo image
./demo.sh up                 # new run: capture starts, then the market
./demo.sh smoke 15           # readiness, REST snapshot, A/B feed packets on the wire
./demo.sh down               # seal the run and hash its artifacts
./demo.sh replay             # re-run it from its journal: output must be byte-identical
./demo.sh watch              # terminal view of the demo scenario's books and trades
```

On Apple Silicon the images are linux/amd64 and run under emulation, like the rest of the
pinned toolchain. The first build compiles the simulator and takes a while; later builds reuse
the compile cache.

## Services

| Service | What it runs | Why |
|---|---|---|
| `net` | Two `socat` forwarders | Owns the network namespace every service shares, and publishes the public feeds to the host: REST on 127.0.0.1:14001, WebSocket on 127.0.0.1:14000 |
| `capture` | `dumpcap` on the loopback interface, full snapshot length, PCAPNG ring of 100 MB files (at most 20, `CAPTURE_FILES` to change; the background market writes about 80 MB a minute) | Records every packet: order entry, A/B market data, recovery, public feeds. Becomes healthy once its first file exists |
| `marketlab` | `atlas-marketlab --scenario …` with journal, trace, result and truth files | The exchange. Starts only after capture is ready, so the first packet is recorded |
| `watch` (profile `tools`) | `atlas-marketlab-watch` | Terminal replay of a scenario for the video; its own virtual run, no network |
| `dashboard` (profile `dashboard`) | `dashboard/server.py` (Python 3.12, standard library) over recorded engine evidence (`DASHBOARD_EVIDENCE`, default `evidence/engine-demo/release-e36ab05`) | Miguel's dashboard: `./demo.sh up --dashboard` |

Why one shared namespace: the run manifest (`scenarios/shared/configuration-v1b.json`) is immutable
and binds every endpoint to `127.0.0.1`. Containers sharing `net`'s namespace see one loopback
interface, exactly as the processes would on one host, without editing a hashed contract file.

## Artifacts

Each `./demo.sh up` creates `artifacts/<UTC run id>/` (git-ignored):

```
capture/lab_00001_<time>.pcapng   raw packets (ring buffer)
run/journal.atjr                  applied inputs; replay with atlas-marketlab --replay
run/trace.atjr                    per-order gateway, matching and publication stages
run/result.json                   shared RunResult with artifact hashes and final cuts
run/truth.json                    hidden simulator truth: never give it to the engine
snapshot.json                     REST market snapshot taken by the smoke check
MANIFEST.sha256                   SHA-256 of every file, written when the run is sealed
```

## Not in the stack yet

- **Engine.** No runnable engine host exists yet (Nate's `engine/runtime-host`, demo task T3). It
  joins as another service in the shared namespace and connects to the gateways on 10001–10003.
- **Market-data receiver.** `atlas-md-receiver` needs a measured binding and native CME channels on
  live sockets; it is added with the engine.
- **API.** `atlas_api` is a library on `miguel/api-and-analytics` with no server binary yet.
- **GCP.** The three-VM layout (execution, market, collector) needs a deployment manifest with real
  addresses in place of `127.0.0.1`, and NSI packet mirroring for qualified capture. Capture here is
  host-local loopback capture, not GCP mirroring, and must be labelled that way in any report.
- **Qualification.** The runtime image installs `dumpcap`, `socat` and `curl` from the Ubuntu
  archive, so it is a demo image and not part of the hash-locked toolchain.
