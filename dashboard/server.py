#!/usr/bin/env python3
"""Observability bridge for AtlasRoute (atlas-engine-export/1 + capture_audit JSON).

Serves dashboard/index.html, REST snapshots of real engine runs (live --run-dir
or recorded evidence scenarios), live SSE tailing of events.jsonl (/v1/events),
and optional packet-capture audit reports from deploy/capture/capture_audit.py.

Uses Python standard library only.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import sys
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any
from urllib.parse import parse_qs, urlparse

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_EVIDENCE = REPO_ROOT / "evidence" / "engine-demo" / "release-e36ab05"
DEFAULT_CATALOG = REPO_ROOT / "scenarios" / "foundations" / "catalog.json"
DASHBOARD_HTML = pathlib.Path(__file__).resolve().parent / "index.html"

MONEY_SCALE = 100_000_000.0  # 1e8 catalog money scale


def load_catalog_index(catalog_path: pathlib.Path) -> dict[str, dict[str, Any]]:
    """Map 32-hex instrument id -> {alias, product, scale, endpoint, group}."""
    if not catalog_path.exists():
        return {}
    raw = json.loads(catalog_path.read_text(encoding="utf-8"))
    out: dict[str, dict[str, Any]] = {}
    for inst in raw.get("instruments", []):
        inst_id = inst.get("id")
        if not inst_id:
            continue
        aliases = inst.get("aliases") or []
        alias = aliases[0] if aliases else inst.get("source_identifier") or inst_id[:8]
        scale = int((inst.get("pricing") or {}).get("scale", 2))
        out[inst_id] = {
            "id": inst_id,
            "alias": alias,
            "product": inst.get("product", ""),
            "scale": scale,
            "endpoint": inst.get("endpoint", 0),
            "group": inst.get("group", ""),
        }
    return out


def format_price(raw_price: Any, scale: int = 2) -> float | None:
    """Display value of an integer price coefficient at the instrument's decimal scale."""
    if raw_price is None:
        return None
    try:
        return round(float(raw_price) / (10 ** scale), scale)
    except (TypeError, ValueError):
        return None


def format_money(obj: Any) -> float | None:
    """Display value of an export Money object (coefficient at the fixed 1e8 money scale)."""
    if not isinstance(obj, dict) or "coefficient" not in obj:
        return None
    try:
        return round(float(obj["coefficient"]) / MONEY_SCALE, 4)
    except (TypeError, ValueError):
        return None


def locate_run_files(run_dir: pathlib.Path) -> dict[str, pathlib.Path | None]:
    """Support both live run dirs (events.jsonl) and evidence dirs (engine__events.jsonl)."""
    def pick(*names: str) -> pathlib.Path | None:
        for n in names:
            p = run_dir / n
            if p.exists():
                return p
        return None

    return {
        "events": pick("events.jsonl", "engine__events.jsonl", "engine/events.jsonl"),
        "projection": pick("projection.json", "engine__projection.json", "engine/projection.json"),
        "run": pick("run.json", "engine__run.json", "engine/run.json"),
        "checks": pick("checks.json"),
    }


def list_scenarios(evidence_dir: pathlib.Path, live_run_dir: pathlib.Path | None) -> list[dict[str, Any]]:
    items: list[dict[str, Any]] = []
    if live_run_dir is not None and live_run_dir.exists():
        items.append({"name": "live", "mode": "live", "path": str(live_run_dir)})
    if evidence_dir.exists():
        for child in sorted(evidence_dir.iterdir()):
            if not child.is_dir():
                continue
            files = locate_run_files(child)
            if files["events"] is not None:
                items.append({"name": child.name, "mode": "evidence", "path": str(child)})
    return items


def summarize_run(run_dir: pathlib.Path, catalog: dict[str, dict[str, Any]]) -> dict[str, Any]:
    """Parse atlas-engine-export/1 artifacts into a structured dashboard payload.

    All latency values are computed strictly within the LOCAL_MONOTONIC clock
    domain (t_ns, first_byte_ns, final_byte_ns). Publisher source_sending_time
    is never mixed with engine monotonic timestamps.
    """
    files = locate_run_files(run_dir)
    if files["events"] is None:
        raise FileNotFoundError(f"No events.jsonl found in {run_dir}")

    def alias_of(inst_id: str) -> str:
        info = catalog.get(inst_id)
        return info["alias"] if info else (inst_id[:10] if inst_id else "")

    def scale_of(inst_id: str) -> int:
        info = catalog.get(inst_id)
        return info["scale"] if info else 2

    run_start: dict[str, Any] | None = None
    run_stop: dict[str, Any] | None = None
    latest_readiness: dict[str, Any] | None = None
    parent_refs: dict[str, list[dict[str, Any]]] = {}
    job_actions: dict[str, list[dict[str, Any]]] = {}
    planner_decisions: list[dict[str, Any]] = []
    composed_candidates: list[dict[str, Any]] = []
    causal_chain: list[dict[str, Any]] = []
    fault_events: list[dict[str, Any]] = []

    # Engine-side LOCAL_MONOTONIC latencies (microseconds)
    market_commit_us: list[float] = []
    submit_t_ns: dict[str, int] = {}
    dispatch_to_plan_us: list[float] = []
    job_dispatch_t_ns: dict[str, int] = {}
    submit_to_auth_us: list[float] = []

    event_count = 0
    recent_events: list[dict[str, Any]] = []

    with files["events"].open("r", encoding="utf-8") as fh:
        for line in fh:
            line = line.strip()
            if not line:
                continue
            try:
                ev = json.loads(line)
            except json.JSONDecodeError:
                continue
            event_count += 1
            kind = ev.get("kind", "")
            t_ns = ev.get("t_ns")
            clock_domain = (ev.get("clock") or {}).get("domain", "")

            if kind == "run.start":
                run_start = ev
            elif kind == "run.stop":
                run_stop = ev
            elif kind == "readiness.gates":
                latest_readiness = ev
            elif kind == "parent.references":
                parent_refs[ev.get("parent", "")] = [
                    {"instrument": alias_of(r.get("instrument", "")), "quote": r.get("quote")}
                    for r in ev.get("references", [])
                ]
            elif kind == "market.commit":
                fb = ev.get("first_byte_ns")
                if clock_domain == "LOCAL_MONOTONIC" and isinstance(t_ns, int) and isinstance(fb, int) and fb > 0 and t_ns >= fb:
                    market_commit_us.append(round((t_ns - fb) / 1000.0, 2))
            elif kind == "command.submit":
                detail = ev.get("detail") or {}
                parent_id = detail.get("parent", "")
                if parent_id and isinstance(t_ns, int):
                    submit_t_ns[parent_id] = t_ns
                causal_chain.append({
                    "seq": ev.get("seq"),
                    "t_ns": t_ns,
                    "kind": kind,
                    "summary": f"{ev.get('side')} {ev.get('quantity')} {ev.get('instrument') or detail.get('substitution_profile') or 'BASIS:' + str(ev.get('basis'))} ({ev.get('code')})",
                    "parent": parent_id,
                })
            elif kind == "job.dispatched":
                job_id = ev.get("job", "")
                rows = ev.get("action_rows") or []
                resolved_rows = []
                for row in rows:
                    tgt = row.get("target", "")
                    r = {
                        "ordinal": row.get("ordinal"),
                        "target_id": tgt,
                        "target": alias_of(tgt),
                        "side": row.get("side"),
                        "kind": row.get("kind"),
                        "recipe": row.get("recipe"),
                        "composition_depth": row.get("composition_depth", 0),
                        "composed": row.get("composed") or [],
                        "limit": format_price(row.get("limit"), scale_of(tgt)),
                        "quantum": row.get("quantum"),
                        "maximum_bundles": row.get("maximum_bundles"),
                        "progress": row.get("progress"),
                        "friction_usd": format_money(row.get("friction")),
                    }
                    resolved_rows.append(r)
                    if r["composition_depth"] >= 2 or r["composed"]:
                        composed_candidates.append(r)
                job_actions[job_id] = resolved_rows
                if job_id and isinstance(t_ns, int):
                    job_dispatch_t_ns[job_id] = t_ns
            elif kind == "planner.decision":
                job_id = ev.get("job", "")
                rows_by_ord = {r["ordinal"]: r for r in job_actions.get(job_id, [])}
                if job_id in job_dispatch_t_ns and isinstance(t_ns, int) and t_ns >= job_dispatch_t_ns[job_id]:
                    dispatch_to_plan_us.append(round((t_ns - job_dispatch_t_ns[job_id]) / 1000.0, 2))

                def resolve_selection(sel: list[dict[str, Any]]) -> list[dict[str, Any]]:
                    legs = []
                    for leg in sel or []:
                        row = rows_by_ord.get(leg.get("ordinal"), {})
                        legs.append({
                            "ordinal": leg.get("ordinal"),
                            "bundles": leg.get("bundles"),
                            "target": row.get("target", f"ord:{leg.get('ordinal')}"),
                            "limit": row.get("limit"),
                            "progress": row.get("progress"),
                        })
                    return legs

                planner_decisions.append({
                    "seq": ev.get("seq"),
                    "job": job_id,
                    "progress": ev.get("progress"),
                    "friction_usd": format_money(ev.get("friction")),
                    "selected": resolve_selection(ev.get("selected")),
                    "alternatives": [
                        {
                            "rank": alt.get("rank"),
                            "progress": alt.get("progress"),
                            "friction_usd": format_money(alt.get("friction")),
                            "selected": resolve_selection(alt.get("selected")),
                        }
                        for alt in (ev.get("alternatives") or [])
                    ],
                    "deferred": ev.get("deferred") or [],
                })
            elif kind == "core.decision":
                code = ev.get("code", "")
                decision = ev.get("decision", "")
                if decision in ("FAULT", "REFUSED") or code in ("EXECUTION_QUARANTINED", "ACCOUNT_FENCED"):
                    fault_events.append({
                        "seq": ev.get("seq"),
                        "t_ns": t_ns,
                        "kind": kind,
                        "decision": decision,
                        "code": code,
                        "producer": ev.get("producer", ""),
                    })
                for cand in ev.get("candidates") or []:
                    if (cand.get("composition_depth") or 0) >= 2 or cand.get("composed"):
                        tgt = cand.get("target", "")
                        composed_candidates.append({
                            "target": alias_of(tgt),
                            "side": cand.get("side"),
                            "limit": format_price(cand.get("limit"), scale_of(tgt)),
                            "composition_depth": cand.get("composition_depth", 0),
                            "composed": cand.get("composed") or [],
                            "recipe": cand.get("recipe"),
                            "friction_usd": format_money(cand.get("friction")),
                        })
            elif kind == "core.event":
                ename = ev.get("event", "")
                parent_id = ev.get("parent", "")
                if ename in (
                    "parent.created", "grant.created", "child.fill", "child.terminal",
                    "wave.reconciled", "wave.blocked", "wave.late_execution", "wave.late_fence",
                    "parent.terminal", "account.fenced", "execution.quarantined",
                ):
                    causal_chain.append({
                        "seq": ev.get("seq"),
                        "t_ns": t_ns,
                        "kind": ename,
                        "parent": parent_id,
                        "child": ev.get("child", ""),
                        "detail": ev.get("detail", ""),
                    })
                if ename in ("wave.blocked", "wave.late_execution", "wave.late_fence", "account.fenced", "execution.quarantined"):
                    fault_events.append({
                        "seq": ev.get("seq"),
                        "t_ns": t_ns,
                        "kind": ename,
                        "code": ev.get("detail", ""),
                        "child": ev.get("child", ""),
                    })
                if ename == "child.fill" and parent_id in submit_t_ns and isinstance(t_ns, int) and t_ns >= submit_t_ns[parent_id]:
                    submit_to_auth_us.append(round((t_ns - submit_t_ns[parent_id]) / 1000.0, 2))
            elif kind in ("candidate.quarantine", "ticker.holds"):
                if kind == "candidate.quarantine" or (ev.get("hold_count") or 0) > 0:
                    fault_events.append({
                        "seq": ev.get("seq"),
                        "t_ns": t_ns,
                        "kind": kind,
                        "code": ev.get("reason") or ev.get("withdrawal_reason") or "",
                    })

            if kind in (
                "run.start", "readiness.gates", "command.submit", "job.dispatched",
                "planner.decision", "core.event", "core.decision", "gateway.event",
                "candidate.quarantine", "run.stop",
            ):
                recent_events.append({
                    "seq": ev.get("seq"),
                    "kind": kind,
                    "t_ns": t_ns,
                    "event": ev.get("event") or ev.get("code") or ev.get("state") or "",
                    "detail": ev.get("detail") if isinstance(ev.get("detail"), str) else "",
                })
                if len(recent_events) > 80:
                    recent_events.pop(0)

    # Parse projection.json
    proj_raw: dict[str, Any] = {}
    if files["projection"] is not None:
        proj_raw = json.loads(files["projection"].read_text(encoding="utf-8"))
    proj_inner = proj_raw.get("projection") or {}

    books = []
    for b in proj_raw.get("books") or []:
        inst_id = b.get("instrument", "")
        sc = scale_of(inst_id)
        bids, asks = [], []
        for side_obj in b.get("sides") or []:
            side_name = side_obj.get("side", "")
            levels = [
                {"price": format_price(lv.get("price"), sc), "quantity": lv.get("quantity")}
                for lv in (side_obj.get("levels") or [])
            ]
            if side_name == "BUY":
                bids.extend(levels)
            elif side_name == "SELL":
                asks.extend(levels)
        books.append({
            "instrument_id": inst_id,
            "instrument": alias_of(inst_id),
            "owner": b.get("owner"),
            "synchronization_state": b.get("synchronization_state"),
            "unrecovered_gap": b.get("unrecovered_gap"),
            "withdrawal": b.get("withdrawal"),
            "cause": b.get("cause"),
            "bids": bids[:5],
            "asks": asks[:5],
        })

    orders = []
    for o in proj_inner.get("orders") or []:
        inst_id = o.get("instrument", "")
        orders.append({
            "child": o.get("child", ""),
            "parent": o.get("parent", ""),
            "endpoint": o.get("endpoint"),
            "instrument": alias_of(inst_id),
            "side": o.get("side"),
            "limit": format_price(o.get("limit"), scale_of(inst_id)),
            "original": o.get("original"),
            "economic": o.get("economic"),
            "leaves": o.get("leaves"),
            "lifecycle": o.get("lifecycle"),
            "terminal_reason": o.get("terminal_reason"),
            "fees_usd": format_money(o.get("fees")),
        })

    wallets = []
    for w in proj_inner.get("wallets") or []:
        pos_named = {alias_of(k): v for k, v in (w.get("positions") or {}).items()}
        wallets.append({
            "scope": w.get("scope"),
            "initial_cash_usd": format_money(w.get("initial_cash")),
            "cash_usd": format_money(w.get("cash")),
            "fees_usd": format_money(w.get("fees")),
            "held_margin_usd": format_money(w.get("held_margin")),
            "reference_gross_usd": format_money(w.get("reference_gross")),
            "executions": w.get("executions", 0),
            "positions": pos_named,
        })

    # Parse run.json & checks.json (journal replay verdict)
    run_summary = json.loads(files["run"].read_text(encoding="utf-8")) if files["run"] else {}
    checks = json.loads(files["checks"].read_text(encoding="utf-8")) if files["checks"] else {}
    replay_info = (checks.get("journal") or {}).get("replay") or {}

    def pct(vals: list[float], q: float) -> float | None:
        if not vals:
            return None
        s = sorted(vals)
        idx = min(len(s) - 1, max(0, int(round(q * (len(s) - 1)))))
        return s[idx]

    return {
        "schema": "atlas-dashboard-summary/1",
        "scenario": run_dir.name,
        "event_count": event_count,
        "clock_domain": "LOCAL_MONOTONIC",
        "clock_note": "Engine-side monotonic timestamps only; publisher source_sending_time is excluded from latency.",
        "run_start": run_start,
        "run_stop": run_stop or run_summary,
        "readiness": latest_readiness,
        "markets": proj_raw.get("markets") or [],
        "account_fenced": bool(proj_inner.get("account_fenced", False)),
        "account_fence_reasons": proj_inner.get("account_fence_reasons") or [],
        "core_lifecycle": proj_inner.get("core_lifecycle", ""),
        "books": books,
        "composed_candidates": composed_candidates[:16],
        "planner_decisions": planner_decisions,
        "parent_references": parent_refs,
        "orders": orders,
        "fills_count": len(proj_inner.get("fills") or []),
        "wallets": wallets,
        "causal_chain": causal_chain[-40:],
        "fault_events": fault_events[-30:],
        "recent_events": recent_events,
        "journal_replay": {
            "verified": replay_info.get("verified"),
            "verdict": replay_info.get("verdict"),
            "recorded_decisions": (replay_info.get("journal") or {}).get("recorded_decisions"),
            "digest_match": replay_info.get("digest_match"),
        } if replay_info else None,
        "latencies_us": {
            "market_commit": {
                "count": len(market_commit_us),
                "p50": pct(market_commit_us, 0.50),
                "p95": pct(market_commit_us, 0.95),
                "p99": pct(market_commit_us, 0.99),
                "samples": market_commit_us[-60:],
            },
            "dispatch_to_plan": {
                "count": len(dispatch_to_plan_us),
                "p50": pct(dispatch_to_plan_us, 0.50),
                "p99": pct(dispatch_to_plan_us, 0.99),
                "samples": dispatch_to_plan_us[-30:],
            },
            "submit_to_fill": {
                "count": len(submit_to_auth_us),
                "p50": pct(submit_to_auth_us, 0.50),
                "p99": pct(submit_to_auth_us, 0.99),
                "samples": submit_to_auth_us[-30:],
            },
        },
    }


def scenario_dir(evidence_dir: pathlib.Path, name: str) -> pathlib.Path | None:
    """Directory of a recorded scenario, or None unless `name` is one plain path component.

    Request-supplied names are joined to evidence_dir; refusing separators, '.' and '..'
    (and anything that resolves outside evidence_dir) keeps requests inside the evidence tree.
    """
    if not name or name in (".", "..") or "/" in name or "\\" in name:
        return None
    target = (evidence_dir / name).resolve()
    if target.parent != evidence_dir.resolve():
        return None
    return target


def make_handler(
    evidence_dir: pathlib.Path,
    live_run_dir: pathlib.Path | None,
    capture_audit_path: pathlib.Path | None,
    catalog: dict[str, dict[str, Any]],
) -> type[BaseHTTPRequestHandler]:
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt: str, *args: Any) -> None:
            sys.stderr.write(f"[atlas-dashboard] {self.address_string()} - {fmt % args}\n")

        def _send_cors(self) -> None:
            self.send_header("Access-Control-Allow-Origin", "*")
            self.send_header("Access-Control-Allow-Methods", "GET, OPTIONS")
            self.send_header("Access-Control-Allow-Headers", "Content-Type, Last-Event-ID")

        def _send_json(self, obj: Any, status: int = HTTPStatus.OK) -> None:
            body = json.dumps(obj).encode("utf-8")
            self.send_response(status)
            self._send_cors()
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_OPTIONS(self) -> None:
            self.send_response(HTTPStatus.NO_CONTENT)
            self._send_cors()
            self.end_headers()

        def do_GET(self) -> None:
            parsed = urlparse(self.path)
            path = parsed.path
            qs = parse_qs(parsed.query)

            if path in ("/", "/index.html"):
                if not DASHBOARD_HTML.exists():
                    self._send_json({"error": "dashboard/index.html not found"}, HTTPStatus.NOT_FOUND)
                    return
                body = DASHBOARD_HTML.read_bytes()
                self.send_response(HTTPStatus.OK)
                self._send_cors()
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return

            if path == "/v1/health":
                self._send_json({
                    "ok": True,
                    "schema": "atlas-engine-export/1",
                    "live_run_dir": str(live_run_dir) if live_run_dir else None,
                    "evidence_dir": str(evidence_dir),
                    "capture_audit": str(capture_audit_path) if capture_audit_path else None,
                })
                return

            if path == "/v1/scenarios":
                self._send_json({"scenarios": list_scenarios(evidence_dir, live_run_dir)})
                return

            if path.startswith("/v1/scenarios/"):
                name = path[len("/v1/scenarios/"):].strip("/")
                target = live_run_dir if (name == "live" and live_run_dir) else scenario_dir(evidence_dir, name)
                if not target or not target.exists() or not target.is_dir():
                    self._send_json({"error": f"Scenario not found: {name}"}, HTTPStatus.NOT_FOUND)
                    return
                try:
                    self._send_json(summarize_run(target, catalog))
                except Exception as exc:
                    self._send_json({"error": str(exc)}, HTTPStatus.INTERNAL_SERVER_ERROR)
                return

            if path == "/v1/capture":
                if capture_audit_path and capture_audit_path.exists():
                    try:
                        data = json.loads(capture_audit_path.read_text(encoding="utf-8"))
                        self._send_json({"available": True, "source": str(capture_audit_path), "report": data})
                    except Exception as exc:
                        self._send_json({"available": False, "error": str(exc)}, HTTPStatus.INTERNAL_SERVER_ERROR)
                else:
                    self._send_json({"available": False, "report": None})
                return

            if path == "/v1/events":
                scenario_name = (qs.get("scenario") or [""])[0]
                try:
                    delay_ms = max(0, min(500, int((qs.get("delay_ms") or ["12"])[0])))
                except ValueError:
                    self._send_json({"error": "delay_ms must be an integer"}, HTTPStatus.BAD_REQUEST)
                    return
                follow = (qs.get("follow") or ["0"])[0] == "1"

                if scenario_name and scenario_name != "live":
                    target = scenario_dir(evidence_dir, scenario_name)
                    if target is None:
                        self._send_json({"error": f"Scenario not found: {scenario_name}"}, HTTPStatus.NOT_FOUND)
                        return
                elif live_run_dir is not None:
                    target = live_run_dir
                    follow = True
                else:
                    target = evidence_dir / "denomination"

                files = locate_run_files(target)
                if files["events"] is None:
                    self._send_json({"error": f"No events.jsonl in {target}"}, HTTPStatus.NOT_FOUND)
                    return

                self.send_response(HTTPStatus.OK)
                self._send_cors()
                self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive" if follow else "close")
                self.end_headers()

                try:
                    with files["events"].open("r", encoding="utf-8") as fh:
                        while True:
                            line = fh.readline()
                            if not line:
                                if not follow:
                                    self.wfile.write(b"event: stream.eof\ndata: {\"eof\":true}\n\n")
                                    self.wfile.flush()
                                    self.close_connection = True
                                    break
                                time.sleep(0.15)
                                continue
                            line = line.strip()
                            if not line:
                                continue
                            try:
                                obj = json.loads(line)
                            except json.JSONDecodeError:
                                continue
                            kind = obj.get("kind", "event")
                            seq = obj.get("seq", "")
                            frame = f"id: {seq}\nevent: {kind}\ndata: {line}\n\n".encode("utf-8")
                            self.wfile.write(frame)
                            self.wfile.flush()
                            if delay_ms > 0 and not follow:
                                time.sleep(delay_ms / 1000.0)
                except (BrokenPipeError, ConnectionResetError):
                    return
                return

            self._send_json({"error": "Not found"}, HTTPStatus.NOT_FOUND)

    return Handler


def main() -> int:
    parser = argparse.ArgumentParser(description="AtlasRoute Observability Dashboard Server")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8088)
    parser.add_argument("--run-dir", type=pathlib.Path, default=None, help="Live atlas-engine run directory to tail")
    parser.add_argument("--evidence-dir", type=pathlib.Path, default=DEFAULT_EVIDENCE)
    parser.add_argument("--catalog", type=pathlib.Path, default=DEFAULT_CATALOG)
    parser.add_argument("--capture-audit", type=pathlib.Path, default=None, help="JSON output of capture_audit.py --json")
    args = parser.parse_args()

    catalog = load_catalog_index(args.catalog)
    handler = make_handler(args.evidence_dir, args.run_dir, args.capture_audit, catalog)
    server = ThreadingHTTPServer((args.host, args.port), handler)
    print(f"AtlasRoute Dashboard listening on http://{args.host}:{args.port} (catalog: {len(catalog)} instruments)")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
