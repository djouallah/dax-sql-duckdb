# This file is included by DuckDB's build system. It specifies which extension to load

# Extension from this repo
duckdb_extension_load(dax_sql
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    # the next version: the published one plus 0.0.1 (the community build sets its own)
    EXTENSION_VERSION 0.1.2
)

# Any extra extensions that should be built
# e.g.: duckdb_extension_load(json)