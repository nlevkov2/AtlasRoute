# AtlasRoute Post-Run Analytics Pipeline

Converts exported AtlasRoute JSONL datasets (`runs`, `packets`, `events`, `links`, `orders`, `health_clocks`, plus optional canonical datasets) into Parquet, loads them into DuckDB, and generates a self-contained HTML report.

## Guarantees
- Preserves exact integer/decimal-string representations (no `FLOAT`/`DOUBLE` coercion on financial quantities, sequences, or nanosecond timestamps).
- Restricts latency deltas and discrete percentiles (`quantile_disc`) to matching `(trace_id, clock_domain, host_id, boot_id)` domains.

## Setup & Usage

    python3 -m venv .venv-analysis
    source .venv-analysis/bin/activate
    pip install -r analysis/requirements.txt

    python3 analysis/pipeline.py --input /path/to/jsonl_dir --output /path/to/out_dir

## Tests

    python3 -m unittest discover -s analysis -v
