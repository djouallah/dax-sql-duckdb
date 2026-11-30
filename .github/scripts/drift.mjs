// The SQL dax-sql gives for each query, in Node: js/glue.js with dax-sql's files as the submodule
// has them, the same code the extension embeds. drift.py compares it with what the extension's
// dax_sql_rewrite() gives, so the extension cannot drift from dax-sql (EXTENSION.md, The compiler
// does not drift from dax-sql).
//
//   node drift.mjs <out.json> [--catalogs <catalogs.json>] <view>=<model file> ... -- <queries.sql> ...
//
// catalogs.json ({ <lakehouse item>: <catalog> }) is the catalog the extension attached each
// lakehouse as (SHOW SEMANTIC VIEWS' tables_from); the glue in Node is given the same, so both
// write the same SQL.
//
// A queries file holds one query a paragraph; comment lines are dropped. Needs dax-sql resolvable
// as a package: node_modules/dax-sql/{src,formats} linked to the submodule's.
import { readFileSync, writeFileSync } from 'node:fs';

await import('../../js/glue.js');
const api = globalThis.dax_sql;

const args = process.argv.slice(2);
const out = args.shift();
const catalogs = args[0] === '--catalogs' ? (args.shift(), JSON.parse(readFileSync(args.shift(), 'utf8'))) : {};
const split = args.indexOf('--');
const views = args.slice(0, split);
const files = args.slice(split + 1);

for (const v of views) {
  const [name, path] = v.split('=');
  api.define('memory', 'main', name, path, readFileSync(path, 'utf8'), 'create');
}
for (const [item, catalog] of Object.entries(catalogs)) api.set_catalog(item, catalog);

const queries = files.flatMap(f => readFileSync(f, 'utf8')
  .split(/\r?\n\s*\r?\n/)
  .map(p => p.split(/\r?\n/).filter(l => !/^\s*--/.test(l)).join('\n').trim())
  .filter(Boolean));

const results = queries.map(query => ({ query, sql: api.rewrite(query, 'dry') || query }));
writeFileSync(out, JSON.stringify(results, null, 1));
console.log(`${results.length} queries rewritten by dax-sql in Node`);
