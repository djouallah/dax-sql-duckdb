#!/usr/bin/env python3
"""REFRESH SEMANTIC VIEW over real OneLake when the data moved since the kept check, from the
duckdb Python client. The kept check (~/.duckdb/dax_sql/checks/<key>.json) is the only thing
edited: each scenario starts from the full check's file, made to say the tables were at other
snapshots, and runs in a process of its own with a HOME of its own. REFRESH then reads each
table's history, hands dax-sql's factsCheck what changed (same / appended / kept / other) and runs
the statement it writes. Whatever it settles or checks again, its answers must be the full
check's on the same snapshots, and the view's rows the same.

    STORAGE_TOKEN=... WS_ID=... LH_ID=... python test/integrations/refresh_incremental.py <dax_sql.duckdb_extension>

Scenarios:
  full         no kept check: the data checked in full (the reference)
  kept         the kept check as it was: CREATE in a new process reads it, nothing checked
  moved        every table with an earlier snapshot is said to have been at it (appended rows
               read by their added files, anything else checked again)
  unknown      every table said to be at a snapshot it never had: everything checked again
  corrupt      the kept file is not JSON: checked in full, no error
  empty        the kept file is empty: checked in full, no error
  old version  the kept file of another version: checked in full

Each scenario runs whatever failed before it; the run fails at the end, listing what failed.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

EXT = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else None
WS, LH = os.environ.get("WS_ID"), os.environ.get("LH_ID")
TOKEN = os.environ.get("STORAGE_TOKEN")
BIM = f"abfss://{WS}@onelake.dfs.fabric.microsoft.com/{LH}/Files/dax_sql_test/nem.bim"
ICEBERG = "https://onelake.table.fabric.microsoft.com/iceberg"
QUERY = 'SELECT dim_region.Region, AGG("Registered units") AS units, round(AGG("Generation MWh"), 6) AS mwh FROM nem GROUP BY ALL ORDER BY ALL'
FAILED = []


def check(name, ok, detail=""):
    print(f"{'ok  ' if ok else 'FAIL'} {name}{'' if ok else ' ' + detail}")
    if not ok:
        FAILED.append(name)
    return ok


def child():
    """A process of its own: the statements on stdin (JSON), each one's rows on stdout (JSON)."""
    import duckdb

    sqls = json.load(sys.stdin)
    con = duckdb.connect(config={"allow_unsigned_extensions": "true"})
    out = []
    for s in sqls:
        # execute runs it once (a relation's fetchall would run it again: a REFRESH twice)
        con.execute(s)
        try:
            out.append([list(map(str, r)) for r in con.fetchall()])
        except duckdb.Error:
            out.append([])
    print(json.dumps(out))


def run(home, *sqls):
    """The statements in a new process whose HOME is `home`; their rows, or raises with stderr."""
    setup = [f"LOAD '{EXT}'", f"CREATE SECRET onelake (TYPE azure, PROVIDER access_token, ACCESS_TOKEN '{TOKEN}')"]
    env = {**os.environ, "HOME": home, "USERPROFILE": home}
    p = subprocess.run(
        [sys.executable, os.path.abspath(__file__), "--child"],
        input=json.dumps(setup + list(sqls)),
        capture_output=True,
        text=True,
        env=env,
        timeout=900,
    )
    if p.returncode:
        raise RuntimeError(p.stderr.strip().splitlines()[-1] if p.stderr.strip() else f"exit {p.returncode}")
    return json.loads(p.stdout.strip().splitlines()[-1])[len(setup) :]


def checks_dir(home):
    return os.path.join(home, ".duckdb", "dax_sql", "checks")


def kept_file(home):
    d = checks_dir(home)
    files = [f for f in os.listdir(d) if f.endswith(".json")] if os.path.isdir(d) else []
    return os.path.join(d, files[0]) if len(files) == 1 else None


def facts(rows):
    f = json.loads(rows[0][0])
    return f["pins"], f.get("orphans", {}), f.get("trailingSpaces", {})


VIEW = ["CREATE SEMANTIC VIEW nem FROM '" + BIM + "'"]
SHOW = "SELECT data_as_of FROM (SHOW SEMANTIC VIEWS) WHERE view_name = 'nem'"
FACTS = "SELECT dax_sql_facts('nem')"


def main():
    root = tempfile.mkdtemp(prefix="dax_sql_refresh_")
    home = lambda n: os.makedirs(os.path.join(root, n), exist_ok=True) or os.path.join(root, n)

    # full: the reference answers and rows, and the kept check it leaves
    h = home("full")
    _, shown, f, rows = run(h, *VIEW, SHOW, FACTS, QUERY)
    pins, orphans, spaces = facts(f)
    print(f"full: {shown[0][0]}")
    if not check("full: pinned and checked", pins and orphans and "relationships checked" in shown[0][0], shown[0][0]):
        return
    ref = kept_file(h)
    if not check("full: the kept check is written", ref and os.path.getsize(ref) > 0):
        return
    base = json.load(open(ref, encoding="utf-8"))
    check(
        "full: the kept check holds every answer",
        base["orphans"] == orphans
        and {k for k, v in base["trailingSpaces"].items() if v} == {k for k, v in spaces.items() if v},
    )

    def scenario(name, edit, expect):
        """The kept check `edit`ed (a dict to write, or text), then CREATE and REFRESH in a new process."""
        h = home(name)
        os.makedirs(checks_dir(h), exist_ok=True)
        path = os.path.join(checks_dir(h), os.path.basename(ref))
        with open(path, "w", encoding="utf-8") as out:
            out.write(edit if isinstance(edit, str) else json.dumps(edit))
        try:
            created, refreshed, after, f2, rows2 = (
                run(h, *VIEW, SHOW, "REFRESH SEMANTIC VIEW nem", SHOW, FACTS, QUERY)[0:1]
                + run(h, *VIEW, "REFRESH SEMANTIC VIEW nem", SHOW, FACTS, QUERY)[1:]
            )
        except RuntimeError as e:
            return check(name, False, f"failed: {e}")
        p2, o2, s2 = facts(f2)
        print(f"{name}: created: {created[0][0] if created else ''}")
        print(f"{name}: refreshed: {after[0][0]}")
        check(f"{name}: {expect[0]}", expect[1](created[0][0] if created else "", after[0][0]), after[0][0])
        if p2 != pins:
            print(f"{name}: the lakehouse moved meanwhile ({p2} vs {pins}): answers not compared")
            return
        check(
            f"{name}: the full check's answers",
            (o2, {k for k, v in s2.items() if v}) == (orphans, {k for k, v in spaces.items() if v}),
            f"orphans {o2} vs {orphans}; trailing spaces {s2} vs {spaces}",
        )
        check(f"{name}: the same rows", rows2 == rows)
        k = kept_file(h)
        check(
            f"{name}: the kept check rewritten at the new snapshots",
            k and json.load(open(k, encoding="utf-8"))["tables"] == base["tables"],
        )

    rechecked = lambda c, a: "checked again: " in a or "every answer kept from the last check" in a
    # kept: CREATE takes the kept frame, REFRESH finds nothing moved
    scenario(
        "kept",
        base,
        (
            "CREATE kept the frame, REFRESH checked against it",
            lambda c, a: "the frame kept from the last one" in c and rechecked(c, a),
        ),
    )

    # moved: each table with an earlier snapshot said to have been at it
    attach = f"ATTACH '{WS}/{LH}' AS ol (TYPE iceberg, URI '{ICEBERG}', TOKEN '{TOKEN}', ACCESS_DELEGATION_MODE 'none')"
    listed = run(
        home("snapshots"),
        attach,
        "SELECT lower(table_name), schema_name, table_name FROM duckdb_tables() WHERE database_name = 'ol'",
    )[1]
    where = {t: (sch, n) for t, sch, n in listed}
    asked = [t for t in base["tables"] if t in where]
    earlier = run(
        home("snapshots"),
        attach,
        *[
            f"SELECT snapshot_id, sequence_number, operation FROM iceberg_snapshots('ol.\"{where[t][0]}\".\"{where[t][1]}\"') "
            f"WHERE sequence_number < {base['tables'][t]['q']} ORDER BY sequence_number DESC LIMIT 1"
            for t in asked
        ],
    )[1:]
    counts = run(
        home("snapshots"),
        attach,
        *[f"SELECT count(*) FROM iceberg_snapshots('ol.\"{where[t][0]}\".\"{where[t][1]}\"')" for t in asked],
    )[1:]
    print(
        f"moved: {len(listed)} lakehouse tables, {len(asked)} of the view's found; snapshots each: "
        + ", ".join(f"{t} {c[0][0]}" for t, c in zip(asked, counts))
    )
    moved = json.loads(json.dumps(base))
    said = []
    for t, snaps in zip(asked, earlier):
        if snaps:
            moved["tables"][t] = {"s": snaps[0][0], "q": snaps[0][1]}
            said.append(t)
    print(
        f"moved: {len(said)} of {len(base['tables'])} tables said to be one snapshot back: {', '.join(said) or 'none'}"
    )
    if said:
        scenario("moved", moved, ("REFRESH checked only what the moved tables can change", rechecked))
    else:
        print("moved: no table has an earlier snapshot; skipped")

    # unknown: a snapshot no table ever had
    unknown = json.loads(json.dumps(base))
    for t in unknown["tables"]:
        unknown["tables"][t] = {"s": "1", "q": "0"}
    scenario("unknown", unknown, ("REFRESH checked every table again", lambda c, a: "checked again: " in a))

    # corrupt and empty files: no kept frame, a full check, no error
    full_again = ("no kept frame: checked in full", lambda c, a: "kept" not in c and "relationships checked" in a)
    scenario("corrupt", "{not json", full_again)
    scenario("empty", "", full_again)
    # an old version of the file
    scenario("old version", {**base, "v": 0}, full_again)

    shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--child"]:
        child()
        sys.exit(0)
    try:
        main()
    except Exception as e:  # noqa: BLE001
        check("the run", False, repr(e))
    if FAILED:
        print(f"\n{len(FAILED)} failed: {', '.join(FAILED)}")
        sys.exit(1)
    print("\nall passed")
