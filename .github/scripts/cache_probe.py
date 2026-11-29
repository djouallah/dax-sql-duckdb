#!/usr/bin/env python3
"""Why a repeated query goes back to OneLake: DuckDB's external file cache, measured.

    cache_probe.py <dax_sql.duckdb_extension> <nem .bim path>

Each mode is a fresh database (so its first run is cold): the extension loaded, the nem view
created (framed), the mode's settings set, then each query run three times. A run is the query's
compiled SQL under EXPLAIN ANALYZE, with DuckDB's logging on. For each run: the wall time, the
files the scans read (the profiler's "Total Files Read"), the log entries by type (HTTP requests
by method and by host, file-system reads and their bytes), and the bytes the external file cache
holds after it. The table goes to the job summary. Informational: it never fails the job.

Modes:
  A  defaults
  B  validate_external_file_cache = 'NO_VALIDATION'
  C  B + parquet_metadata_cache = true
  D  C, the view unpinned (its tables read as they are now, no AT (VERSION => ...))

SETUP, when set, is SQL run first (the Azure secret); WS_ID, LH_ID and STORAGE_TOKEN attach the
lakehouse as ol, to find its last date.
"""
import datetime
import json
import os
import re
import sys
import time
from collections import Counter
from urllib.parse import urlparse

import duckdb

MODES = {
    "A": [],
    "B": ["SET validate_external_file_cache = 'NO_VALIDATION'"],
    "C": ["SET validate_external_file_cache = 'NO_VALIDATION'", "SET parquet_metadata_cache = true"],
    "D": ["SET validate_external_file_cache = 'NO_VALIDATION'", "SET parquet_metadata_cache = true"],
}
RUNS = 3


def connect(extension, bim):
    con = duckdb.connect(":memory:", config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD '{extension}'")
    if os.environ.get("SETUP"):
        con.execute(os.environ["SETUP"])
    con.execute(f"CREATE SEMANTIC VIEW nem FROM '{bim}'")
    return con


def last_date():
    con = duckdb.connect(":memory:")
    if os.environ.get("SETUP"):
        con.execute(os.environ["SETUP"])
    con.execute(
        f"ATTACH '{os.environ['WS_ID']}/{os.environ['LH_ID']}' AS ol (TYPE iceberg, "
        f"URI 'https://onelake.table.fabric.microsoft.com/iceberg', TOKEN '{os.environ['STORAGE_TOKEN']}', "
        "ACCESS_DELEGATION_MODE 'none')"
    )
    return con.execute("SELECT max(date)::DATE FROM ol.mart.fct_region_daily").fetchone()[0]


def rows(con, sql):
    try:
        return con.execute(sql).fetchall()
    except duckdb.Error as e:
        print(f"  ({sql[:60]}...: {str(e).splitlines()[0]})")
        return []


def logs(con):
    """The log entries of the run, summed: by type; HTTP by method and host; file-system reads."""
    by_type = Counter(t for (t,) in rows(con, "SELECT type FROM duckdb_logs"))
    http = Counter()
    for (msg,) in rows(con, "SELECT message FROM duckdb_logs WHERE type = 'HTTP'"):
        try:
            m = json.loads(msg)
            req = m.get("request", m)
            host = urlparse(req.get("url", "")).netloc or "?"
            http[f"{req.get('type', '?')} {host}"] += 1
        except (ValueError, AttributeError):
            http["unparsed"] += 1
    fs_reads, fs_bytes = 0, 0
    for (msg,) in rows(con, "SELECT message FROM duckdb_logs WHERE type = 'FileSystem'"):
        try:
            m = json.loads(msg)
        except ValueError:
            continue
        if str(m.get("op", "")).upper() == "READ":
            fs_reads += 1
            fs_bytes += int(m.get("bytes", 0) or 0)
    return by_type, http, fs_reads, fs_bytes


def cached_bytes(con):
    r = rows(con, "SELECT coalesce(sum(nr_bytes), 0) FROM duckdb_external_file_cache() WHERE loaded")
    return r[0][0] if r else -1


def run(con, sql):
    rows(con, "CALL truncate_duckdb_logs()")
    t = time.perf_counter()
    plan = con.execute(f"EXPLAIN ANALYZE {sql}").fetchall()
    ms = (time.perf_counter() - t) * 1000
    text = "\n".join(str(c) for r in plan for c in r)
    files = sum(int(n) for n in re.findall(r"Total Files Read:\s*(\d+)", text))
    return ms, files, *logs(con), cached_bytes(con)


def mb(n):
    return f"{n / 1e6:.1f}"


def main():
    extension, bim = sys.argv[1], sys.argv[2]
    since = f"DATE '{last_date() - datetime.timedelta(days=2)}'"
    queries = {
        "empty filter (#12)": 'SELECT dim_calendar.year, dim_duid.State AS state, AGG("Generation MWh") AS mwh '
                              "FROM nem WHERE dim_calendar.year = 2000 GROUP BY ALL",
        "last 3 days by region": 'SELECT dim_region.Region, AGG("Generation MWh") AS mwh FROM nem '
                                 f"WHERE dim_calendar.date >= {since} GROUP BY ALL ORDER BY ALL",
    }
    lines = ["| mode | query | run | ms | files read | HTTP requests | fs reads / MB | cache MB |",
             "|---|---|---|---|---|---|---|---|"]
    for mode, settings in MODES.items():
        print(f"== mode {mode}: {settings or 'defaults'}{' (unpinned)' if mode == 'D' else ''}", flush=True)
        try:
            con = connect(extension, bim)
            for s in settings:
                con.execute(s)
            if mode == "D":
                f = json.loads(con.execute("SELECT dax_sql_facts('nem')").fetchone()[0])
                f["pins"] = {}
                con.execute("SELECT dax_sql_set_facts('nem', ?)", [json.dumps(f)])
            con.execute("CALL enable_logging(level = 'trace')")
        except duckdb.Error as e:
            lines.append(f"| {mode} | setup failed: {str(e).splitlines()[0][:100]} | | | | | | |")
            continue
        for label, q in queries.items():
            sql = con.execute("SELECT dax_sql_rewrite(?)", [q]).fetchone()[0]
            for i in range(1, RUNS + 1):
                try:
                    ms, files, by_type, http, fs_reads, fs_bytes, cache = run(con, sql)
                except duckdb.Error as e:
                    lines.append(f"| {mode} | {label} | {i} | error: {str(e).splitlines()[0][:80]} | | | | |")
                    break
                reqs = ", ".join(f"{k}: {v}" for k, v in http.most_common(4)) or "none"
                if i == RUNS and mode == "A":
                    # the warm run's log entries, all of them: does it call OneLake?
                    for t, lvl, msg in rows(con, "SELECT type, log_level, message FROM duckdb_logs "
                                                 "WHERE type NOT IN ('QueryLog', 'Metrics')"):
                        print(f"    WARMLOG {t} {lvl} {str(msg)[:300]}")
                print(f"  {label} run {i}: {ms:.0f} ms, files {files}, logs {dict(by_type)}, "
                      f"http {dict(http)}, fs {fs_reads}/{mb(fs_bytes)} MB, cache {mb(cache)} MB", flush=True)
                lines.append(f"| {mode} | {label} | {i} | {ms:.0f} | {files} | {sum(http.values())} ({reqs}) | "
                             f"{fs_reads} / {mb(fs_bytes)} | {mb(cache)} |")
        con.close()
    report = ("### External file cache on nem\n\n"
              "A defaults; B no validation; C B + parquet metadata cache; D C, unpinned. "
              "Each mode a fresh database, each query three times.\n\n" + "\n".join(lines) + "\n")
    print(report)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8").write(report)


if __name__ == "__main__":
    main()
