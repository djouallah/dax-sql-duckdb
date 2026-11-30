#!/usr/bin/env bash
# A laptop user in the DuckDB CLI, signed in with `az login` only: no token pasted, no AZURE_*
# variable. The Direct Lake nem model from the lakehouse, read through a credential_chain secret
# as the README writes it (no chain named) and one naming CHAIN 'cli'; queries, a PIVOT, a warm
# query that asks OneLake nothing, REFRESH, CREATE OR REPLACE and DROP, a persistent secret and a
# database file reopened in a new process (the frame kept from the last one). Run by the Test
# workflow after azure/login:
#
#     EXT=<dax_sql.duckdb_extension> WS_ID=... LH_ID=... test/cli/az_login.sh
#
# Each case runs whatever failed before it; the run fails at the end, listing what failed.
set -uo pipefail
DUCKDB=${DUCKDB:-./cli/duckdb}
W=$(mktemp -d)
# a HOME of its own (no kept check from another step), the Azure CLI's sign-in where it was
export AZURE_CONFIG_DIR=${AZURE_CONFIG_DIR:-$HOME/.azure}
export HOME=$W
FAILED=()
BIM="abfss://$WS_ID@onelake.dfs.fabric.microsoft.com/$LH_ID/Files/dax_sql_test/nem.bim"
Q='SELECT dim_region.Region, AGG("Registered units") AS units, round(AGG("Generation MWh"), 6) AS mwh FROM nem GROUP BY ALL ORDER BY ALL'
P='WITH z AS (SELECT dim_calendar.year AS year, dim_duid.State AS state, AGG("Generation MWh") AS mwh FROM nem GROUP BY ALL) PIVOT z ON year USING max(mwh) GROUP BY state ORDER BY state'
ONELAKE="SELECT CASE WHEN tables_from LIKE 'OneLake %' AND data_as_of LIKE 'snapshots of %' THEN 'reads OneLake, pinned' ELSE error('not pinned on OneLake: ' || tables_from || ' / ' || data_as_of) END FROM (SHOW SEMANTIC VIEWS) WHERE view_name = 'nem'"
WARM="SELECT CASE WHEN count(*) FILTER (WHERE type = 'HTTP') + count(*) FILTER (WHERE type = 'FileSystem' AND message LIKE '%\"op\":\"READ\"%' AND message LIKE '%abfss%') = 0 THEN 'warm: nothing asked of OneLake' ELSE error('a warm query went back to OneLake: ' || count(*) FILTER (WHERE type = 'HTTP') || ' HTTP requests') END FROM duckdb_logs"

az account show --query "{tenant:tenantId, user:user.type}" -o tsv || { echo "not signed in with az"; exit 1; }
duck() { "$DUCKDB" -unsigned -bail -csv -c "LOAD '$EXT'" "$@"; }
case_() {
  local name=$1
  shift
  echo "=== $name"
  local t0=$(date +%s%3N)
  if "$@"; then echo "ok   $name ($(( $(date +%s%3N) - t0 )) ms)"; else echo "FAIL $name"; FAILED+=("$name"); fi
}

# The README's secret: no chain named
readme() {
  duck -c "CREATE OR REPLACE SECRET onelake (TYPE azure, PROVIDER credential_chain)"     -c "CREATE OR REPLACE SEMANTIC VIEW nem FROM '$BIM'" -c "$ONELAKE"     -c "SELECT view_name, tables_from, data_as_of FROM (SHOW SEMANTIC VIEWS)"     -c ".output $W/readme.csv" -c "$Q" -c ".output" && cat "$W/readme.csv" && [ "$(wc -l < "$W/readme.csv")" -gt 4 ]
}
case_ "the README's secret (no chain named)" readme

# CHAIN 'cli': the same rows as the README's secret
cli() {
  duck -c "CREATE SECRET onelake (TYPE azure, PROVIDER credential_chain, CHAIN 'cli')"     -c "CREATE SEMANTIC VIEW nem FROM '$BIM'" -c "$ONELAKE"     -c ".output $W/cli.csv" -c "$Q" -c ".output" && diff "$W/readme.csv" "$W/cli.csv"
}
case_ "CHAIN 'cli', the same rows" cli

# A session: queries, a PIVOT, the same again warm, REFRESH, CREATE OR REPLACE, DROP
session() {
  duck -c "CREATE SECRET onelake (TYPE azure, PROVIDER credential_chain, CHAIN 'cli')" \
    -c "CREATE SEMANTIC VIEW nem FROM '$BIM'" -c "$ONELAKE" \
    -c "$Q" -c "$P" \
    -c "CALL enable_logging(level = 'trace', storage = 'memory')" \
    -c "$Q" -c "$P" -c "$WARM" -c "CALL disable_logging()" \
    -c "REFRESH SEMANTIC VIEW nem" -c "$ONELAKE" -c "$Q" \
    -c "CREATE OR REPLACE SEMANTIC VIEW nem FROM '$BIM'" -c "$ONELAKE" \
    -c "DROP SEMANTIC VIEW nem" \
    -c "SELECT CASE WHEN count(*) = 0 THEN 'dropped' ELSE error('still there') END FROM (SHOW SEMANTIC VIEWS)"
}
case_ "a session: query, PIVOT, warm, REFRESH, replace, drop" session

# A persistent secret and a database file: a new process opens it, the view and its frame kept
persist() {
  rm -rf "$W/.duckdb/dax_sql/checks"
  "$DUCKDB" -unsigned -bail -csv "$W/nem.duckdb" -c "LOAD '$EXT'"     -c "CREATE OR REPLACE PERSISTENT SECRET onelake_az (TYPE azure, PROVIDER credential_chain, CHAIN 'cli')"     -c "CREATE SEMANTIC VIEW nem FROM '$BIM'" -c "$ONELAKE" -c ".output $W/p1.csv" -c "$Q" -c ".output" || return 1
  "$DUCKDB" -unsigned -bail -csv "$W/nem.duckdb" -c "LOAD '$EXT'"     -c "SELECT view_name, data_as_of FROM (SHOW SEMANTIC VIEWS)"     -c "SELECT CASE WHEN data_as_of LIKE '%the frame kept from the last one%' THEN 'the frame kept' ELSE error('not kept: ' || data_as_of) END FROM (SHOW SEMANTIC VIEWS) WHERE view_name = 'nem'"     -c ".output $W/p2.csv" -c "$Q" -c ".output" || return 1
  diff "$W/p1.csv" "$W/p2.csv"
}
case_ "a database file reopened: the view and its frame kept" persist

# A process of its own per CREATE: the second is served from the kept check
again() {
  duck -c "CREATE SECRET onelake (TYPE azure, PROVIDER credential_chain, CHAIN 'cli')" \
    -c "CREATE SEMANTIC VIEW nem FROM '$BIM'" \
    -c "SELECT CASE WHEN data_as_of LIKE '%the frame kept from the last one%' THEN 'the frame kept' ELSE error('not kept: ' || data_as_of) END FROM (SHOW SEMANTIC VIEWS) WHERE view_name = 'nem'"
}
case_ "CREATE in a new process: the frame kept" again

rm -rf "$W"
if [ ${#FAILED[@]} -gt 0 ]; then
  printf '\n%d failed:\n' "${#FAILED[@]}"
  printf '  %s\n' "${FAILED[@]}"
  exit 1
fi
echo "all passed"
