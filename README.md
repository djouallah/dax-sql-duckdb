# dax_sql, a DuckDB extension

`dax_sql` makes a Fabric semantic view, an Apache Ossie YAML, a semantic view in DuckDB, queried
in plain SQL. Its measures are compiled to DuckDB SQL by
[dax-sql](https://github.com/djouallah/dax-sql), embedded in the extension.

Each expression follows its own language, even in mixed models. Ossie SQL keeps `NULL - 1`
as `NULL`; DAX evaluates `BLANK() - 1` as `-1`. A model with any DAX compares text like Power BI
(`'paris' = 'Paris'`); a model with only SQL compares it like DuckDB. The DAX engine handles filter context,
relationships and totals. The surrounding DuckDB SQL uses SQL conventions, so `GROUPING()`
returns `0` or `1`.

https://github.com/user-attachments/assets/401d1735-0d00-42a5-9d8d-32a20c06673e

A semantic view created from a YAML in OneLake, then one query over 160 M rows: 15.5 s cold, while
it reads the tables from OneLake, and 540 ms warm, with DuckDB's caches populated.

In a Fabric Python notebook ([test/integrations/ossie.ipynb](test/integrations/ossie.ipynb)),
first upgrade DuckDB, since the extension needs DuckDB 2.0.1:

```python
!pip install duckdb --upgrade
notebookutils.session.restartPython()
```

Then:

```python
import duckdb

con = duckdb.connect()
con.execute("INSTALL dax_sql FROM community")
con.execute("LOAD dax_sql")

# Not needed in a Fabric Python notebook. On a laptop it signs in with `az login`; with OIDC
# (GitHub Actions, Kubernetes) through workload identity.
con.execute("CREATE OR REPLACE SECRET onelake (TYPE azure, PROVIDER credential_chain)")

con.execute("""
CREATE OR REPLACE SEMANTIC VIEW nem
    FROM 'abfss://<workspace>@onelake.dfs.fabric.microsoft.com/<lakehouse>.Lakehouse/Context/Semantic Views/nem/ossie.yaml'
""").fetchall()

con.execute("DESCRIBE nem").fetchdf()

con.execute("""
WITH g AS (
    SELECT dim_region.State AS state, dim_calendar.year AS year, AGG("Generation MWh") AS mwh
    FROM nem
    GROUP BY ALL
)
SELECT state, year, round(mwh) AS mwh,
       round(100 * mwh / sum(mwh) OVER (PARTITION BY year), 1) AS pct_of_year
FROM g
ORDER BY year, state
""").fetchdf()
```

Either client call works, `con.execute(...)` or `con.sql(...)` (then `.show()`, `.fetchdf()`, …): the
integration test runs every statement as `con.sql`.

- **The model:** an Ossie `.yaml`, or a semantic view's folder of them
  (`Context/Semantic Views/<view>/`, every `.yaml` in it merged into one model). It is read from
  wherever DuckDB reads: a local path, S3, Azure or OneLake.
- **The data:** the YAML's DirectLake expression names its lakehouse, so the view attaches it
  through OneLake's Iceberg REST catalog, with the token of the Azure secret (a Fabric Python
  notebook needs none). `CREATE` reads no table: each table's metadata is loaded on first use
  and kept for the session. DuckDB caches file reads; the extension no longer copies dimension
  tables into a separate database. Remove any `SET dax_sql_cache_dims` statements when upgrading
  to 0.1.4. `REFRESH SEMANTIC VIEW nem` reads newer data. A YAML that names no lakehouse reads
  `schema.table` from the search
  path: `ATTACH` the catalog and `USE` it before the `CREATE`.
- **For the session:** a view is not stored in the database; a new session runs `CREATE` again.
- **Security:** a model's roles are not applied: a query reads every row its identity can read in
  the lakehouse, and so does `dax_query` unless it is given `roles`.
- **Queries:** plain DuckDB SQL. A measure is `AGG(name)`, or `AGG("name with spaces")`. Model
  queries go wherever DuckDB takes a subquery: CTEs, joins, `UNION`, `IN`, `CREATE TABLE AS`.
- **Statements:**
  - `CREATE [OR REPLACE] SEMANTIC VIEW [IF NOT EXISTS] v FROM '…'`
  - `DROP SEMANTIC VIEW [IF EXISTS] v`
  - `REFRESH SEMANTIC VIEW v`
  - `SHOW SEMANTIC VIEWS`
  - `SHOW SEMANTIC DIMENSIONS | METRICS IN v`
  - `DESCRIBE v`
  - `DESCRIBE SEMANTIC VIEW v` — view, columns and measures with `ai_context` and ready-to-use SQL references

The design, and how it works: [EXTENSION.md](EXTENSION.md).

## Latest `dev` build (unsigned)

To test the latest green build from `main` before it is released to `community`, install the
unsigned binary from the [`dev` prerelease](https://github.com/djouallah/dax-sql-duckdb/releases/tag/dev)
(`linux_amd64` and `windows_amd64` for DuckDB 2.0.1):

In Python:

```python
import duckdb

con = duckdb.connect(config={"allow_unsigned_extensions": "true"})
# Linux (including Fabric Python notebooks):
con.execute("FORCE INSTALL 'https://github.com/djouallah/dax-sql-duckdb/releases/download/dev/dax_sql.linux_amd64.duckdb_extension'")
# Windows:
# con.execute("FORCE INSTALL 'https://github.com/djouallah/dax-sql-duckdb/releases/download/dev/dax_sql.windows_amd64.duckdb_extension'")
con.execute("LOAD dax_sql")
```

In the DuckDB CLI (`duckdb -unsigned`):

```sql
FORCE INSTALL 'https://github.com/djouallah/dax-sql-duckdb/releases/download/dev/dax_sql.linux_amd64.duckdb_extension';
-- or dax_sql.windows_amd64.duckdb_extension on Windows
LOAD dax_sql;
```

## Platforms

DuckDB 2.0.1, on every native platform. Not DuckDB-Wasm: OneLake is read through the `azure`
extension, which has no wasm build.

## Tests

Everything is verified in CI:

- **sqllogictests:** `test/sql/`, with their fixtures in `test/models/fixtures/`.
- **Live tests:** the DuckDB CLI reads a real lakehouse, with the SQL files in `test/onelake/` and
  the Test workflow's steps. They sign in to Azure with OIDC: the Entra app's federated credential
  trusts this repository's `main` branch, and nothing runs for a fork's pull request.

| Repository variable | What |
|---|---|
| `AZURE_CLIENT_ID` | The Entra app CI signs in as |
| `AZURE_TENANT_ID` | Its tenant |
| `WS_ID` | The Fabric workspace |
| `LH_ID` | The lakehouse whose tables the tests read |
| `SM_ID` | The semantic model whose `.bim` the tests read |
| `FULL_CI` | `true`: build every platform and run the tests in the build, as community-extensions does |

## License

MIT ([LICENSE](LICENSE)). Third-party code: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
