// dax_sql's glue: what DuckDB needs from dax-sql, and nothing of the compiler's own
// (EXTENSION.md, The compiler does not drift from dax-sql). dax-sql's createViews keeps the
// semantic views and reads their statements (CREATE, DROP, REFRESH, SHOW, DESCRIBE, and each
// model query compiled in place); dax-sql's readers read their files. What is the extension's
// is here: where a view's tables are read from (OneLake attached, or the search path). A view lives
// in the session: nothing is stored in a database.
// The extension (src/js_engine.cpp) calls the functions on globalThis.dax_sql with strings;
// an error carries a `code`: dax-sql's SYNTAX, SEMANTIC, UNSUPPORTED, CATALOG or INPUT.
import { createViews, createCompiler } from 'dax-sql/src/index.js';
import { tmslToModel, directLakeTables } from 'dax-sql/formats/tmsl.js';
import { readModel, modelFiles } from 'dax-sql/formats/model.js';
import { parse as parseYaml } from 'yaml/dist/index.js';

const lc = s => String(s).toLowerCase();
const str = s => (s == null ? 'NULL' : `'${String(s).replace(/'/g, "''")}'`);
const ident = s => `"${String(s).replace(/"/g, '""')}"`;
const fail = (message, code) => Object.assign(new Error(message), { code });

// The views, dax-sql's: SHOW SEMANTIC VIEWS lists the extension's data_as_of after its own columns.
const views = createViews({ viewColumns: [['data_as_of', 'VARCHAR']] });

// What the extension keeps of each view beside dax-sql's, by the view's full name (db, schema,
// name): { db, schema, name, path, own, lake, offline, orphanMap }.
const hosts = new Map();
const keyOf = v => [v.db, v.schema, v.name].map(lc).join('\u0000');

// Lazily discovered per-session data facts, dropped when a view/lakehouse is refreshed (REFRESH):
// - knownOrphans: "<scope>\0<relKey>" -> true | false
// - knownRows:    "<cat>\0<schema>\0<entity>" -> number
// - dimCache:     "<cat>\0<schema>\0<entity>" -> "\"__dax_sql_cache\".\"main\".\"<name>\""
// Gated off while `dryRun` is true (dax_sql_rewrite), so drift checks always match Node byte for byte.
const knownOrphans = new Map();
const knownRows = new Map();
const dimCache = new Map();
const dimCacheReverse = new Map(); // lc(cacheTableName) -> { cat, schema, entity }
let dryRun = false;

const tableKey = (cat, schema, entity) => `${lc(cat ?? '')}\u0000${lc(schema ?? '')}\u0000${lc(entity ?? '')}`;

// The extension's record of the view a name means (in full or in part, as dax-sql resolves it).
function host(name) {
  const v = views.get(name);
  if (!v) throw fail(`semantic view ${name} does not exist`, 'CATALOG');
  return hosts.get(keyOf(v));
}

// The bim's Direct Lake tables, where dax-sql's directLakeTables says they are (a lakehouse named
// by its workspace's and its own GUIDs), each with the catalog its lakehouse is attached as. A
// table named by its lakehouse's name in the model's workspace is not attached yet: it is read
// from the search path.
function oneLake(bim) {
  const tables = new Map();
  for (const [table, l] of directLakeTables(bim)) {
    // A table read through a Fabric SQL endpoint (viaSqlEndpoint) names no lakehouse to attach: it
    // is read from the search path, as a table of no lakehouse is (#9).
    if (l.inWorkspace || !l.workspace || !l.item || l.viaSqlEndpoint) continue;
    tables.set(table, { ...l, catalog: lakeCatalogs.get(lc(l.item)) ?? `dax_sql_onelake_${l.item.replace(/-/g, '')}` });
  }
  return tables;
}

// The catalog each lakehouse is read from (its GUID, lower case → the catalog), as the extension
// chose it: the lakehouse's name in Fabric, or the GUID name when that is not found. Every view
// over the lakehouse reads it there.
const lakeCatalogs = new Map();

// Why a lakehouse is read under its GUID name: its name in Fabric was not found (tables_from says).
const unnamed = new Map();

function setCatalog(item, catalog, why = '') {
  lakeCatalogs.set(lc(item), catalog);
  if (why) unnamed.set(lc(item), why);
  else unnamed.delete(lc(item));
  for (const h of hosts.values()) {
    if (!h.lake?.size) continue;
    let changed = false;
    for (const l of h.lake.values()) {
      if (lc(l.item) === lc(item) && l.catalog !== catalog) {
        l.catalog = catalog;
        changed = true;
      }
    }
    if (changed) updateView(h);
  }
  return '';
}

// A model's file as TMSL, by dax-sql's readModel (the format its path says, the BOM dropped, a
// model none of whose metrics can be read refused). A folder comes from the extension as one JSON
// object, { "<path in it>": "<text>" }: its .tmdl files (TMDL), or else its .yaml files (a Fabric
// semantic view's folder of Apache Ossie files, merged as Fabric merges them).
function toTmsl(path, text) {
  let input = String(text);
  // A folder is the extension's JSON of its files' texts (an object of strings); a .bim is JSON too,
  // but never all strings. readModel decides the format of either (#11).
  try {
    const files = JSON.parse(input);
    if (files && typeof files === 'object' && !Array.isArray(files) && Object.values(files).every(v => typeof v === 'string')) {
      input = files;
    }
  } catch {}
  return readModel(path, input, { parseYaml }).bim;
}

// Update an existing view's tableSource and metadata in place without rebuilding Model (#46).
function updateView(h) {
  h.orphanMap = null;
  h.scopedCompilers?.clear();
  views.update(viewName(h), {
    tableSource: sourceOptions(h).tableSource ?? null,
    tablesFrom: tablesFrom(h),
    columns: { data_as_of: dataAsOf(h) },
  });
}

// Physical (cat, schema, entity) for a model table in view `h`, matching what tableSource emits.
function tableIdentity(h, table) {
  if (!h.offline && h.lake?.size) {
    const l = h.lake.get(lc(table.name));
    if (l) return { cat: lc(l.catalog), schema: lc(l.schema ?? ''), entity: lc(l.entity) };
  }
  const srcSchema = lc(table.source?.schema ?? '');
  const srcEntity = lc(table.source?.entity ?? table.name);
  if (h.own) return { cat: lc(h.own), schema: srcSchema || lc(h.schema), entity: srcEntity };
  return { cat: '', schema: srcSchema, entity: srcEntity };
}

// Scope key for a relationship's lazily discovered orphan fact in knownOrphans:
// attached catalog name for OneLake relationships, or view key for local relationships.
function orphanScope(h, rel) {
  if (!h.offline && h.lake?.size) {
    const ml = h.lake.get(lc(rel.many.table));
    const ol = h.lake.get(lc(rel.one.table));
    if (ml && ol && lc(ml.catalog) === lc(ol.catalog)) return lc(ml.catalog);
  }
  return `view:${keyOf(h)}`;
}

// Lookup key for a view's table in knownRows (supports exact and unqualified fallbacks).
function lookupRows(h, table) {
  const { cat, schema, entity } = tableIdentity(h, table);
  const k1 = tableKey(cat, schema, entity);
  if (knownRows.has(k1)) return knownRows.get(k1);
  if (cat) {
    const k2 = tableKey('', schema, entity);
    if (knownRows.has(k2)) return knownRows.get(k2);
  }
  const k3 = tableKey('', '', entity);
  return knownRows.has(k3) ? knownRows.get(k3) : undefined;
}

// Lookup key for a relationship's lazily discovered orphan fact in knownOrphans.
function orphanKey(h, rel) {
  return `${orphanScope(h, rel)}\u0000${rel.key}`;
}

// Lazily map physical "<cat>.<schema>.<entity>|<col>-><cat>.<schema>.<entity>|<col>" to rel keys
// for both OneLake and local tables.
function getOrphanMap(h) {
  if (h.orphanMap) return h.orphanMap;
  const map = new Map();
  const model = h.compiler.model;
  for (const rel of h.compiler.orphanCheck().rels) {
    const mt = model.table(rel.many.table);
    const ot = model.table(rel.one.table);
    if (!mt || !ot) continue;
    const mc = mt.columns.find(c => lc(c.name) === lc(rel.many.column));
    const oc = ot.columns.find(c => lc(c.name) === lc(rel.one.column));
    if (!mc || !oc) continue;
    const m = tableIdentity(h, mt);
    const o = tableIdentity(h, ot);
    const sig = `${m.cat}.${m.schema}.${m.entity}|${lc(mc.source)}->${o.cat}.${o.schema}.${o.entity}|${lc(oc.source)}`;
    const list = map.get(sig) ?? [];
    list.push({ scope: orphanScope(h, rel), key: rel.key });
    map.set(sig, list);
  }
  h.orphanMap = map;
  return map;
}

// Where the view's tables are read from (dax-sql's tableSource), as define/update give it.
// When `!dryRun`, redirects cached small dimensions to their in-memory "__dax_sql_cache" table.
function sourceOptions(h) {
  const own = (t, fallback) =>
    h.own ? `${ident(h.own)}.${t.source?.schema ? '' : `${ident(h.schema)}.`}${fallback}` : undefined;
  return {
    tableSource: (t, fallback) => {
      if (!dryRun && dimCache.size) {
        const { cat, schema, entity } = tableIdentity(h, t);
        const cached = dimCache.get(tableKey(cat, schema, entity));
        if (cached) return cached;
      }
      if (h.lake.size && !h.offline) {
        const l = h.lake.get(lc(t.name));
        if (!l) return own(t, fallback);
        return `${ident(l.catalog)}.${ident(l.schema)}.${ident(l.entity)}`;
      }
      return own(t, fallback);
    },
  };
}

// A view's name in full, as SQL writes it.
const viewName = h => [h.db, h.schema, h.name].map(ident).join('.');

// Defines a view from its file's text. mode: 'create' (an error if it exists), 'replace' or
// 'if_not_exists'.
// own: the database to read the view's other tables in ('' : the search path). Returns 'created'
// or 'exists', and the OneLake catalogs to attach, one per line after it.
function define(db, schema, name, path, text, mode, own = '') {
  const old = hosts.get(keyOf({ db, schema, name }));
  if (old && mode === 'create') throw fail(`semantic view ${name} already exists`, 'CATALOG');
  if (old && mode === 'if_not_exists') return 'exists';
  const bim = toTmsl(path, text);
  const h = { db, schema, name, path, own, lake: oneLake(bim), offline: null, orphanMap: null };
  views.define(h.name, tmslToModel(bim), {
    path: h.path, db: h.db, schema: h.schema, mode: 'replace', tablesFrom: tablesFrom(h),
    columns: { data_as_of: dataAsOf(h) },
    orphans: rel => {
      if (dryRun) return undefined;
      const k = orphanKey(h, rel);
      return knownOrphans.has(k) ? knownOrphans.get(k) : undefined;
    },
    tableRows: t => (dryRun ? undefined : lookupRows(h, t)),
    ...sourceOptions(h),
  });
  h.compiler = views.get(viewName(h)).compiler;
  hosts.set(keyOf(h), h);
  return ['created', ...catalogLines(h)].join('\n');
}

// The view's lakehouses, one line each, "<catalog> <workspace>/<item>": what the extension attaches.
function catalogLines(h) {
  const catalogs = [...new Map([...(h.lake?.values() ?? [])].map(l => [l.catalog, l])).values()];
  return catalogs.map(l => `${l.catalog} ${l.workspace}/${l.item}`);
}

// A Direct Lake view whose lakehouse the extension could not attach (no azure extension, as in
// the browser; no secret; no network): its tables are read as their schema.entity on the search
// path instead, such as a DuckDB file holding a copy of the lakehouse. `reason` is the attach's
// error, which SHOW SEMANTIC VIEWS gives.
function localize(name, reason) {
  const h = host(name);
  h.offline = reason || 'not attached';
  updateView(h);
  return '';
}

// Reverse a "__dax_sql_cache" table reference back to its original physical (cat, schema, entity).
function unmapCache(cat, schema, entity) {
  if (lc(cat) === '__dax_sql_cache') {
    const orig = dimCacheReverse.get(lc(entity));
    if (orig) return orig;
  }
  return { cat: lc(cat ?? ''), schema: lc(schema ?? ''), entity: lc(entity ?? '') };
}

// Record a lazily discovered orphan check answer for a physical relationship (OneLake or local),
// clearing only affected views' compiled SQL caches (#17, #42). Returns '1' if any relationship
// fact changed, '' otherwise.
function recordOrphan(manyCat, manySchema, manyEntity, manyCol, oneCat, oneSchema, oneEntity, oneCol, value) {
  const val = value === 'true';
  const m = unmapCache(manyCat, manySchema, manyEntity);
  const o = unmapCache(oneCat, oneSchema, oneEntity);
  const sig = `${m.cat}.${m.schema}.${m.entity}|${lc(manyCol)}->${o.cat}.${o.schema}.${o.entity}|${lc(oneCol)}`;
  let changed = false;
  for (const h of hosts.values()) {
    const matches = getOrphanMap(h).get(sig);
    if (!matches) continue;
    let viewChanged = false;
    for (const { scope, key } of matches) {
      const k = `${scope}\u0000${key}`;
      if (knownOrphans.get(k) !== val) {
        knownOrphans.set(k, val);
        viewChanged = true;
      }
    }
    if (viewChanged) {
      views.setFacts(viewName(h), {});
      changed = true;
    }
  }
  return changed ? '1' : '';
}

// Record an approximate table row count for any physical table (OneLake or local), clearing
// affected views' SQL caches (#44).
function setTableRows(cat, schema, entity, rowsStr) {
  const n = Number(rowsStr);
  if (!Number.isFinite(n) || n < 0) return '';
  const k = tableKey(cat, schema, entity);
  if (knownRows.get(k) === n) return '';
  knownRows.set(k, n);
  for (const h of hosts.values()) {
    views.setFacts(viewName(h), {});
  }
  return '1';
}

// Redirect a small dimension table to its in-memory "__dax_sql_cache" copy without rebuilding Model.
function setDimCache(cat, schema, entity, cacheName) {
  const orig = { cat: lc(cat ?? ''), schema: lc(schema ?? ''), entity: lc(entity ?? '') };
  const k = tableKey(orig.cat, orig.schema, orig.entity);
  const target = `"__dax_sql_cache"."main".${ident(cacheName)}`;
  if (dimCache.get(k) === target) return '';
  dimCache.set(k, target);
  dimCacheReverse.set(lc(cacheName), orig);
  for (const h of hosts.values()) {
    views.setFacts(viewName(h), {});
  }
  return '1';
}

// Pure fact tables across all defined views (tables on the many side of a relationship and not on
// the one side of any relationship), one per line as "cat\tschema\tentity" (lower case). Used by
// the extension to skip fact-scanning key probes and never materialize fact tables as dim caches.
function factTables() {
  const out = new Set();
  for (const h of hosts.values()) {
    const model = h.compiler.model;
    const ones = new Set();
    const manys = new Set();
    for (const t of model.tables.values()) {
      for (const { one, many } of model.oneSides(t)) {
        ones.add(one.table);
        manys.add(many.table);
      }
    }
    for (const t of manys) {
      if (ones.has(t) || t.calc || t.calcGroup) continue;
      const id = tableIdentity(h, t);
      out.add(`${id.cat}\t${id.schema}\t${id.entity}`);
    }
  }
  return [...out].join('\n');
}

// Drop lazily discovered orphan/row/dim-cache facts (for one catalog, or all views when catalog is '').
function resetFacts(catalog = '') {
  const cat = lc(catalog);
  if (!cat) {
    knownOrphans.clear();
    knownRows.clear();
    dimCache.clear();
    dimCacheReverse.clear();
    for (const h of hosts.values()) {
      h.scopedCompilers?.clear();
      views.setFacts(viewName(h), {});
    }
    return '';
  }
  const prefix = `${cat}\u0000`;
  for (const k of [...knownOrphans.keys()]) if (k.startsWith(prefix)) knownOrphans.delete(k);
  for (const k of [...knownRows.keys()]) if (k.startsWith(prefix)) knownRows.delete(k);
  for (const [k, target] of [...dimCache.entries()]) {
    if (k.startsWith(prefix)) {
      dimCache.delete(k);
      for (const [cn, orig] of [...dimCacheReverse.entries()]) {
        if (orig.cat === cat) dimCacheReverse.delete(cn);
      }
    }
  }
  for (const h of hosts.values()) {
    if (!h.lake?.size) continue;
    if ([...h.lake.values()].some(l => lc(l.catalog) === cat)) {
      views.setFacts(viewName(h), {});
    }
  }
  return '';
}

// DROP SEMANTIC VIEW (the grammar's dax_sql_drop): the view forgotten; its database, schema and
// name, tab-separated, so the extension deletes its stored row; '' when IF EXISTS finds none.
function forget(name, ifExists) {
  const v = views.get(name);
  if (!v) {
    if (ifExists === 'true') return '';
    throw fail(`semantic view ${name} does not exist`, 'CATALOG');
  }
  const prefix = `view:${keyOf(v)}\u0000`;
  for (const k of [...knownOrphans.keys()]) if (k.startsWith(prefix)) knownOrphans.delete(k);
  views.drop(viewName(v), {});
  hosts.delete(keyOf(v));
  return [v.db, v.schema, v.name].join('\t');
}

// What SHOW SEMANTIC VIEWS says of the data a view reads (its data_as_of). Nothing is pinned or
// read when a view is created: its lakehouse is attached, and each table's metadata is loaded the
// first time a query reads it, then kept for the session. REFRESH SEMANTIC VIEW attaches it again.
function dataAsOf(h) {
  if (h.offline || !h.lake?.size) return 'current data';
  return 'current data, kept for the session from its first read (REFRESH SEMANTIC VIEW reads newer data)';
}

// Where a view's tables are read from, as SHOW SEMANTIC VIEWS says (its tables_from).
function tablesFrom(h) {
  if (h.offline) return `search path (OneLake not attached: ${h.offline})`;
  if (!h.lake?.size) return 'search path';
  const where = l => {
    const why = unnamed.get(lc(l.item));
    return `${l.catalog} (${l.workspace}/${l.item}${why ? `; no name in Fabric: ${why}` : ''})`;
  };
  return `OneLake ${[...new Set([...h.lake.values()].map(where))].join(', ')}`;
}

// ---------------------------------------------------------------------------------------------
// The statements, read by dax-sql's createViews.

// One of the extension's statements (the grammar's text of it: CREATE / DROP / REFRESH / SHOW
// SEMANTIC ...), read by dax-sql's rewrite, which owns its rules and names the view in full. One
// line, tab-separated, for the extension's table function:
//   create <db> <schema> <name> <path> <mode>   ('' for a db or schema not given)
//   drop <full name> <if exists: true|false>
//   refresh <full name> <name>
//   sql <the SELECT that lists SHOW's rows>
function statement(text) {
  const out = views.rewrite(text);
  const e = out?.length === 1 ? out[0] : null;
  if (e?.create) {
    const { db, schema, name, path, mode } = e.create;
    return ['create', db ?? '', schema ?? '', name, path, mode].join('\t');
  }
  if (e?.drop) return ['drop', e.drop.name, e.drop.ifExists ? 'true' : 'false'].join('\t');
  if (e?.refresh) {
    // rewrite reports whether the view exists (#36): refreshing none is the extension's error
    if (!e.refresh.exists) throw fail(`semantic view ${e.refresh.name} does not exist`, 'CATALOG');
    return ['refresh', e.refresh.name, views.get(e.refresh.name).name].join('\t');
  }
  if (e?.sql != null) return `sql\t${e.sql}`;
  throw fail(`not a semantic view statement: ${text}`, 'INPUT');
}

// The SQL a statement that failed to bind stands for (the extension's rebind hook, and its parse
// hook): its model queries compiled in place, and DESCRIBE v and (DESCRIBE v) / (SHOW SEMANTIC
// ...) as their rows. '' when nothing in it is a view's, so DuckDB's own error stands.
function bindSql(sql) {
  const out = views.rewrite(sql);
  if (!out || out.length !== 1 || out[0].sql == null) return '';
  return out[0].sql === String(sql) ? '' : out[0].sql;
}

// 2-stage key probe compilation (#15, #43): rewrites `sql` using host-supplied probe answers
// (`probesJson`, a JSON object mapping probe key -> array | { min, max, hasNull, count } | { skip: true }).
// Returns '' when nothing in the statement is a view's; otherwise line 0 is JSON.stringify(sql)
// and each subsequent line is JSON.stringify(key)\tJSON.stringify(type)\tJSON.stringify(probeSql)
// for uncached probes.
function bindSqlProbed(sql, probesJson, maxKeys = '1000') {
  const probes = probesJson ? JSON.parse(String(probesJson)) : {};
  const limit = Math.max(1, Number(maxKeys) || 1000);
  const out = views.rewrite(sql, { probes, maxKeys: limit });
  if (!out || out.length !== 1 || out[0].sql == null) return '';
  const entry = out[0];
  if (entry.sql === String(sql) && !(entry.probes?.length)) return '';
  const lines = [JSON.stringify(entry.sql)];
  for (const p of entry.probes ?? []) {
    lines.push([JSON.stringify(p.key), JSON.stringify(p.type), JSON.stringify(p.sql)].join('\t'));
  }
  return lines.join('\n');
}

// Returns `h.compiler` when no per-call options are passed, or a cached compiler over the same
// Model configured with caller options (user, userObjectId, roles, trailingSpaces, columnNames).
function compilerFor(h, optsJson = '') {
  if (!optsJson) return h.compiler;
  h.scopedCompilers ??= new Map();
  let c = h.scopedCompilers.get(optsJson);
  if (!c) {
    const raw = JSON.parse(String(optsJson));
    const extra = {};
    if (raw.user != null) extra.user = String(raw.user);
    if (raw.userObjectId != null) extra.userObjectId = String(raw.userObjectId);
    if (raw.roles != null) extra.roles = raw.roles;
    if (raw.columnNames != null) extra.columnNames = raw.columnNames;
    if (raw.trailingSpaces && typeof raw.trailingSpaces === 'object') {
      const ts = raw.trailingSpaces;
      extra.trailingSpaces = col => Boolean(ts[col.key]);
    }
    c = createCompiler(h.compiler.model, {
      dialect: 'duckdb',
      orphans: rel => {
        if (dryRun) return undefined;
        const k = orphanKey(h, rel);
        return knownOrphans.has(k) ? knownOrphans.get(k) : undefined;
      },
      tableRows: t => (dryRun ? undefined : lookupRows(h, t)),
      ...sourceOptions(h),
      ...extra,
    });
    h.scopedCompilers.set(optsJson, c);
  }
  return c;
}

// Compiles one EVALUATE statement of a DAX query (or a SQL model query) against a named semantic
// view (`dax_query`). `index` selects the 0-based EVALUATE statement for multi-EVALUATE queries.
function compileDax(name, dax, index = '0', optsJson = '') {
  const h = host(name);
  const c = compilerFor(h, optsJson);
  const text = String(dax);
  const out = c.isSql(text) ? [c.compile(text)] : c.compileAll(text);
  const idx = Number(index) || 0;
  if (!Number.isInteger(idx) || idx < 0 || idx >= out.length) {
    throw fail(`dax_query: statement index ${index} out of range (query has ${out.length} EVALUATE statements)`, 'INPUT');
  }
  return out[idx].sql;
}

// 2-stage key probe compilation for a DAX query against a named semantic view (`dax_query`).
// Returns the same line protocol as bindSqlProbed: line 0 is JSON.stringify(sql), followed by
// JSON.stringify(key)\tJSON.stringify(type)\tJSON.stringify(probeSql) for uncached probes.
function compileDaxProbed(name, dax, probesJson, maxKeys = '1000', index = '0', optsJson = '') {
  const h = host(name);
  const c = compilerFor(h, optsJson);
  const probes = probesJson ? JSON.parse(String(probesJson)) : {};
  const limit = Math.max(1, Number(maxKeys) || 1000);
  const text = String(dax);
  const out = c.isSql(text) ? [c.compile(text, { probes, maxKeys: limit })] : c.compileAll(text, { probes, maxKeys: limit });
  const idx = Number(index) || 0;
  if (!Number.isInteger(idx) || idx < 0 || idx >= out.length) {
    throw fail(`dax_query: statement index ${index} out of range (query has ${out.length} EVALUATE statements)`, 'INPUT');
  }
  const entry = out[idx];
  const lines = [JSON.stringify(entry.sql)];
  for (const p of entry.probes ?? []) {
    lines.push([JSON.stringify(p.key), JSON.stringify(p.type), JSON.stringify(p.sql)].join('\t'));
  }
  return lines.join('\n');
}

// Returns dax-sql's trailingSpacesCheck() { sql, columns } for a named view as JSON.
function trailingSpacesSql(name) {
  const h = host(name);
  const { sql, columns } = h.compiler.trailingSpacesCheck();
  return JSON.stringify({ sql, columns });
}

// The SQL DuckDB runs for a text (dax_sql_rewrite), or '' when nothing in it is a view's: the
// extension's own statements as the table functions that define, drop or refresh a view, the
// others as dax-sql rewrites them. A dry run changes no view and ignores lazily discovered runtime
// facts so drift checks always match Node byte for byte.
function rewrite(sql, dry = false) {
  const hadFacts = dry && (knownOrphans.size > 0 || knownRows.size > 0 || dimCache.size > 0);
  if (hadFacts) {
    dryRun = true;
    for (const h of hosts.values()) views.setFacts(viewName(h), {});
  }
  try {
    const out = views.rewrite(sql);
    if (!out) return '';
    const statements = [];
    for (const entry of out) {
      if (entry.create) {
        const { db, schema, name, path, mode } = entry.create;
        statements.push(
          `SELECT * FROM dax_sql_define(${db ? str(db) : "''"}, ${schema ? str(schema) : "''"}, ${str(name)}, ${str(path)}, ${str(mode)})`,
        );
      } else if (entry.drop) {
        const v = views.get(entry.drop.name);
        if (!v) {
          statements.push(`SELECT NULL AS "Success" WHERE false`);
          continue;
        }
        if (!dry) forget(viewName(v), 'false');
        statements.push(`SELECT * FROM dax_sql_drop(${str(`DROP SEMANTIC VIEW ${viewName(v)}`)})`);
      } else if (entry.refresh) {
        statements.push(`SELECT * FROM dax_sql_refresh(${str(`REFRESH SEMANTIC VIEW ${entry.refresh.name}`)})`);
      } else {
        statements.push(entry.sql);
      }
    }
    return statements.join(';\n');
  } finally {
    if (hadFacts) {
      dryRun = false;
      for (const h of hosts.values()) views.setFacts(viewName(h), {});
    }
  }
}

// The views' names, one per line, lower case: the extension calls rewrite only for a text
// that says SEMANTIC or holds one of them.
const names = () => views.list().map(v => lc(v.name)).join('\n');

globalThis.dax_sql = {
  define,
  rewrite: (sql, dry) => rewrite(sql, dry === 'dry'),
  names,
  localize,
  // the lines define gives after its first, for REFRESH's attach
  catalogs: name => {
    const h = host(name);
    return ['refresh', ...(h.offline ? [] : catalogLines(h))].join('\n');
  },
  set_catalog: setCatalog,
  data_as_of: name => dataAsOf(host(name)),
  bind_sql: bindSql,
  bind_sql_probed: bindSqlProbed,
  compile_dax: compileDax,
  compile_dax_probed: compileDaxProbed,
  trailing_spaces_sql: trailingSpacesSql,
  record_orphan: recordOrphan,
  set_table_rows: setTableRows,
  set_dim_cache: setDimCache,
  fact_tables: factTables,
  reset_facts: resetFacts,
  statement,
  // the files of a folder (one path per line, relative to it) readModel reads, one per line (#35)
  model_files: list => modelFiles(String(list).split('\n').filter(Boolean)).join('\n'),
  forget,
};
