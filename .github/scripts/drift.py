#!/usr/bin/env python3
"""Checks that the extension rewrites each query to the SQL dax-sql gives for it in Node
(drift.mjs): dax_sql_rewrite() in Python duckdb with the built extension, compared byte for byte.

    drift.py <dax_sql.duckdb_extension> <view>=<model file> ... -- <queries.sql> ...

The views are created here first: a Direct Lake one attaches its lakehouse under the catalog the
extension names (SHOW SEMANTIC VIEWS' tables_from says which). Each lakehouse's catalog goes to
drift.mjs, which the script runs, so the glue in Node names the same tables.

DRIFT_SETUP, when set, is SQL run first (the Azure secret a Direct Lake view needs).
"""
import json
import os
import re
import subprocess
import sys

import duckdb

# One lakehouse in tables_from: "<catalog> (<workspace>/<item>[; no name in Fabric: ...])"
LAKEHOUSE = re.compile(r"([^\s,()]+) \(([^/()]+)/([^;()]+)(?:; no name in Fabric: [^)]*)?\)")


def main():
    extension, args = sys.argv[1], sys.argv[2:]
    split = args.index("--")
    views, files = args[:split], args[split + 1:]
    con = duckdb.connect(":memory:", config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD '{extension}'")
    if os.environ.get("DRIFT_SETUP"):
        con.execute(os.environ["DRIFT_SETUP"])
    for v in views:
        name, path = v.split("=", 1)
        con.execute(f"CREATE SEMANTIC VIEW {name} FROM '{path}'")
    catalogs = {}
    for v in views:
        name = v.split("=", 1)[0]
        tables_from, data_as_of = con.execute(
            "SELECT tables_from, data_as_of FROM (SHOW SEMANTIC VIEWS) WHERE view_name = ?", [name]
        ).fetchone()
        print(f"{name}: {tables_from}; {data_as_of}")
        if tables_from.startswith("OneLake "):
            for catalog, _, item in LAKEHOUSE.findall(tables_from[len("OneLake "):]):
                catalogs[item] = catalog
    with open("drift_catalogs.json", "w", encoding="utf-8") as f:
        json.dump(catalogs, f)
    subprocess.run(["node", os.path.join(os.path.dirname(__file__), "drift.mjs"), "drift.json",
                    "--catalogs", "drift_catalogs.json", *views, "--", *files], check=True)
    expected = json.loads(open("drift.json", encoding="utf-8").read())
    drifted = 0
    for item in expected:
        got = con.execute("SELECT dax_sql_rewrite(?)", [item["query"]]).fetchone()[0]
        if got != item["sql"]:
            drifted += 1
            print(f"DRIFT\n{item['query']}\n--- dax-sql in Node:\n{item['sql']}\n--- the extension:\n{got}\n", flush=True)
    print(f"{len(expected) - drifted} of {len(expected)} queries rewritten as dax-sql rewrites them")
    sys.exit(1 if drifted else 0)


if __name__ == "__main__":
    main()
