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

// The views, dax-sql's: SHOW SEMANTIC VIEWS lists the extension's columns after its own: data_as_of,
// text_comparison (whose rules a SQL query's text follows: any DAX in the model and it is Power BI's)
// and warnings (what of the model's file could not be read, one a line; NULL when all was).
const views = createViews({ viewColumns: [['data_as_of', 'VARCHAR'], ['text_comparison', 'VARCHAR'], ['warnings', 'VARCHAR']] });

// What the extension keeps of each view beside dax-sql's, by the view's full name (db, schema,
// name): { db, schema, name, path, own, lake, offline, orphanMap, warnings }.
const hosts = new Map();
const keyOf = v => [v.db, v.schema, v.name].map(lc).join('\u0000');

// Lazily discovered per-session data facts, dropped when a view/lakehouse is refreshed (REFRESH):
// - knownOrphans: "<scope>\0<relKey>" -> true | false
// - knownRows:    "<cat>\0<schema>\0<entity>" -> number
// `factScope` is what the names of the statement being compiled mean (the extension's text of the
// session's search path and of the tables whose data is kept): a fact learned in one scope is not
// used in another. Null: no fact is used (dax_sql_rewrite, so drift checks always match Node byte
// for byte, and a statement whose SQL is stored).
const knownOrphans = new Map();
const knownRows = new Map();
let factScope = null;

// The replies compiled with probe answers, which dax-sql does not keep: by scope, the answers they were
// compiled with and each reply by what was asked. Other answers replace the scope's; a change of a view
// or of a fact drops them all (changing).
const probedReplies = new Map();

function keepReply(answers, asked, compile) {
  const scope = factScope ?? '';
  let kept = probedReplies.get(scope);
  if (kept?.answers !== answers) {
    if (!kept && probedReplies.size >= 8) probedReplies.clear();
    kept = { answers, replies: new Map() };
    probedReplies.set(scope, kept);
  }
  const key = JSON.stringify(asked);
  let reply = kept.replies.get(key);
  if (reply === undefined) {
    reply = compile();
    if (kept.replies.size >= 200) kept.replies.clear();
    kept.replies.set(key, reply);
  }
  return reply;
}

// `fn`, which changes a view or a fact, even when it fails midway.
const changing = fn => (...args) => {
  probedReplies.clear();
  return fn(...args);
};

// Drop a view's compiled SQL, that of its compilers with options of their own included.
function clearSql(h) {
  h.scopedCompilers?.clear();
  views.setFacts(viewName(h), {});
}

// `fn` with the facts of `scope` ('' or null: none).
function inScope(scope, fn) {
  const next = scope ? String(scope) : null;
  if (next !== factScope) {
    factScope = next;
    if (knownOrphans.size || knownRows.size) for (const h of hosts.values()) clearSql(h);
  }
  return fn();
}

function orphanFact(h, rel) {
  return factScope === null ? undefined : knownOrphans.get(orphanKey(h, rel));
}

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
// semantic view's folder of Apache Ossie files, merged as Fabric merges them). { bim, skipped }:
// skipped, the fields and metrics left out of it ({ kind, name, dataset, why }).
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
  return readModel(path, input, { parseYaml });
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
// attached catalog name for OneLake relationships, or view key and factScope for the others.
function orphanScope(h, rel) {
  if (!h.offline && h.lake?.size) {
    const ml = h.lake.get(lc(rel.many.table));
    const ol = h.lake.get(lc(rel.one.table));
    if (ml && ol && lc(ml.catalog) === lc(ol.catalog)) return lc(ml.catalog);
  }
  return `view:${keyOf(h)}\u0000${factScope}`;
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
    list.push(rel);
    map.set(sig, list);
  }
  h.orphanMap = map;
  return map;
}

// Where the view's tables are read from (dax-sql's tableSource), as define/update give it.
function sourceOptions(h) {
  const own = (t, fallback) =>
    h.own ? `${ident(h.own)}.${t.source?.schema ? '' : `${ident(h.schema)}.`}${fallback}` : undefined;
  return {
    tableSource: (t, fallback) => {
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
  const { bim, skipped } = toTmsl(path, text);
  const model = tmslToModel(bim);
  const h = { db, schema, name, path, own, lake: oneLake(bim), offline: null, orphanMap: null,
    warnings: skipped.map(s => `skipped ${s.why}`).join('\n') };
  views.define(h.name, model, {
    path: h.path, db: h.db, schema: h.schema, mode: 'replace', tablesFrom: tablesFrom(h),
    columns: { data_as_of: dataAsOf(h), text_comparison: model.sqlOnly ? 'DuckDB' : 'Power BI', warnings: h.warnings || null },
    orphans: rel => orphanFact(h, rel),
    tableRows: t => (factScope === null ? undefined : lookupRows(h, t)),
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
// error, which SHOW SEMANTIC VIEWS gives; '' when the lakehouse is attached after all (REFRESH).
function localize(name, reason) {
  const h = host(name);
  h.offline = reason || null;
  updateView(h);
  return '';
}

// Record a lazily discovered orphan check answer for a physical relationship (OneLake or local),
// clearing only affected views' compiled SQL caches (#17, #42). Returns '1' if any relationship
// fact changed, '' otherwise.
function recordOrphan(manyCat, manySchema, manyEntity, manyCol, oneCat, oneSchema, oneEntity, oneCol, value) {
  const val = value === 'true';
  const many = `${manyCat}.${manySchema}.${manyEntity}|${manyCol}`;
  const one = `${oneCat}.${oneSchema}.${oneEntity}|${oneCol}`;
  const sig = lc(`${many}->${one}`);
  let changed = false;
  for (const h of hosts.values()) {
    const matches = getOrphanMap(h).get(sig);
    if (!matches) continue;
    let viewChanged = false;
    for (const rel of matches) {
      const k = orphanKey(h, rel);
      if (knownOrphans.get(k) !== val) {
        knownOrphans.set(k, val);
        viewChanged = true;
      }
    }
    if (viewChanged) {
      clearSql(h);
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
  for (const h of hosts.values()) clearSql(h);
  return '1';
}

// Pure fact tables across all defined views (tables on the many side of a relationship and not on
// the one side of any relationship), one per line as "cat\tschema\tentity" (lower case). Used by
// the extension to skip fact-scanning key probes.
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

// Drop lazily discovered orphan/row facts (for one catalog, or all views when catalog is '').
function resetFacts(catalog = '') {
  const cat = lc(catalog);
  if (!cat) {
    knownOrphans.clear();
    knownRows.clear();
    for (const h of hosts.values()) clearSql(h);
    return '';
  }
  const prefix = `${cat}\u0000`;
  for (const k of [...knownOrphans.keys()]) if (k.startsWith(prefix)) knownOrphans.delete(k);
  for (const k of [...knownRows.keys()]) if (k.startsWith(prefix)) knownRows.delete(k);
  for (const h of hosts.values()) {
    if (!h.lake?.size) continue;
    if ([...h.lake.values()].some(l => lc(l.catalog) === cat)) {
      // a relationship between two catalogs is kept by its view
      const own = `view:${keyOf(h)}\u0000`;
      for (const k of [...knownOrphans.keys()]) if (k.startsWith(own)) knownOrphans.delete(k);
      clearSql(h);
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
      orphans: rel => orphanFact(h, rel),
      tableRows: t => (factScope === null ? undefined : lookupRows(h, t)),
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
}

// The views' names, one per line, lower case: the extension calls rewrite only for a text
// that says SEMANTIC or holds one of them.
const names = () => views.list().map(v => lc(v.name)).join('\n');

globalThis.dax_sql = {
  define: changing(define),
  rewrite: (sql, dry) => (dry === 'dry' ? inScope('', () => rewrite(sql, true)) : changing(rewrite)(sql)),
  names,
  localize: changing(localize),
  // the lines define gives after its first, for REFRESH's attach
  catalogs: name => {
    const h = host(name);
    return ['refresh', ...catalogLines(h)].join('\n');
  },
  offline: name => host(name).offline ?? '',
  set_catalog: changing(setCatalog),
  data_as_of: name => dataAsOf(host(name)),
  warnings: name => host(name).warnings,
  // each compiles with the facts of `scope`, '' for none (inScope)
  bind_sql: (scope, ...args) => inScope(scope, () => bindSql(...args)),
  bind_sql_probed: (scope, sql, answers, ...args) =>
    inScope(scope, () => keepReply(answers, ['sql', sql, ...args], () => bindSqlProbed(sql, answers, ...args))),
  compile_dax: (scope, ...args) => inScope(scope, () => compileDax(...args)),
  compile_dax_probed: (scope, name, dax, answers, ...args) =>
    inScope(scope, () => keepReply(answers, ['dax', name, dax, ...args], () => compileDaxProbed(name, dax, answers, ...args))),
  trailing_spaces_sql: trailingSpacesSql,
  record_orphan: changing((scope, ...args) => inScope(scope, () => recordOrphan(...args))),
  set_table_rows: changing(setTableRows),
  fact_tables: factTables,
  reset_facts: changing(resetFacts),
  statement,
  // the files of a folder (one path per line, relative to it) readModel reads, one per line (#35)
  model_files: list => modelFiles(String(list).split('\n').filter(Boolean)).join('\n'),
  forget: changing(forget),
};
