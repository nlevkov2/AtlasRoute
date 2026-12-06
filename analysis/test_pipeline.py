"""Automated tests for the AtlasRoute analytics pipeline."""

from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path

import duckdb

from analysis.pipeline import CORE_DATASETS, run_pipeline


def write_jsonl(path: Path, rows: list[dict]) -> None:
    path.write_text(
        "\n".join(json.dumps(row) for row in rows) + "\n",
        encoding="utf-8",
    )


def build_minimal_fixture(fixture_dir: Path, events: list[dict] | None = None) -> None:
    write_jsonl(
        fixture_dir / "runs.jsonl",
        [
            {
                "run_id": "run_test",
                "scope": "SIMULATION_ONLY",
                "lifecycle": "SEALED",
                "qualification": "QUALIFIED",
                "packet_completeness": "COMPLETE",
                "trace_completeness": "COMPLETE",
            }
        ],
    )
    write_jsonl(
        fixture_dir / "health_clocks.jsonl",
        [
            {
                "run_id": "run_test",
                "component": "collector",
                "producer_id": 1,
                "health_sequence": "1",
                "state": "HEALTHY",
                "clock_quality": "LOCKED",
                "capture_drops": None,
                "loss_count": "0",
                "queue_high_water": "4",
                "pool_high_water": "2",
                "spool_bytes": "512",
                "upload_state": "SEALED",
            }
        ],
    )
    default_events = [
        {
            "event_id": "evt_1",
            "trace_id": "trace_1",
            "stage": 1,
            "outcome": "OK",
            "reason": "NONE",
            "producer_id": 1,
            "core_sequence": "1",
            "stamp": {
                "domain": "HOST_MONOTONIC",
                "clock_id": 1,
                "clock_epoch": "1",
                "host_id": "host_a",
                "boot_id": "boot_1",
                "value_ns": "1000",
            },
        },
        {
            "event_id": "evt_2",
            "trace_id": "trace_1",
            "stage": 2,
            "outcome": "OK",
            "reason": "NONE",
            "producer_id": 1,
            "core_sequence": "2",
            "stamp": {
                "domain": "HOST_MONOTONIC",
                "clock_id": 1,
                "clock_epoch": "1",
                "host_id": "host_a",
                "boot_id": "boot_1",
                "value_ns": "1250",
            },
        },
    ]
    write_jsonl(fixture_dir / "events.jsonl", events if events is not None else default_events)
    write_jsonl(
        fixture_dir / "orders.jsonl",
        [
            {
                "parent_id": "parent_1",
                "child_id": "child_1",
                "instrument_id": "ESZ6",
                "endpoint_id": 1,
                "lifecycle": "ACKNOWLEDGED",
                "execution_certainty": "CONFIRMED",
                "cancellation": "NONE",
                "reconciliation": "MATCHED",
                "quantity_domain": "WHOLE_SHARES",
                "original_quantity": "10",
                "filled_quantity": "0",
                "leaves_quantity": "10",
                "cumulative_fee": {"amount": "0.00", "currency": 840},
            }
        ],
    )
    write_jsonl(
        fixture_dir / "links.jsonl",
        [
            {
                "link_kind": "CAUSAL",
                "kind": "EVENT_TO_EVENT",
                "quality": "PROVEN",
            }
        ],
    )
    write_jsonl(
        fixture_dir / "packets.jsonl",
        [
            {
                "capture_id": "cap_1",
                "packet_ordinal": "1",
                "interface": "eth0",
                "direction": "EGRESS",
                "flow_id": "flow_1",
                "original_length": "128",
                "captured_length": "128",
                "timestamp": {
                    "domain": "HOST_MONOTONIC",
                    "value_ns": "1100",
                },
                "timestamp_method": "SOFTWARE",
            }
        ],
    )


class TestAnalyticsPipeline(unittest.TestCase):
    def test_end_to_end_and_exact_types(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            input_dir = tmp_path / "in"
            output_dir = tmp_path / "out"
            input_dir.mkdir()
            build_minimal_fixture(input_dir)

            counts = run_pipeline(input_dir, output_dir)

            # 1. All core Parquet datasets are written
            for ds in CORE_DATASETS:
                self.assertIn(ds, counts)
                self.assertTrue((output_dir / "parquet" / f"{ds}.parquet").exists())

            # 2. HTML report renders with resolved scope, readable stage names, and exact delta (250 ns)
            html_text = (output_dir / "report.html").read_text(encoding="utf-8")
            self.assertIn("SIMULATION_ONLY", html_text)
            self.assertNotIn("UNKNOWN", html_text)
            self.assertIn("FIRST_FRAGMENT (1) -&gt; FINAL_REQUIRED_BYTE (2)", html_text)
            self.assertIn("250", html_text)

            # 3. No FLOAT/DOUBLE coercion on exact financial, sequence, or timestamp fields
            con = duckdb.connect(str(output_dir / "atlas_analytics.duckdb"), read_only=True)
            try:
                for table in ("events", "orders", "packets"):
                    for col_name, col_type, *_ in con.execute(f"DESCRIBE {table}").fetchall():
                        upper_type = str(col_type).upper()
                        self.assertNotIn(
                            "FLOAT", upper_type, f"{table}.{col_name} coerced to FLOAT"
                        )
                        self.assertNotIn(
                            "DOUBLE", upper_type, f"{table}.{col_name} coerced to DOUBLE"
                        )
            finally:
                con.close()

    def test_latency_deltas_do_not_cross_clock_id_or_epoch(self) -> None:
        events = [
            {
                "event_id": "evt_1",
                "trace_id": "trace_1",
                "stage": 5,
                "outcome": "OK",
                "reason": "",
                "producer_id": 1,
                "core_sequence": "1",
                "stamp": {
                    "domain": "VIRTUAL_LOGICAL",
                    "clock_id": 1,
                    "clock_epoch": "1",
                    "host_id": "host_a",
                    "boot_id": "boot_1",
                    "value_ns": "1000",
                },
            },
            {
                # Different clock_id -> must NOT compute delta against evt_1
                "event_id": "evt_2",
                "trace_id": "trace_1",
                "stage": 7,
                "outcome": "OK",
                "reason": "",
                "producer_id": 1,
                "core_sequence": "2",
                "stamp": {
                    "domain": "VIRTUAL_LOGICAL",
                    "clock_id": 2,
                    "clock_epoch": "1",
                    "host_id": "host_a",
                    "boot_id": "boot_1",
                    "value_ns": "1300",
                },
            },
            {
                # Same clock_id as evt_1, different clock_epoch -> must NOT compute delta against evt_1
                "event_id": "evt_3",
                "trace_id": "trace_1",
                "stage": 10,
                "outcome": "OK",
                "reason": "",
                "producer_id": 1,
                "core_sequence": "3",
                "stamp": {
                    "domain": "VIRTUAL_LOGICAL",
                    "clock_id": 1,
                    "clock_epoch": "2",
                    "host_id": "host_a",
                    "boot_id": "boot_1",
                    "value_ns": "1700",
                },
            },
            {
                # Same clock_id and clock_epoch as evt_3 -> MUST produce 150 ns delta
                "event_id": "evt_4",
                "trace_id": "trace_1",
                "stage": 26,
                "outcome": "OK",
                "reason": "",
                "producer_id": 1,
                "core_sequence": "4",
                "stamp": {
                    "domain": "VIRTUAL_LOGICAL",
                    "clock_id": 1,
                    "clock_epoch": "2",
                    "host_id": "host_a",
                    "boot_id": "boot_1",
                    "value_ns": "1850",
                },
            },
        ]
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            input_dir = tmp_path / "in"
            output_dir = tmp_path / "out"
            input_dir.mkdir()
            build_minimal_fixture(input_dir, events=events)

            run_pipeline(input_dir, output_dir)
            html_text = (output_dir / "report.html").read_text(encoding="utf-8")

            self.assertIn("COVERAGE_PUBLICATION (10) -&gt; REVALIDATION (26)", html_text)
            self.assertIn("<td>150</td>", html_text)
            self.assertNotIn("COMPLETE_EVENT_COMMIT (5) -&gt; DIRECT_PUBLICATION (7)", html_text)
            self.assertNotIn("COMPLETE_EVENT_COMMIT (5) -&gt; COVERAGE_PUBLICATION (10)", html_text)
            self.assertNotIn("<td>300</td>", html_text)
            self.assertNotIn("<td>700</td>", html_text)


if __name__ == "__main__":
    unittest.main()
