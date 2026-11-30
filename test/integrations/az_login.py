#!/usr/bin/env python3
"""A laptop user in Python, signed in with `az login` only (no token pasted, no AZURE_* variable):
the README's code as written, over the Direct Lake nem model from the lakehouse. Every statement is
con.execute(...) or con.sql(...), as a user writes them. Run by the Test workflow after azure/login:

    WS_ID=... LH_ID=... python test/integrations/az_login.py <dax_sql.duckdb_extension>

Each scenario runs whatever failed before it; the run fails at the end, listing what failed.
"""
import os
import sys
import tempfile
import time
import traceback

# a HOME of its own (nothing left from another step), the Azure CLI's sign-in where it was
os.environ.setdefault("AZURE_CONFIG_DIR", os.path.join(os.path.expanduser("~"), ".azure"))
HOME = tempfile.mkdtemp(prefix="dax_sql_az_")
os.environ["HOME"] = HOME

import duckdb  # noqa: E402

EXT = os.path.abspath(sys.argv[1])
WS, LH = os.environ["WS_ID"], os.environ["LH_ID"]
BIM = f"abfss://{WS}@onelake.dfs.fabric.microsoft.com/{LH}/Files/dax_sql_test/nem.bim"
README_QUERY = """
WITH g AS (
    SELECT dim_region.State AS state, dim_calendar.year AS year, AGG("Generation MWh") AS mwh
    FROM nem
    GROUP BY ALL
)
SELECT state, year, round(mwh) AS mwh,
       round(100 * mwh / sum(mwh) OVER (PARTITION BY year), 1) AS pct_of_year
FROM g
ORDER BY year, state
"""
FAILED = []


def check(name, ok, detail=""):
    print(f"{'ok  ' if ok else 'FAIL'} {name}{'' if ok else ' ' + str(detail)}")
    if not ok:
        FAILED.append(name)
    return ok


def scenario(fn):
    t0 = time.time()
    try:
        fn()
    except Exception as e:  # noqa: BLE001
        traceback.print_exc()
        check(fn.__name__, False, repr(e))
    print(f"     {fn.__name__}: {time.time() - t0:.1f} s")
    return fn


def connect(path=":memory:"):
    con = duckdb.connect(path, config={"allow_unsigned_extensions": "true"})
    con.execute(f"LOAD '{EXT}'")
    return con


def shown(con):
    return con.execute("SELECT tables_from, data_as_of FROM (SHOW SEMANTIC VIEWS) WHERE view_name = 'nem'").fetchall()[
        0
    ]


REF = {}


@scenario
def readme():
    con = connect()
    con.execute("CREATE OR REPLACE SECRET onelake (TYPE azure, PROVIDER credential_chain)")
    con.execute(f"CREATE OR REPLACE SEMANTIC VIEW nem FROM '{BIM}'").fetchall()
    where, asof = shown(con)
    print(f"     {where}\n     {asof}")
    check("readme: reads OneLake", where.startswith("OneLake "), where)
    check("readme: current data, kept for the session", asof.startswith("current data, kept for the session"), asof)
    d = con.execute("DESCRIBE nem").fetchdf()
    check("readme: DESCRIBE lists the model", len(d) > 10, len(d))
    df = con.execute(README_QUERY).fetchdf()
    check("readme: the README's query has rows", len(df) > 0, len(df))
    REF["rows"] = df.to_dict("records")
    con.sql(README_QUERY).show()
    con.close()


@scenario
def warm_and_refresh():
    con = connect()
    con.sql("CREATE SECRET onelake (TYPE azure, PROVIDER credential_chain, CHAIN 'cli')")
    con.sql(f"CREATE SEMANTIC VIEW nem FROM '{BIM}'")
    first = con.sql(README_QUERY).fetchall()
    con.sql("CALL enable_logging(level = 'trace', storage = 'memory')")
    t0 = time.time()
    again = con.sql(README_QUERY).fetchall()
    warm = time.time() - t0
    asked = con.execute(
        "SELECT count(*) FILTER (WHERE type = 'HTTP') + count(*) FILTER (WHERE type = 'FileSystem' "
        "AND message LIKE '%\"op\":\"READ\"%' AND message LIKE '%abfss%') FROM duckdb_logs"
    ).fetchall()[0][0]
    con.sql("CALL disable_logging()")
    check("warm: the same rows", first == again)
    check(f"warm: nothing asked of OneLake ({warm * 1000:.0f} ms)", asked == 0, f"{asked} requests")
    refreshed = con.execute("REFRESH SEMANTIC VIEW nem").fetchall()
    print(f"     REFRESH: {refreshed}")
    check("refresh: the view's row", len(refreshed) == 1 and refreshed[0][0] == "nem", refreshed)
    where, asof = shown(con)
    check("refresh: still on OneLake", where.startswith("OneLake ") and asof.startswith("current data"), asof)
    check("refresh: the query has rows", len(con.sql(README_QUERY).fetchall()) > 0)
    con.close()


@scenario
def two_connections():
    # a notebook that makes a second connection: its own views, the same answers
    a, b = connect(), connect()
    for con in (a, b):
        con.sql("CREATE OR REPLACE SECRET onelake (TYPE azure, PROVIDER credential_chain)")
        con.sql(f"CREATE OR REPLACE SEMANTIC VIEW nem FROM '{BIM}'")
    check("two connections: the same rows", a.sql(README_QUERY).fetchall() == b.sql(README_QUERY).fetchall())
    a.sql("DROP SEMANTIC VIEW nem")
    check(
        "two connections: a DROP is its connection's",
        b.execute("SELECT count(*) FROM (SHOW SEMANTIC VIEWS)").fetchall()[0][0] == 1,
    )
    a.close()
    b.close()


@scenario
def database_file():
    path = os.path.join(HOME, "nem.duckdb")
    con = connect(path)
    con.sql("CREATE OR REPLACE PERSISTENT SECRET onelake_az (TYPE azure, PROVIDER credential_chain, CHAIN 'cli')")
    con.sql(f"CREATE OR REPLACE SEMANTIC VIEW nem FROM '{BIM}'")
    rows = con.sql(README_QUERY).fetchall()
    con.close()
    con = connect(path)
    where, asof = shown(con)
    print(f"     reopened: {asof}")
    check("database file: the view is there, on OneLake", where.startswith("OneLake "), where)
    check("database file: its lakehouse attached again", asof.startswith("current data, kept for the session"), asof)
    check("database file: the same rows", con.sql(README_QUERY).fetchall() == rows)
    con.close()


@scenario
def pandas_and_arrow():
    con = connect()
    con.sql("CREATE OR REPLACE SECRET onelake (TYPE azure, PROVIDER credential_chain)")
    con.sql(f"CREATE OR REPLACE SEMANTIC VIEW nem FROM '{BIM}'")
    q = 'SELECT dim_region.Region, AGG("Registered units") AS units FROM nem GROUP BY ALL ORDER BY ALL'
    df = con.sql(q).df()
    tbl = con.sql(q).fetch_arrow_table()
    check("pandas and arrow: the same rows", {k: list(v) for k, v in df.to_dict("list").items()} == tbl.to_pydict())
    # a DataFrame joined to a model query, as notebooks do
    targets = df.assign(target=df["units"] * 2)  # noqa: F841
    joined = con.sql(
        'SELECT t.Region, t.target, m.units FROM targets t JOIN (SELECT dim_region.Region, AGG("Registered units") AS units FROM nem GROUP BY ALL) m USING (Region)'
    ).fetchall()
    check("pandas: a DataFrame joined to a model query", len(joined) == len(df), len(joined))
    con.close()


if FAILED:
    print(f"\n{len(FAILED)} failed: {', '.join(FAILED)}")
    sys.exit(1)
print("\nall passed")
