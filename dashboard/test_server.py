import json
import pathlib
import tempfile
import threading
import unittest
from http.server import ThreadingHTTPServer
from urllib.request import urlopen

from dashboard.server import (
    DEFAULT_CATALOG,
    DEFAULT_EVIDENCE,
    load_catalog_index,
    make_handler,
    summarize_run,
)


class DashboardServerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.catalog = load_catalog_index(DEFAULT_CATALOG)

    def test_denomination_scenario_summary(self) -> None:
        s = summarize_run(DEFAULT_EVIDENCE / "denomination", self.catalog)
        self.assertEqual(s["clock_domain"], "LOCAL_MONOTONIC")
        self.assertEqual(s["journal_replay"]["verdict"], "VERIFIED")
        self.assertFalse(s["account_fenced"])
        self.assertEqual(len(s["orders"]), 3)
        self.assertGreaterEqual(len(s["planner_decisions"]), 1)
        pd = s["planner_decisions"][0]
        self.assertAlmostEqual(pd["friction_usd"], 26.75, places=2)
        mc = s["latencies_us"]["market_commit"]
        self.assertGreater(mc["count"], 0)
        # Ensure synthetic first_byte_ns == 0 commits were excluded
        self.assertLess(mc["p99"], 10_000_000.0)

    def test_depth2_and_fail_closed_scenarios(self) -> None:
        d2 = summarize_run(DEFAULT_EVIDENCE / "deep-depth2", self.catalog)
        self.assertGreaterEqual(len(d2["composed_candidates"]), 1)

        fm = summarize_run(DEFAULT_EVIDENCE / "fence-missing", self.catalog)
        self.assertGreaterEqual(len(fm["fault_events"]), 1)

        lg = summarize_run(DEFAULT_EVIDENCE / "late-group", self.catalog)
        self.assertTrue(lg["account_fenced"])
        self.assertIn("account:fenced", lg["readiness"]["failed_gates"])

    def test_http_endpoints_and_capture_audit_json(self) -> None:
        sample_audit = {
            "channels": [
                {
                    "channel": 1,
                    "first_sequence": 1,
                    "last_sequence": 100,
                    "expected": 100,
                    "both_path_gaps": 0,
                    "both_path_gap_ranges": [],
                    "A": {"packets": 100, "unique": 100, "duplicates": 0, "out_of_order": 0, "missing": 0, "missing_only_here": 0, "epochs": [1]},
                    "B": {"packets": 100, "unique": 100, "duplicates": 0, "out_of_order": 0, "missing": 0, "missing_only_here": 0, "epochs": [1]},
                }
            ],
            "wrong_channel_packets": 0,
        }
        with tempfile.TemporaryDirectory() as tmp:
            audit_path = pathlib.Path(tmp) / "capture_audit.json"
            audit_path.write_text(json.dumps(sample_audit), encoding="utf-8")
            handler = make_handler(DEFAULT_EVIDENCE, None, audit_path, self.catalog)
            srv = ThreadingHTTPServer(("127.0.0.1", 0), handler)
            port = srv.server_address[1]
            t = threading.Thread(target=srv.serve_forever, daemon=True)
            t.start()
            try:
                with urlopen(f"http://127.0.0.1:{port}/v1/scenarios") as r:
                    sc = json.loads(r.read())
                    self.assertGreaterEqual(len(sc["scenarios"]), 18)
                with urlopen(f"http://127.0.0.1:{port}/v1/capture") as r:
                    cap = json.loads(r.read())
                    self.assertTrue(cap["available"])
                    self.assertEqual(cap["report"]["channels"][0]["both_path_gaps"], 0)
                with urlopen(f"http://127.0.0.1:{port}/v1/events?scenario=denomination&delay_ms=0") as r:
                    body = r.read().decode("utf-8")
                    self.assertIn("event: run.start", body)
                    self.assertIn("event: planner.decision", body)
                    self.assertIn("event: stream.eof", body)
            finally:
                srv.shutdown()
                srv.server_close()


if __name__ == "__main__":
    unittest.main()
