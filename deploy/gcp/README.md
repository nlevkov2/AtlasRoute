# AtlasRoute on Google Cloud

The spec §6.2 three-host layout, run on Google Cloud with the same `deploy/lab/lab.sh`
pipeline as the home lab. `gcp.sh` creates the cloud resources and runs that pipeline. It
then checks the runs and deletes the resources afterwards.

## What runs where

| VM | Machine | Role |
|---|---|---|
| `atlas-exec` 10.40.0.10 | n2-standard-4 (4 vCPU, 16 GB) | atlas-engine, builds the binaries |
| `atlas-market` 10.40.0.20 | n2-standard-2 (2 vCPU, 8 GB) | atlas-marketlab exchange (A/B feeds, gateways) |
| `atlas-collector` 10.40.0.30 | n2-standard-2 (2 vCPU, 8 GB) | dumpcap + capture audit |

- **Location and OS:** all three VMs run Ubuntu 24.04 in us-central1-a, on one custom VPC
  (`atlas-net`, 10.40.0.0/24, MTU 1500 like the home lab).
- **Machine sizes:** 4/2/2 vCPUs is 8 in total, which is the free-trial limit. The spec
  asks for 8/4/4.

## How capture differs from the spec (honest labeling)

The spec describes GCP Network Security Integration (NSI) out-of-band mirroring, which
delivers GENEVE-encapsulated copies. We use **classic VPC Packet Mirroring** instead:

- A policy mirrors `atlas-exec` in both directions, filtered to traffic with `atlas-market`
  (10.40.0.20/32). Each packet is copied once.
- The copies go to an internal passthrough load balancer that has `is-mirroring-collector`
  set. Its only backend is `atlas-collector`.
- Packet Mirroring delivers the **original packets, not GENEVE**. The collector therefore
  captures `host 10.40.0.10 and host 10.40.0.20` instead of UDP 6081.
- `capture_audit.py` already reads plain packets. On the home lab, a raw capture and a
  GENEVE capture of the same scenarios gave identical per-channel feed packet counts.

## Results, Dec 14 2026 (UTC), checkpoint cab2a78

All 18 engine-demo scenarios ran across the three GCP VMs, with the same pass rate as the
`release-cab2a78` acceptance and the home-lab run.

**Build.** The pinned Clang 18.1.8 Release build ran on `atlas-exec` from the `64c9284` tree.
The engine and marketlab sources are unchanged from cab2a78; only deploy files changed.

**VMs.** All three ran on Intel Cascade Lake in us-central1-a.

| Scenario | Checks | Packets captured | Reordered at collector |
|---|---|---|---|
| first-trade | 48/48 | 774 | 0 |
| first-trade-t0 | 48/48 | 693 | 15 |
| two-segment | 59/59 | 794 | 0 |
| denomination | 66/66 | 804 | 10 |
| equity-route | 32/32 | 833 | 52 |
| deep-depth1 | 47/47 | 2293 | 0 |
| deep-depth2 | 48/48 | 803 | 11 |
| twap-cl | 55/55 | 1077 | 107 |
| twap-nes | 55/55 | 1077 | 78 |
| vwap-cl | 55/55 | 1076 | 59 |
| vwap-nes | 55/55 | 1086 | 117 |
| refusal | 51/51 | 1074 | 92 |
| fence-uncovered | 60/60 | 1387 | 64 |
| fence-missing | 59/59 | 1466 | 24 |
| late-group | 62/62 | 1519 | 26 |
| late-group-within | 64/64 | 1531 | 63 |
| gap-unrecovered | 61/61 | 2622 | 34 |
| gap-post-running | 77/77 | 1749 | 32 |
| **Total** | **1002/1002** | | |

**Common to every run:**

- **Core journal:** the replay is VERIFIED with a matching digest.
- **Bundles:** each run used the lab bundles rebound to 10.40.0.10 (engine) and 10.40.0.20
  (market).
- **Capture:** dumpcap dropped 0 packets. All 7 feed channels were seen on both the A and B
  paths, with no duplicates and no wrong-channel packets.
- **Gaps:** the only gap is the planned equity-route ch103 seq 5.
- **Match with the home lab:** per-channel feed packet counts and missing counts are identical
  to the home-lab GENEVE runs for all 18 scenarios.

**Mirror check.** EXEC sent 5 UDP probes and 3 pings to MARKET. COLLECTOR received all of them
as original packets: 5/5 UDP, 6/6 ICMP echo and 0 encapsulated frames. This confirms that
classic Packet Mirroring does not use GENEVE.

**Reordering is in the mirror copies, not the network.**

- **Where it shows:** the collector sometimes sees feed packets out of order. It happens only
  on channel 1, the busiest channel, in 15 of the 18 runs, and the counts vary from run to run.
  The home lab showed none.
- **How we located it:** we re-ran twap-cl with a second capture taken on `atlas-exec` itself,
  at the same time as the collector capture.
  - On EXEC, the feed arrived in order: 0 of 458 feed packets out of order.
  - The mirrored copies at COLLECTOR had 15 of the same 458 out of order.
- **Conclusion:** the reordering comes from how Packet Mirroring delivers its copies. It is not
  in the traffic the engine receives. Nothing was lost, and every engine check passed.
- **Evidence:** both captures are kept with that run (`exec-side-capture/`).

**Cost.** The whole session cost about $1 of free-trial credit: about an hour of VMs including
the build. Everything was deleted with `gcp.sh down` afterwards.

## Steps

**Sign in.** You do this yourself. Credentials never pass through anyone else.

```bash
gcloud auth login
gcloud config set project YOUR_PROJECT_ID
```

**Create and run.** Each step is idempotent, so you can re-run any step that fails.

```bash
deploy/gcp/gcp.sh preflight      # account, compute API, quota (8 vCPUs), zone, image
deploy/gcp/gcp.sh up             # VPC, firewall, 3 VMs, root SSH, ~/.ssh/config Include
deploy/gcp/gcp.sh mirror-up      # collector load balancer + Packet Mirroring policy
deploy/gcp/gcp.sh mirror-check   # EXEC -> MARKET probes must show up at COLLECTOR
deploy/gcp/gcp.sh lab            # lab.sh setup, build, bundles, deploy (uploads ~1.4 GB toolchain)
deploy/gcp/gcp.sh dashboard      # optional: live dashboard at http://localhost:8090 (SSH tunnel)
deploy/gcp/gcp.sh run            # all 18 scenarios
deploy/gcp/gcp.sh verify         # every check passed, replay VERIFIED, capture complete
deploy/gcp/gcp.sh down           # copy pcaps home, delete everything, remove the Include line
```

**Where things are kept.**

- Results go to `deploy/lab/runs/gcp/`, which is git-ignored.
- The hosts file and SSH mapping are kept in `~/.config/atlasroute-gcp/`, outside the repo.
- `up` adds one line, `Include ~/.config/atlasroute-gcp/ssh.conf`, to the top of
  `~/.ssh/config`. `down` removes it.

**Live dashboard.**

- `gcp.sh dashboard` starts Miguel's `dashboard/server.py` on `atlas-exec`. The server
  listens on the VM's loopback only, and you reach it through an SSH tunnel at
  `http://localhost:8090` (`DASH_PORT`). No firewall port is opened, and nobody else can
  reach it.
- **Following runs:** it follows each run that `gcp.sh run` starts and streams the engine
  events live. It loads each run's capture audit when the run finishes. Reload the page when
  the next scenario starts.
- **Stopping:** `gcp.sh dashboard stop` closes the tunnel and stops the server. `down` closes
  the tunnel too.
- **Tested:** on the home lab with two scenarios back to back (first-trade, then twap-cl).
  All 80 and 182 events streamed through the tunnel, matching each run's `events.jsonl`.

**Pausing.** `gcp.sh stop` / `gcp.sh start` pause the VMs. Disks are still billed while
they're stopped. `start` re-reads the new external IPs.

## Settings

| Variable | Default |
|---|---|
| `PROJECT` | `gcloud config get-value project` |
| `REGION` / `ZONE` | `us-central1` / `us-central1-a` (if n2 is out of stock, try `ZONE=us-central1-b`) |
| `SSH_SOURCE` | this machine's public IP /32 (re-run `up` after your IP changes) |
| `SSH_KEY` | `~/.ssh/id_ed25519` (the public half goes to root on each VM) |

## Cost

- **VMs:** about $0.39/h for n2-standard-4 and $0.19/h each for the two n2-standard-2.
- **Total:** about $0.85/h including disks, external IPs and the load balancer rule.
- **Credit:** a full session (about 1 hour to build, about 15 minutes to run) is a few dollars
  of the $300 trial credit.
- **Afterwards:** run `down` when finished.
