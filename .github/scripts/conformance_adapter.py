#!/usr/bin/env python3
"""dax-sql conformance adapter backed by the dax_sql DuckDB extension.

Implements dax-sql's conformance/CONTRACT.md protocol so conformance/runner/run.mjs
can run all ~8,436 Power BI conformance queries directly through dax_sql.duckdb_extension:

    python .github/scripts/conformance_adapter.py <dax_sql.duckdb_extension> <request.json>
"""
import datetime
import decimal
import json
import math
import os
import re
import sys
import time
from pathlib import Path

import duckdb

ORACLE_USER = "oracle@dax-sql.invalid"
ORACLE_OBJECT_ID = "00000000-0000-0000-0000-000000000000"

DUCK_TYPE = {
    "int64": "BIGINT",
    "double": "DOUBLE",
    "decimal": "DECIMAL(18,4)",
    "string": "VARCHAR",
    "boolean": "BOOLEAN",
}


def sql_str(s: str) -> str:
    return "'" + s.replace("'", "''") + "'"


def ident(s: str) -> str:
    return '"' + s.replace('"', '""') + '"'


def head_text(path: Path) -> str:
    with open(path, "rb") as f:
        return f.read(1 << 20).decode("utf-8", errors="replace")


def norm_val(v):
    if v is None:
        return None
    if isinstance(v, bool):
        return v
    if isinstance(v, int):
        return v
    if isinstance(v, decimal.Decimal):
        v = float(v)
    if isinstance(v, float):
        if math.isnan(v):
            return "NaN"
        if math.isinf(v):
            return "Infinity" if v > 0 else "-Infinity"
        return v
    if isinstance(v, datetime.datetime):
        d = f"{v.year:04d}-{v.month:02d}-{v.day:02d}"
        if v.hour == 0 and v.minute == 0 and v.second == 0 and v.microsecond == 0:
            return d
        return f"{d} {v.hour:02d}:{v.minute:02d}:{v.second:02d}"
    if isinstance(v, datetime.date):
        return f"{v.year:04d}-{v.month:02d}-{v.day:02d}"
    return v


def load_database(ext_path: str, model_path: str, data_dir: str):
    bim = json.loads(Path(model_path).read_text(encoding="utf-8"))
    con = duckdb.connect(":memory:", config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD {sql_str(ext_path)}")

    for t in bim["model"]["tables"]:
        parts = t.get("partitions") or []
        src = parts[0].get("source") if parts else None
        if not src or src.get("type") != "entity":
            continue
        entity = src["entityName"]
        csv_path = Path(data_dir) / f"{entity}.csv"
        if not csv_path.exists():
            raise RuntimeError(f"no data for {t['name']}: {csv_path}")
        sample = head_text(csv_path)
        has_time = bool(re.search(r"\d{4}-\d\d-\d\d[ T]\d", sample))
        cols = [c for c in t.get("columns", []) if not c.get("type") or c.get("type") == "data"]
        col_defs = []
        for c in cols:
            dt = c.get("dataType")
            if dt == "dateTime":
                duck_t = "TIMESTAMP" if has_time else "DATE"
            else:
                duck_t = DUCK_TYPE.get(dt, "VARCHAR")
            col_defs.append(f"{sql_str(c.get('sourceColumn') or c['name'])}: {sql_str(duck_t)}")
        columns_sql = "{" + ", ".join(col_defs) + "}"
        con.execute(
            f"CREATE TABLE {ident(entity)} AS SELECT * FROM read_csv({sql_str(csv_path.as_posix())}, "
            f"header = true, columns = {columns_sql}, nullstr = '', allow_quoted_nulls = false, "
            f"quote = '\"', escape = '\"')"
        )

    con.execute(f"CREATE SEMANTIC VIEW model FROM {sql_str(Path(model_path).as_posix())}")

    trailing = {}
    if os.environ.get("DAXSQL_TRIM") != "0":
        info = json.loads(con.execute("SELECT dax_sql_trailing_spaces_sql('model')").fetchone()[0])
        if info.get("columns"):
            row = con.execute(info["sql"]).fetchone()
            for col, flag in zip(info["columns"], row):
                if flag is True:
                    trailing[col["key"]] = True

    return {"con": con, "trailing": trailing}


def main():
    if len(sys.argv) != 3:
        sys.stderr.write("usage: conformance_adapter.py <extension> <request.json>\n")
        sys.exit(2)
    ext_path = str(Path(sys.argv[1]).resolve())
    request = json.loads(Path(sys.argv[2]).read_text(encoding="utf-8"))
    times_file = os.environ.get("DAXSQL_TIMES")
    times = []
    dbs = {}

    for q in request["queries"]:
        qid = q["id"]
        try:
            key = f"{q['model']}|{q['data']}"
            if key not in dbs:
                dbs[key] = load_database(ext_path, q["model"], q["data"])
            db = dbs[key]
            con = db["con"]

            opts = {
                "columnNames": "dax",
                "user": ORACLE_USER,
                "userObjectId": ORACLE_OBJECT_ID,
            }
            if q.get("roles"):
                opts["roles"] = q["roles"]
            if db["trailing"]:
                opts["trailingSpaces"] = db["trailing"]
            opts_json = json.dumps(opts, separators=(",", ":"))

            dax = q["dax"]
            eval_hints = len(re.findall(r"(?mi)^\s*EVALUATE\b", dax))
            max_idx = max(1, eval_hints)
            results = []
            idx = 0
            while idx < max_idx:
                sql = f"SELECT * FROM dax_query('model', {sql_str(dax)}, {idx}, {sql_str(opts_json)})"
                t0 = time.perf_counter()
                try:
                    cur = con.execute(sql)
                    raw_rows = cur.fetchall()
                    cols = [d[0] for d in cur.description]
                except duckdb.Error as e:
                    msg = str(e).splitlines()[0]
                    if idx > 0 and "statement index" in msg and "out of range" in msg:
                        break
                    raise
                ms = round((time.perf_counter() - t0) * 1000)
                if times_file:
                    times.append({"id": qid, "ms": ms})
                rows = [[norm_val(v) for v in r] for r in raw_rows]
                results.append({"columns": cols, "rows": rows})
                idx += 1

            if len(results) == 1:
                ans = {"id": qid, "columns": results[0]["columns"], "rows": results[0]["rows"]}
            else:
                ans = {"id": qid, "results": results}
        except Exception as e:
            msg = str(e).splitlines()[0]
            ans = {"id": qid, "error": msg}

        sys.stdout.write(json.dumps(ans, separators=(",", ":")) + "\n")
        sys.stdout.flush()

    if times_file:
        times.sort(key=lambda x: x["ms"], reverse=True)
        Path(times_file).write_text(json.dumps(times, indent=1), encoding="utf-8")


if __name__ == "__main__":
    main()
