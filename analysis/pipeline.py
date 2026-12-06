#!/usr/bin/env python3
"""AtlasRoute analytics pipeline: JSONL -> Parquet -> DuckDB -> HTML report.

Preserves exact integer/decimal-string representations (no float coercion for
financial quantities, sequences, or nanosecond timestamps) and restricts
latency deltas to matching (trace_id, clock_domain, clock_id, clock_epoch, host_id, boot_id) domains.
"""

from __future__ import annotations

import argparse
import html
import json
from pathlib import Path
import duckdb


STAGE_NAMES: dict[int, str] = {
    1: "FIRST_FRAGMENT",
    2: "FINAL_REQUIRED_BYTE",
    3: "DECODE",
    4: "EVENT_ASSEMBLY_READY",
    5: "COMPLETE_EVENT_COMMIT",
    6: "INVALIDATION",
    7: "DIRECT_PUBLICATION",
    8: "IMPLIED_REFRESH_START",
    9: "IMPLIED_REFRESH_END",
    10: "COVERAGE_PUBLICATION",
    11: "CALLBACK_RECEIVE",
    12: "STRATEGY_EMIT_DIRECT",
    13: "STRATEGY_EMIT_NORMALIZED",
    14: "API_RECEIVE",
    15: "API_QUEUE",
    16: "CORE_APPLY",
    17: "PARENT_CREATE",
    18: "RESPONSE_DELIVERY",
    19: "TIMER_FIRE",
    20: "GRANT_CREATE",
    21: "GRANT_RETURN",
    22: "WORKER_ENQUEUE",
    23: "WORKER_START",
    24: "WORKER_END",
    25: "RESULT_RECEIVE",
    26: "REVALIDATION",
    27: "RESERVATION_ACCEPT",
    28: "RESERVATION_REJECT",
    29: "JOURNAL_ENQUEUE",
    30: "SESSION_ENQUEUE",
    31: "SEND_CALL_BEGIN",
    32: "SEND_CALL_END",
    33: "PARTIAL_RANGE",
    34: "SOFTWARE_TX",
    35: "PRIVATE_FINAL_BYTE",
    36: "PRIVATE_DECODE",
    37: "ACK_RECEIPT",
    38: "FILL",
    39: "CORRECTION",
    40: "CANCELLATION",
    41: "CHILD_TERMINAL",
    42: "PUBLIC_FENCE_SATISFIED",
    43: "G0",
    44: "G1",
    45: "O0",
    46: "O1",
    47: "A0",
    48: "A1",
    49: "M0",
    50: "M1",
    51: "CAPTURE_PROBE",
    52: "CAPTURE_HEARTBEAT",
    53: "CAPTURE_FAULT",
    54: "QUEUE_LOSS",
    55: "STOP_REQUEST",
    56: "FENCE_ACK",
    57: "STOP_COMMIT",
    58: "SEAL_WATERMARK",
    59: "DRAIN_WATERMARK",
    60: "CLOCK_MAPPING_CHANGE",
}


def format_stage(stage: object) -> str:
    try:
        code = int(stage)
    except (TypeError, ValueError):
        return str(stage)
    name = STAGE_NAMES.get(code)
    return f"{name} ({code})" if name else str(code)


CORE_DATASETS = (
    "runs",
    "packets",
    "events",
    "links",
    "orders",
    "health_clocks",
)
OPTIONAL_DATASETS = (
    "canonical_packets",
    "canonical_messages",
)


def sql_quote(path: Path) -> str:
    return "'" + str(path.resolve()).replace("'", "''") + "'"


def ingest_jsonl_to_parquet(
    con: duckdb.DuckDBPyConnection, input_dir: Path, parquet_dir: Path
) -> dict[str, int]:
    """Convert available JSONL datasets to Parquet and register tables in DuckDB."""
    parquet_dir.mkdir(parents=True, exist_ok=True)
    row_counts: dict[str, int] = {}

    for dataset in CORE_DATASETS + OPTIONAL_DATASETS:
        jsonl_path = input_dir / f"{dataset}.jsonl"
        if not jsonl_path.exists():
            if dataset in CORE_DATASETS:
                raise FileNotFoundError(f"Missing required dataset: {jsonl_path}")
            continue

        parquet_path = parquet_dir / f"{dataset}.parquet"
        con.execute(
            f"""
            COPY (
                SELECT *
                FROM read_json_auto(
                    {sql_quote(jsonl_path)},
                    format='newline_delimited',
                    sample_size=-1
                )
            )
            TO {sql_quote(parquet_path)} (FORMAT PARQUET);
            """
        )
        con.execute(
            f"""
            CREATE OR REPLACE TABLE {dataset} AS
            SELECT * FROM read_parquet({sql_quote(parquet_path)});
            """
        )
        count = con.execute(f"SELECT COUNT(*) FROM {dataset}").fetchone()[0]
        row_counts[dataset] = int(count)

    return row_counts


def query_as_table(
    con: duckdb.DuckDBPyConnection, sql: str
) -> tuple[list[str], list[tuple]]:
    cursor = con.execute(sql)
    headers = [desc[0] for desc in cursor.description]
    rows = cursor.fetchall()
    return headers, rows


def resolve_scope(con: duckdb.DuckDBPyConnection, manifest: dict | None) -> str:
    if manifest and manifest.get("scope"):
        return str(manifest["scope"])
    row = con.execute("SELECT scope FROM runs WHERE scope IS NOT NULL LIMIT 1").fetchone()
    return str(row[0]) if row else "UNKNOWN"


def render_html_table(headers: list[str], rows: list[tuple]) -> str:
    if not rows:
        return "<p class='empty'>No rows available.</p>"
    th = "".join(f"<th>{html.escape(str(h))}</th>" for h in headers)
    body_rows = []
    for row in rows:
        tds = []
        for cell in row:
            text = "" if cell is None else str(cell)
            tds.append(f"<td>{html.escape(text)}</td>")
        body_rows.append("<tr>" + "".join(tds) + "</tr>")
    return f"<table><thead><tr>{th}</tr></thead><tbody>{''.join(body_rows)}</tbody></table>"


def build_report_html(
    con: duckdb.DuckDBPyConnection,
    row_counts: dict[str, int],
    manifest: dict | None,
) -> str:
    # View 1: Run & Health / Completeness overview
    health_h, health_r = query_as_table(
        con,
        """
        SELECT
            r.run_id,
            r.scope,
            r.lifecycle AS run_lifecycle,
            r.qualification,
            r.packet_completeness,
            r.trace_completeness,
            h.component,
            h.producer_id,
            h.state AS health_state,
            h.clock_quality,
            h.capture_drops,
            h.loss_count,
            h.queue_high_water,
            h.pool_high_water,
            h.spool_bytes,
            h.upload_state
        FROM runs r
        LEFT JOIN health_clocks h USING (run_id)
        ORDER BY h.component, h.producer_id, TRY_CAST(h.health_sequence AS HUGEINT)
        """,
    )

    # View 2A: Exact discrete latency percentiles by stage transition (same clock domain/id/epoch only)
    _, raw_latency_r = query_as_table(
        con,
        """
        WITH ordered AS (
            SELECT
                event_id,
                trace_id,
                stage,
                stamp."domain" AS clock_domain,
                stamp.clock_id AS clock_id,
                stamp.clock_epoch AS clock_epoch,
                stamp.host_id AS clock_host_id,
                stamp.boot_id AS clock_boot_id,
                TRY_CAST(stamp.value_ns AS HUGEINT) AS value_ns
            FROM events
        ),
        deltas AS (
            SELECT
                clock_domain,
                clock_id,
                clock_epoch,
                LAG(stage) OVER (
                    PARTITION BY trace_id, clock_domain, clock_id, clock_epoch, clock_host_id, clock_boot_id
                    ORDER BY value_ns, event_id
                ) AS prev_stage,
                stage,
                value_ns - LAG(value_ns) OVER (
                    PARTITION BY trace_id, clock_domain, clock_id, clock_epoch, clock_host_id, clock_boot_id
                    ORDER BY value_ns, event_id
                ) AS delta_ns
            FROM ordered
        )
        SELECT
            prev_stage,
            stage,
            clock_domain,
            clock_id,
            clock_epoch,
            COUNT(*) AS samples,
            CAST(MIN(delta_ns) AS VARCHAR) AS min_ns,
            CAST(quantile_disc(delta_ns, 0.50) AS VARCHAR) AS p50_ns,
            CAST(quantile_disc(delta_ns, 0.95) AS VARCHAR) AS p95_ns,
            CAST(quantile_disc(delta_ns, 0.99) AS VARCHAR) AS p99_ns,
            CAST(MAX(delta_ns) AS VARCHAR) AS max_ns
        FROM deltas
        WHERE delta_ns IS NOT NULL
        GROUP BY prev_stage, stage, clock_domain, clock_id, clock_epoch
        ORDER BY prev_stage, stage, clock_domain, clock_id, clock_epoch
        """,
    )
    latency_h = [
        "transition",
        "clock_domain",
        "clock_id",
        "clock_epoch",
        "samples",
        "min_ns",
        "p50_ns",
        "p95_ns",
        "p99_ns",
        "max_ns",
    ]
    latency_r = [
        (f"{format_stage(row[0])} -> {format_stage(row[1])}", *row[2:])
        for row in raw_latency_r
    ]

    # View 2B: Event timeline & stage-to-stage monotonic deltas (exact integer ns)
    events_h, raw_events_r = query_as_table(
        con,
        """
        WITH ordered AS (
            SELECT
                event_id,
                trace_id,
                stage,
                outcome,
                reason,
                producer_id,
                core_sequence,
                stamp."domain" AS clock_domain,
                stamp.clock_id AS clock_id,
                stamp.clock_epoch AS clock_epoch,
                stamp.host_id AS clock_host_id,
                stamp.boot_id AS clock_boot_id,
                TRY_CAST(stamp.value_ns AS HUGEINT) AS value_ns
            FROM events
        )
        SELECT
            stage,
            outcome,
            reason,
            producer_id,
            core_sequence,
            clock_domain,
            clock_id,
            clock_epoch,
            CAST(value_ns AS VARCHAR) AS value_ns,
            CAST(
                value_ns - LAG(value_ns) OVER (
                    PARTITION BY trace_id, clock_domain, clock_id, clock_epoch, clock_host_id, clock_boot_id
                    ORDER BY value_ns, event_id
                ) AS VARCHAR
            ) AS delta_prev_ns
        FROM ordered
        ORDER BY value_ns, event_id
        """,
    )
    events_r = [(format_stage(row[0]), *row[1:]) for row in raw_events_r]

    # View 3: Order lifecycle & exact financial quantities
    orders_h, orders_r = query_as_table(
        con,
        """
        SELECT
            parent_id,
            child_id,
            instrument_id,
            endpoint_id,
            lifecycle,
            execution_certainty,
            cancellation,
            reconciliation,
            quantity_domain,
            original_quantity,
            filled_quantity,
            leaves_quantity,
            cumulative_fee.amount AS fee_amount,
            cumulative_fee.currency AS fee_currency
        FROM orders
        ORDER BY parent_id, child_id
        """,
    )

    # View 4: Causal links & captured packets
    links_h, links_r = query_as_table(
        con,
        """
        SELECT
            link_kind,
            kind,
            quality,
            COUNT(*) AS link_count
        FROM links
        GROUP BY link_kind, kind, quality
        ORDER BY link_kind, kind
        """,
    )
    packets_h, packets_r = query_as_table(
        con,
        """
        SELECT
            capture_id,
            packet_ordinal,
            interface,
            direction,
            flow_id,
            original_length,
            captured_length,
            timestamp."domain" AS clock_domain,
            timestamp.value_ns AS value_ns,
            timestamp_method
        FROM packets
        ORDER BY TRY_CAST(packet_ordinal AS HUGEINT)
        LIMIT 25
        """,
    )

    scope_badge = resolve_scope(con, manifest)
    counts_html = "".join(
        f"<div class='card'><div class='label'>{html.escape(k)}</div><div class='val'>{v}</div></div>"
        for k, v in row_counts.items()
    )

    return f"""<!DOCTYPE html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <title>AtlasRoute Analytics Report</title>
  <style>
    body {{ font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif; margin: 2rem; color: #1b2430; background: #f7f9fc; }}
    h1 {{ margin-bottom: 0.25rem; }}
    .meta {{ color: #526071; margin-bottom: 1.5rem; font-size: 0.95rem; }}
    .badge {{ display: inline-block; padding: 0.2rem 0.55rem; border-radius: 999px; background: #e0ecff; color: #124899; font-weight: 600; font-size: 0.85rem; }}
    .cards {{ display: grid; grid-template-columns: repeat(auto-fit, minmax(140px, 1fr)); gap: 0.75rem; margin-bottom: 2rem; }}
    .card {{ background: #fff; border: 1px solid #dce3ec; border-radius: 8px; padding: 0.85rem 1rem; }}
    .card .label {{ font-size: 0.8rem; color: #526071; text-transform: uppercase; letter-spacing: 0.03em; }}
    .card .val {{ font-size: 1.5rem; font-weight: 700; margin-top: 0.25rem; }}
    section {{ background: #fff; border: 1px solid #dce3ec; border-radius: 8px; padding: 1.25rem; margin-bottom: 1.5rem; overflow-x: auto; }}
    h2 {{ margin-top: 0; font-size: 1.15rem; border-bottom: 1px solid #edf1f7; padding-bottom: 0.5rem; }}
    h3 {{ font-size: 0.95rem; margin-top: 1.25rem; color: #364152; }}
    table {{ border-collapse: collapse; width: 100%; font-size: 0.85rem; }}
    th, td {{ text-align: left; padding: 0.45rem 0.6rem; border-bottom: 1px solid #edf1f7; white-space: nowrap; }}
    th {{ background: #f2f5fa; font-weight: 600; }}
    .empty {{ color: #6c7a89; font-style: italic; }}
  </style>
</head>
<body>
  <h1>AtlasRoute Post-Run Analytics Report</h1>
  <div class="meta">Scope: <span class="badge">{html.escape(scope_badge)}</span></div>
  <div class="cards">{counts_html}</div>

  <section>
    <h2>1. Run &amp; Health / Clock Completeness</h2>
    {render_html_table(health_h, health_r)}
  </section>

  <section>
    <h2>2. Stage Latencies &amp; Event Timeline (Exact ns)</h2>
    <h3>Transition Percentiles (same trace &amp; clock domain)</h3>
    {render_html_table(latency_h, latency_r)}
    <h3>Ordered Event Timeline</h3>
    {render_html_table(events_h, events_r)}
  </section>

  <section>
    <h2>3. Order Lifecycle &amp; Exact Quantities</h2>
    {render_html_table(orders_h, orders_r)}
  </section>

  <section>
    <h2>4. Links Summary &amp; Captured Packets</h2>
    {render_html_table(links_h, links_r)}
    <h3>Packets (sample)</h3>
    {render_html_table(packets_h, packets_r)}
  </section>
</body>
</html>
"""


def run_pipeline(input_dir: Path, output_dir: Path) -> dict[str, int]:
    """Run the full JSONL -> Parquet -> DuckDB -> HTML pipeline."""
    output_dir.mkdir(parents=True, exist_ok=True)
    db_path = output_dir / "atlas_analytics.duckdb"
    if db_path.exists():
        db_path.unlink()

    manifest_path = input_dir / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8")) if manifest_path.exists() else None

    con = duckdb.connect(str(db_path))
    try:
        row_counts = ingest_jsonl_to_parquet(con, input_dir, output_dir / "parquet")
        report_html = build_report_html(con, row_counts, manifest)
    finally:
        con.close()

    report_path = output_dir / "report.html"
    report_path.write_text(report_html, encoding="utf-8")
    return row_counts


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Convert AtlasRoute JSONL traces to Parquet, load into DuckDB, and build an HTML report."
    )
    parser.add_argument("--input", type=Path, required=True, help="Directory with *.jsonl datasets")
    parser.add_argument("--output", type=Path, required=True, help="Output directory for Parquet, DuckDB, and HTML")
    args = parser.parse_args()

    row_counts = run_pipeline(args.input, args.output)
    print(f"Parquet datasets written to: {args.output / 'parquet'}")
    print(f"DuckDB database written to:  {args.output / 'atlas_analytics.duckdb'}")
    print(f"HTML report written to:      {args.output / 'report.html'}")
    for name, count in row_counts.items():
        print(f"  - {name}: {count} rows")


if __name__ == "__main__":
    main()
