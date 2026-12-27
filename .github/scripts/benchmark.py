#!/usr/bin/env python3
"""Run the Contoso (SQLBI) and TPC-DS (Scale) benchmarks through the dax_sql DuckDB extension.

Subcommands:
  contoso --ext <ext> --parquet-dir <dir> [--size 10m] [--timeout 120] [--report <json>] [--no-compare-probes]
  tpcds-prepare --sf <sf> --db <path.duckdb>
  tpcds --ext <ext> --db <path.duckdb> [--sf 1] [--timeout 120] [--max-rows 100000] [--grep <regex>]
        [--probe-local] [--report <json>]
  overhead --ext <ext> [--repeat 30] [--extra-views 200] [--report <json>]
"""
import argparse
import datetime
import decimal
import hashlib
import json
import math
import os
import re
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

import duckdb

sys.path.insert(0, str(Path(__file__).resolve().parent))
from contoso_hand_sql import HAND_SQL

REPO_ROOT = Path(__file__).resolve().parents[2]
DAX_SQL = REPO_ROOT / "third_party" / "dax-sql"

SQLBI_TABLES = ["sales", "product", "customer", "store", "date", "currencyexchange"]

TPCDS_SHIFT = "INTERVAL 24 YEAR"
TPCDS_TABLES = {
    "date_dim": (
        f"SELECT d_date_sk AS d_date_sk_1, CAST(d_date + {TPCDS_SHIFT} AS DATE) AS d_date, "
        f"d_year + 24 AS d_year, d_qoy, d_moy, dayofweek(d_date + {TPCDS_SHIFT}) AS d_dow, d_dom, "
        f"(d_year + 24) || 'Q' || d_qoy AS d_quarter_name "
        f"FROM date_dim WHERE d_year BETWEEN 1998 AND 2003"
    ),
    "item": "SELECT i_item_sk, i_brand, i_category, i_class, i_color, i_current_price, i_manufact, i_size, i_wholesale_cost FROM item",
    "store": "SELECT s_store_sk, s_city, s_county, s_manager, s_market_manager, s_state, s_store_name, s_tax_percentage, s_zip FROM store",
    "promotion": "SELECT p_promo_sk, p_item_sk, p_cost, p_promo_name FROM promotion",
    "ship_mode": "SELECT sm_ship_mode_sk, sm_carrier, sm_code, sm_type FROM ship_mode",
    "catalog_page": "SELECT cp_catalog_page_sk, cp_type FROM catalog_page",
    "customer_address": "SELECT ca_address_sk, ca_city, ca_county, ca_location_type, ca_state, ca_zip FROM customer_address",
    "customer_demographics": "SELECT cd_demo_sk, cd_education_status, cd_marital_status FROM customer_demographics",
    "store_sales": (
        "SELECT ss_ticket_number % 4 AS cache_buster, ss_addr_sk, ss_cdemo_sk, ss_customer_sk, ss_item_sk, "
        "ss_promo_sk, ss_sold_date_sk, ss_store_sk, ss_ticket_number, ss_quantity, ss_ext_list_price, "
        "ss_ext_sales_price, ss_list_price, ss_net_profit FROM store_sales"
    ),
    "catalog_sales": (
        "SELECT cs_order_number % 4 AS cache_buster, cs_bill_addr_sk, cs_bill_cdemo_sk, cs_catalog_page_sk, "
        "cs_item_sk, cs_promo_sk, cs_ship_addr_sk, cs_ship_cdemo_sk, cs_ship_mode_sk, cs_sold_date_sk, "
        "cs_order_number, cs_quantity, cs_ext_list_price, cs_ext_sales_price, cs_list_price, cs_net_profit "
        "FROM catalog_sales"
    ),
}


def sql_str(s: str) -> str:
    return "'" + s.replace("'", "''") + "'"


def pct(values, p):
    if not values:
        return None
    s = sorted(values)
    return round(s[min(len(s) - 1, int(math.floor(p * len(s))))])


def norm_cell(v):
    if v is None:
        return None
    if isinstance(v, bool):
        return v
    if isinstance(v, decimal.Decimal):
        v = float(v)
    if isinstance(v, float):
        if math.isnan(v) or math.isinf(v):
            return str(v)
        return float(f"{v:.9g}")
    if isinstance(v, datetime.datetime):
        if v.time() == datetime.time(0, 0):
            return v.strftime("%Y-%m-%d")
        return v.strftime("%Y-%m-%d %H:%M:%S")
    if isinstance(v, datetime.date):
        return v.isoformat()
    if isinstance(v, str) and re.match(r"^\d{4}-\d{2}-\d{2}[T ]00:00:00", v):
        return v[:10]
    return v


def digest_rows(rows, ordered=False):
    encoded = [json.dumps([norm_cell(c) for c in r], separators=(",", ":")) for r in rows]
    if not ordered:
        encoded.sort()
    return hashlib.sha1("\n".join(encoded).encode("utf-8")).hexdigest()


def run_with_timeout(con, sql, timeout_sec, max_rows=None):
    timed_out = threading.Event()

    def cancel():
        timed_out.set()
        try:
            con.interrupt()
        except Exception:
            pass

    timer = threading.Timer(timeout_sec, cancel)
    timer.start()
    t0 = time.perf_counter()
    try:
        cur = con.execute(sql)
        if max_rows is None:
            rows = cur.fetchall()
            n = len(rows)
        else:
            rows = []
            n = 0
            while True:
                batch = cur.fetchmany(10000)
                if not batch:
                    break
                n += len(batch)
                if rows is not None:
                    if n > max_rows:
                        rows = None
                    else:
                        rows.extend(batch)
        ms = round((time.perf_counter() - t0) * 1000)
        return {"ms": ms, "n": n, "rows": rows, "error": None, "timeout": False}
    except Exception as e:
        ms = round((time.perf_counter() - t0) * 1000)
        msg = str(e).splitlines()[0]
        is_to = timed_out.is_set() or "interrupt" in msg.lower()
        return {"ms": ms, "n": None, "rows": None, "error": msg, "timeout": is_to}
    finally:
        timer.cancel()


def append_summary(text: str):
    print(text)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as f:
            f.write(text + "\n")


# ---------------------------------------------------------------------------
# Contoso (SQLBI V2 Parquet, 50 queries)
# ---------------------------------------------------------------------------
def find_table(base: Path, name: str):
    for entry in sorted(base.iterdir()):
        if entry.name.lower() == f"{name}.parquet":
            return entry.resolve()
        if entry.is_dir() and entry.name.lower() == name:
            return entry.resolve()
    for entry in sorted(base.iterdir()):
        if entry.is_dir():
            found = find_table(entry, name)
            if found:
                return found
    return None


def load_sqlbi_queries():
    qpath = (DAX_SQL / "conformance" / "tools" / "sqlbi" / "queries.mjs").as_uri()
    out = subprocess.check_output(
        ["node", "--input-type=module", "-e", f"import {{ QUERIES }} from '{qpath}'; console.log(JSON.stringify(QUERIES))"],
        text=True,
    )
    return json.loads(out)


def run_contoso(args):
    pdir = Path(args.parquet_dir)
    table_paths = {}
    for t in SQLBI_TABLES:
        found = find_table(pdir, t)
        if not found:
            raise SystemExit(f"Could not find parquet for table {t!r} under {pdir}")
        table_paths[t] = found

    queries = load_sqlbi_queries()
    bim = (DAX_SQL / "conformance" / "tools" / "sqlbi" / "model.bim").resolve().as_posix()

    con = duckdb.connect(":memory:", config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD {sql_str(str(Path(args.ext).resolve()))}")
    for t, p in table_paths.items():
        spec = f"{p.as_posix()}/*.parquet" if p.is_dir() else p.as_posix()
        con.execute(f'CREATE VIEW "{t}" AS SELECT * FROM read_parquet({sql_str(spec)})')
    con.execute(f"CREATE SEMANTIC VIEW sqlbi FROM {sql_str(bim)}")

    def exec_suite(optimized: bool):
        con.execute(f"SET dax_sql_inline_keys = {'true' if optimized else 'false'}")
        con.execute("SET dax_sql_probe_local = false")
        con.execute("REFRESH SEMANTIC VIEW sqlbi")
        out = []
        for q in queries:
            ordered = bool(re.search(r"\bORDER\s+BY\b", q["dax"], re.IGNORECASE))
            sql = f"SELECT * FROM dax_query('sqlbi', {sql_str(q['dax'])})"
            r = run_with_timeout(con, sql, args.timeout)
            if r["error"]:
                outcome = "timeout" if r["timeout"] else "error"
                out.append({"id": q["id"], "group": q["group"], "ms": None, "rows": None, "outcome": outcome, "error": r["error"]})
                print(f"  [{'default' if optimized else 'off'}] {outcome} {q['id']}: {r['error']}", flush=True)
            else:
                h = digest_rows(r["rows"], ordered=ordered)
                sample = [[norm_cell(c) for c in row] for row in r["rows"][:3]]
                out.append({"id": q["id"], "group": q["group"], "ms": r["ms"], "rows": r["n"], "hash": h, "sample": sample, "outcome": "same"})
        return out

    def exec_hand():
        out = []
        for q in queries:
            ordered = bool(re.search(r"\bORDER\s+BY\b", q["dax"], re.IGNORECASE))
            sql = HAND_SQL.get(q["id"])
            if not sql:
                out.append({"id": q["id"], "group": q["group"], "ms": None, "rows": None, "outcome": "missing", "error": "no hand SQL"})
                continue
            r = run_with_timeout(con, sql, args.timeout)
            if r["error"]:
                outcome = "timeout" if r["timeout"] else "error"
                out.append({"id": q["id"], "group": q["group"], "ms": None, "rows": None, "outcome": outcome, "error": r["error"]})
                print(f"  [hand] {outcome} {q['id']}: {r['error']}", flush=True)
            else:
                h = digest_rows(r["rows"], ordered=ordered)
                sample = [[norm_cell(c) for c in row] for row in r["rows"][:3]]
                out.append({"id": q["id"], "group": q["group"], "ms": r["ms"], "rows": r["n"], "hash": h, "sample": sample, "outcome": "same"})
        return out

    # Warm OS page cache across all Parquet files before timing any suite.
    for t in SQLBI_TABLES:
        con.execute(f'SELECT COUNT(*) FROM "{t}"').fetchall()

    hand = exec_hand() if args.compare_hand else None
    plain = exec_suite(False)
    probed = exec_suite(True) if args.compare_probes else None
    con.close()

    plain_ok = [x for x in plain if x["outcome"] == "same"]
    plain_ms = [x["ms"] for x in plain_ok]
    plain_total = sum(plain_ms)

    lines = [
        f"### Contoso V2 ({args.size}) through `dax_sql` extension ({len(queries)} SQLBI queries)",
        "",
    ]
    hand_differ = 0
    if hand is not None:
        hand_ok = [x for x in hand if x["outcome"] == "same"]
        hand_ms = [x["ms"] for x in hand_ok]
        hand_total = sum(hand_ms)
        hand_by_id = {x["id"]: x for x in hand}
        for p in plain:
            h = hand_by_id[p["id"]]
            if p["outcome"] == "same" and h["outcome"] == "same" and (p["rows"] != h["rows"] or p["hash"] != h["hash"]):
                hand_differ += 1
                h["outcome"] = "differs"
                print(f"  [hand] DIFFERS {p['id']}: dax_rows={p['rows']} hand_rows={h['rows']} dax_sample={p.get('sample')} hand_sample={h.get('sample')}", flush=True)
        lines.append(
            f"- **Hand-written DuckDB SQL (floor):** {len(hand_ok)}/{len(queries)} passed, "
            f"total {hand_total / 1000:.2f} s, p50 {pct(hand_ms, 0.5)} ms, p90 {pct(hand_ms, 0.9)} ms, p99 {pct(hand_ms, 0.99)} ms"
            + (f" (**{hand_differ} differ!**)" if hand_differ else " (all 50/50 answers match `dax_sql`)")
        )
    lines.append(
        f"- **Data-aware OFF (`dax_sql_inline_keys = false`):** {len(plain_ok)}/{len(queries)} passed, "
        f"total {plain_total / 1000:.2f} s, p50 {pct(plain_ms, 0.5)} ms, p90 {pct(plain_ms, 0.9)} ms, p99 {pct(plain_ms, 0.99)} ms"
    )
    differ = 0
    if probed is not None:
        probed_ok = [x for x in probed if x["outcome"] == "same"]
        probed_ms = [x["ms"] for x in probed_ok]
        probed_total = sum(probed_ms)
        by_id = {x["id"]: x for x in probed}
        for p in plain:
            q = by_id[p["id"]]
            if p["outcome"] == "same" and q["outcome"] == "same" and (p["rows"] != q["rows"] or p["hash"] != q["hash"]):
                differ += 1
                q["outcome"] = "differs"
        ratio = f", **{probed_total / hand_total:.2f}x** hand floor" if hand is not None and hand_total > 0 else ""
        lines.append(
            f"- **Default (auto data-aware on Parquet views):** {len(probed_ok)}/{len(queries)} passed, "
            f"total {probed_total / 1000:.2f} s{ratio}, p50 {pct(probed_ms, 0.5)} ms, p90 {pct(probed_ms, 0.9)} ms, p99 {pct(probed_ms, 0.99)} ms"
            + (f" (**{differ} differ!**)" if differ else " (all answers match baseline)")
        )

    lines.append("")
    if hand is not None and probed is not None:
        lines += [
            "| query | group | rows | hand ms | plain ms | probed ms | probed/hand | status |",
            "|---|---|---|---|---|---|---|---|",
        ]
        by_id = {x["id"]: x for x in probed}
        hand_by_id = {x["id"]: x for x in hand}
        for p in plain:
            q = by_id[p["id"]]
            h = hand_by_id[p["id"]]
            ratio_s = f"{q['ms'] / h['ms']:.2f}x" if q["ms"] is not None and h["ms"] else ""
            if p["outcome"] == "same" and q["outcome"] == "same" and h["outcome"] == "same":
                status = "ok"
            else:
                status = f"hand:{h['outcome']} / plain:{p['outcome']} / probed:{q['outcome']}"
            lines.append(
                f"| `{p['id']}` | {p['group']} | {p['rows'] if p['rows'] is not None else ''} | "
                f"{h['ms'] if h['ms'] is not None else ''} | {p['ms'] if p['ms'] is not None else ''} | "
                f"{q['ms'] if q['ms'] is not None else ''} | {ratio_s} | {status} |"
            )
    elif probed is not None:
        lines += ["| query | group | rows | plain ms | probed ms | status |", "|---|---|---|---|---|---|"]
        by_id = {x["id"]: x for x in probed}
        for p in plain:
            q = by_id[p["id"]]
            status = "ok" if p["outcome"] == "same" and q["outcome"] == "same" else f"{p['outcome']} / {q['outcome']}"
            lines.append(
                f"| `{p['id']}` | {p['group']} | {p['rows'] if p['rows'] is not None else ''} | "
                f"{p['ms'] if p['ms'] is not None else ''} | {q['ms'] if q['ms'] is not None else ''} | {status} |"
            )
    else:
        lines += ["| query | group | rows | ms | status |", "|---|---|---|---|---|"]
        for p in plain:
            lines.append(
                f"| `{p['id']}` | {p['group']} | {p['rows'] if p['rows'] is not None else ''} | "
                f"{p['ms'] if p['ms'] is not None else ''} | {p['outcome']} |"
            )

    append_summary("\n".join(lines))
    if args.report:
        Path(args.report).write_text(json.dumps({"size": args.size, "hand": hand, "plain": plain, "probed": probed}, indent=2), encoding="utf-8")
    if differ or hand_differ or len(plain_ok) < len(queries):
        sys.exit(1)


# ---------------------------------------------------------------------------
# TPC-DS (Scale, SF1 / SF10)
# ---------------------------------------------------------------------------
def run_tpcds_prepare(args):
    db_path = Path(args.db)
    db_path.parent.mkdir(parents=True, exist_ok=True)
    for p in [db_path, Path(f"{db_path}.wal")]:
        if p.exists():
            p.unlink()

    t0 = time.perf_counter()
    con = duckdb.connect(str(db_path))
    con.execute("INSTALL tpcds; LOAD tpcds;")
    con.execute(f"ATTACH ':memory:' AS gen; USE gen; CALL dsdgen(sf = {float(args.sf)});")
    print(f"dsdgen sf={args.sf}: {time.perf_counter() - t0:.1f} s", flush=True)

    db_name = db_path.stem
    for name, sql in TPCDS_TABLES.items():
        con.execute(f'CREATE TABLE "{db_name}".main."{name}" AS {sql}')
        n = con.execute(f'SELECT count(*) FROM "{db_name}".main."{name}"').fetchone()[0]
        print(f"  {name}: {n:,} rows", flush=True)

    log_csv = (DAX_SQL / "conformance" / "models" / "tpcds" / "data" / "stg_tpcds_archive_log.csv").resolve().as_posix()
    con.execute(f'CREATE TABLE "{db_name}".main.stg_tpcds_archive_log AS SELECT * FROM read_csv({sql_str(log_csv)}, header = true)')
    con.execute(f'USE "{db_name}"; DETACH gen; CHECKPOINT;')
    con.close()
    print(f"{db_path} ready in {time.perf_counter() - t0:.1f} s", flush=True)


def load_tpcds_queries(grep_pattern=None):
    root = DAX_SQL / "conformance" / "queries" / "tpcds"
    rx = re.compile(grep_pattern) if grep_pattern else None
    queries = []
    for family_dir in sorted(p for p in root.iterdir() if p.is_dir()):
        for f in sorted(p for p in family_dir.iterdir() if p.suffix in (".dax", ".sql")):
            qid = f"{family_dir.name}/{f.stem}"
            if rx and not rx.search(qid):
                continue
            text = f.read_text(encoding="utf-8").replace("\r\n", "\n")
            queries.append({"id": qid, "is_sql": f.suffix == ".sql", "text": text})
    return queries


def run_tpcds(args):
    db_path = Path(args.db)
    if not db_path.exists():
        raise SystemExit(f"TPC-DS database not found: {db_path}")

    bim = (DAX_SQL / "conformance" / "models" / "tpcds" / "model.bim").resolve().as_posix()
    queries = load_tpcds_queries(args.grep)

    con = duckdb.connect(str(db_path), read_only=True, config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD {sql_str(str(Path(args.ext).resolve()))}")
    con.execute(f"CREATE SEMANTIC VIEW model FROM {sql_str(bim)}")
    con.execute(f"SET dax_sql_inline_keys = {'true' if args.probe_local else 'false'}")
    con.execute(f"SET dax_sql_probe_local = {'true' if args.probe_local else 'false'}")

    results = []
    t_all = time.perf_counter()
    for i, q in enumerate(queries, 1):
        rec = {"id": q["id"]}
        results.append(rec)
        if q["is_sql"]:
            r = run_with_timeout(con, q["text"], args.timeout, max_rows=args.max_rows)
            rec["ms"] = r["ms"]
            if r["error"]:
                if "DAX: " in r["error"]:
                    rec["daxError"] = r["error"].split("DAX: ", 1)[1]
                elif r["error"].startswith(("Not Implemented", "Binder Error", "Parser Error", "Catalog Error")):
                    rec["compileError"] = r["error"]
                else:
                    rec["error"] = r["error"]
            else:
                rec["rows"] = r["n"]
        else:
            eval_count = max(1, len(re.findall(r"(?mi)^\s*EVALUATE\b", q["text"])))
            total_ms = 0
            total_rows = 0
            for idx in range(eval_count):
                sql = f"SELECT * FROM dax_query('model', {sql_str(q['text'])}, {idx})"
                r = run_with_timeout(con, sql, args.timeout, max_rows=args.max_rows)
                total_ms += r["ms"]
                if r["error"]:
                    if "out of range" in r["error"] and idx > 0:
                        break
                    if "DAX: " in r["error"]:
                        rec["daxError"] = r["error"].split("DAX: ", 1)[1]
                    elif any(r["error"].startswith(p) for p in ("Not Implemented", "Binder Error", "Parser Error", "Catalog Error")):
                        rec["compileError"] = r["error"]
                    else:
                        rec["error"] = f"timeout ({args.timeout} s)" if r["timeout"] else r["error"]
                    break
                total_rows += r["n"] or 0
            rec["ms"] = total_ms
            if not any(k in rec for k in ("error", "compileError", "daxError")):
                rec["rows"] = total_rows
        if rec.get("ms", 0) > 2000 and not rec.get("error"):
            print(f"  slow {rec['id']}: {rec['ms']} ms", flush=True)
        if rec.get("error"):
            print(f"  error {rec['id']}: {rec['error']}", flush=True)
        if i % 100 == 0:
            print(f"  ... {i}/{len(queries)} ({time.perf_counter() - t_all:.0f} s)", flush=True)

    con.close()

    ran = [r for r in results if r.get("rows") is not None]
    ms_list = [r["ms"] for r in ran]
    total_s = sum(ms_list) / 1000.0
    compile_errs = [r for r in results if "compileError" in r]
    dax_errs = [r for r in results if "daxError" in r]
    run_errs = [r for r in results if "error" in r]

    lines = [
        f"### TPC-DS SF{args.sf} through `dax_sql` extension ({len(queries)} queries, probe_local={args.probe_local})",
        "",
        f"{len(ran)} ran in {total_s:.1f} s (p50 {pct(ms_list, 0.5)} ms, p90 {pct(ms_list, 0.9)} ms, "
        f"p99 {pct(ms_list, 0.99)} ms, max {max(ms_list) if ms_list else 0} ms); "
        f"{len(compile_errs)} refused by compiler, {len(run_errs)} failed/timed out, {len(dax_errs)} raised DAX error",
        "",
        "#### Slowest 25",
        "",
        "| query | ms | rows |",
        "|---|---|---|",
    ]
    for r in sorted(ran, key=lambda x: x["ms"], reverse=True)[:25]:
        lines.append(f"| `{r['id']}` | {r['ms']} | {r['rows']} |")

    if run_errs:
        lines += ["", "#### Errors / timeouts", "", "| query | ms | error |", "|---|---|---|"]
        for r in run_errs[:50]:
            err = r["error"].replace("|", "\\|")[:160]
            lines.append(f"| `{r['id']}` | {r.get('ms', '')} | {err} |")

    append_summary("\n".join(lines))
    if args.report:
        Path(args.report).write_text(json.dumps(results, indent=2), encoding="utf-8")
    if run_errs:
        sys.exit(1)


# ---------------------------------------------------------------------------
# Overhead (what a query costs beside running its SQL, over dax-sql's tiny contoso data)
# ---------------------------------------------------------------------------
OVERHEAD_TABLES = ["Sales", "Product", "Category", "Customer", "Date", "Returns", "CityTarget", "Staff"]
OVERHEAD_QUERIES = {
    "group": 'SELECT Product.Color, AGG(Orders) AS o, AGG("Sales Amount") AS a FROM contoso GROUP BY ALL ORDER BY ALL',
    "filter": (
        'SELECT Product.Color, AGG(Orders) AS o, AGG("Sales Amount") AS a, AGG(Quantity) AS q FROM contoso '
        "WHERE Category.Category = 'Bikes' GROUP BY ALL ORDER BY ALL"
    ),
}


def run_overhead(args):
    model = DAX_SQL / "conformance" / "models" / "contoso"
    data = (model / "data").resolve().as_posix()

    def timed(fn):
        t0 = time.perf_counter()
        out = fn()
        return (time.perf_counter() - t0) * 1000, out

    def repeated(fn):
        return round(statistics.median(timed(fn)[0] for _ in range(args.repeat)), 2)

    results = []
    differ = 0
    for source, kind, extra in [
        ("native tables", "TABLE", 0),
        ("file views", "VIEW", 0),
        (f"file views, {args.extra_views} more", "VIEW", args.extra_views),
    ]:
        con = duckdb.connect(":memory:", config={"allow_unsigned_extensions": "true"})
        con.execute(f"LOAD {sql_str(str(Path(args.ext).resolve()))}")
        for t in OVERHEAD_TABLES:
            con.execute(f"CREATE {kind} \"{t}\" AS SELECT * FROM read_csv({sql_str(f'{data}/{t}.csv')}, header = true)")
        con.execute("CREATE SCHEMA more")
        for i in range(extra):
            con.execute(f"CREATE VIEW more.v{i} AS SELECT * FROM read_csv({sql_str(f'{data}/Sales.csv')}, header = true)")
        con.execute(f"CREATE SEMANTIC VIEW contoso FROM {sql_str((model / 'model.bim').resolve().as_posix())}")
        for name, sql in OVERHEAD_QUERIES.items():
            first, expected = timed(lambda: con.execute(sql).fetchall())
            rec = {"source": source, "query": name, "first": round(first, 2)}
            rec["execute"] = repeated(lambda: con.execute(sql).fetchall())
            rec["compile"] = repeated(lambda: con.extract_statements(sql))
            rec["con_sql"] = repeated(lambda: con.sql(sql).fetchall())
            plain = con.execute("SELECT dax_sql_rewrite(?)", [sql]).fetchone()[0]
            rec["plain_sql"] = repeated(lambda: con.execute(plain).fetchall())
            answers = [digest_rows(r, True) for r in (expected, con.execute(sql).fetchall(), con.execute(plain).fetchall())]
            rec["same"] = len(set(answers)) == 1
            differ += not rec["same"]
            results.append(rec)
        con.close()

    lines = [
        f"### Per-query overhead (ms, median of {args.repeat} repeats)",
        "",
        "compile: parse and compile only; plain SQL: the baseline SQL, run without the extension's compile",
        "",
        "| tables | query | first | execute | compile | con.sql | plain SQL | rows |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for r in results:
        lines.append(
            f"| {r['source']} | {r['query']} | {r['first']} | {r['execute']} | {r['compile']} | {r['con_sql']} | "
            f"{r['plain_sql']} | {'same' if r['same'] else '**differ**'} |"
        )
    append_summary("\n".join(lines))
    if args.report:
        Path(args.report).write_text(json.dumps(results, indent=2), encoding="utf-8")
    if differ:
        sys.exit(1)


def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest="cmd", required=True)

    c = sub.add_parser("contoso")
    c.add_argument("--ext", required=True)
    c.add_argument("--parquet-dir", required=True)
    c.add_argument("--size", default="10m")
    c.add_argument("--timeout", type=int, default=120)
    c.add_argument("--report", default=None)
    c.add_argument("--no-compare-probes", dest="compare_probes", action="store_false", default=True)
    c.add_argument("--no-compare-hand", dest="compare_hand", action="store_false", default=True)

    tp = sub.add_parser("tpcds-prepare")
    tp.add_argument("--sf", default="1")
    tp.add_argument("--db", required=True)

    t = sub.add_parser("tpcds")
    t.add_argument("--ext", required=True)
    t.add_argument("--db", required=True)
    t.add_argument("--sf", default="1")
    t.add_argument("--timeout", type=int, default=120)
    t.add_argument("--max-rows", type=int, default=100000)
    t.add_argument("--grep", default=None)
    t.add_argument("--probe-local", action="store_true", default=False)
    t.add_argument("--report", default=None)

    o = sub.add_parser("overhead")
    o.add_argument("--ext", required=True)
    o.add_argument("--repeat", type=int, default=30)
    o.add_argument("--extra-views", type=int, default=200)
    o.add_argument("--report", default=None)

    args = p.parse_args()
    if args.cmd == "contoso":
        run_contoso(args)
    elif args.cmd == "tpcds-prepare":
        run_tpcds_prepare(args)
    elif args.cmd == "tpcds":
        run_tpcds(args)
    elif args.cmd == "overhead":
        run_overhead(args)


if __name__ == "__main__":
    main()
