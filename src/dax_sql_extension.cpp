#define DUCKDB_EXTENSION_MAIN

#include "dax_sql_extension.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/storage/table_storage_info.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/parser_options.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "dax_sql_grammar.hpp"
#include "js_engine.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <iomanip>
#include <locale>
#include <map>
#include <sstream>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>

namespace duckdb {

//! A dimension subquery's keys, distinct and in order (InlineKeys)
struct DimensionKeys {
	vector<Value> keys;
};

static bool IsIdentChar(unsigned char c) {
	return std::isalnum(c) || c == '_' || c == '$' || c >= 0x80;
}

//! Whether `needle` appears in `haystack` at identifier boundaries (when `needle` starts/ends with
//! an identifier character). Prevents substrings like `nem` in `cinema` from triggering the parser
//! override and QuickJS (#16).
static bool ContainsIdentifier(const string &haystack, const string &needle) {
	if (needle.empty() || needle.size() > haystack.size()) {
		return false;
	}
	bool check_left = IsIdentChar(static_cast<unsigned char>(needle.front()));
	bool check_right = IsIdentChar(static_cast<unsigned char>(needle.back()));
	for (size_t pos = haystack.find(needle); pos != string::npos; pos = haystack.find(needle, pos + 1)) {
		if (check_left && pos > 0 && IsIdentChar(static_cast<unsigned char>(haystack[pos - 1]))) {
			continue;
		}
		auto end = pos + needle.size();
		if (check_right && end < haystack.size() && IsIdentChar(static_cast<unsigned char>(haystack[end]))) {
			continue;
		}
		return true;
	}
	return false;
}

static constexpr int64_t PROBE_MAX_TABLE_ROWS = 250000;

static string TableIdKey(const string &cat, const string &schema, const string &table) {
	return StringUtil::Lower(cat) + '\0' + StringUtil::Lower(schema) + '\0' + StringUtil::Lower(table);
}

static string QualifiedTableSql(const string &cat, const string &schema, const string &table) {
	string out;
	if (!cat.empty()) {
		out += KeywordHelper::WriteQuoted(cat, '"') + ".";
	}
	if (!schema.empty()) {
		out += KeywordHelper::WriteQuoted(schema, '"') + ".";
	}
	out += KeywordHelper::WriteQuoted(table, '"');
	return out;
}

//! What CollectExternalViews found in the native catalogs, and of which catalogs: the same while every
//! database is the one it was, under its name, with no catalog change committed since
struct ExternalViewScan {
	struct Database {
		weak_ptr<AttachedDatabase> database;
		string name;
		//! Its catalog's version; not valid for a catalog that is not DuckDB's, which is not scanned
		optional_idx version;
	};
	struct View {
		string db, schema, name;
	};

	bool Matches(const vector<Database> &current) const {
		if (scanned.size() != current.size()) {
			return false;
		}
		for (idx_t i = 0; i < scanned.size(); i++) {
			auto was = scanned[i].database.lock();
			if (!was || was != current[i].database.lock() || scanned[i].name != current[i].name ||
			    scanned[i].version != current[i].version) {
				return false;
			}
		}
		return true;
	}

	vector<Database> scanned;
	vector<View> views;
	//! Every table and view of the native catalogs, the native catalogs, and all of them
	std::set<string> tables, native, databases;
};

// The extension's state for one database: the compiler and glue in QuickJS, and the views' names
// (lower case), so a statement that names none skips the JS.
struct DaxSqlState {
	JsEngine js;
	std::mutex names_lock;
	vector<string> names;
	//! Pure fact tables across defined views (`cat\0schema\0entity`, lower case) from glue.js
	std::set<string> fact_tables;
	//! The lakehouses' and workspaces' names by GUID (lower case), from OneLake's blob listings
	std::mutex lakes_lock;
	unordered_map<string, string> display;
	//! The catalogs the extension attached, by name (lower case): a catalog of that name is the
	//! extension's to attach afresh while it is that database; any other is the session's, read as it
	//! is (AttachedLakes)
	std::map<string, weak_ptr<AttachedDatabase>> attached;
	//! A dimension's keys, by the subquery that reads them as DuckDB prints it (InlineKeys): kept
	//! for the session, dropped when a lakehouse is attached again (REFRESH)
	std::mutex keys_lock;
	std::unordered_map<string, shared_ptr<DimensionKeys>> keys;
	//! A scalar subquery's value, by the subquery as DuckDB prints it (InlineKeys), kept as the keys
	std::unordered_map<string, Value> scalars;
	//! 2-stage key probe answers by dax-sql probe key (`keys:<fnv64>` -> JSON value), those of each
	//! scope (FactScope) apart, kept for the session and dropped on REFRESH (#15, #43)
	std::unordered_map<string, std::unordered_map<string, string>> probe_cache;
	//! Approximate row counts by physical table key (`cat\0schema\0table`, lower case)
	std::unordered_map<string, int64_t> table_rows;
	//! External file views (read_parquet/delta_scan/...) seen in duckdb_views(): key -> SQL text
	std::unordered_map<string, string> ext_view_sqls;
	//! The last scan for them, used again while the catalogs are the same
	shared_ptr<const ExternalViewScan> ext_view_scan;
	bool native_rows_loaded = false;
	//! The session's first database: a view kept there reads its tables on the search path; one
	//! kept in another database reads them in it
	string home;

	string Own(const string &db) const {
		return StringUtil::Lower(db) == StringUtil::Lower(home) ? "" : db;
	}

	void RefreshNames() {
		auto text = js.Call("names", {});
		auto facts_text = js.Call("fact_tables", {});
		std::set<string> facts;
		for (auto &line : StringUtil::Split(facts_text, '\n')) {
			if (line.empty()) {
				continue;
			}
			auto p1 = line.find('\t');
			auto p2 = p1 == string::npos ? string::npos : line.find('\t', p1 + 1);
			if (p1 != string::npos && p2 != string::npos) {
				facts.insert(TableIdKey(line.substr(0, p1), line.substr(p1 + 1, p2 - p1 - 1), line.substr(p2 + 1)));
			}
		}
		std::lock_guard<std::mutex> guard(names_lock);
		names = StringUtil::Split(text, '\n');
		fact_tables = std::move(facts);
	}

	bool IsFactTable(const string &cat, const string &schema, const string &table) {
		auto k1 = TableIdKey(cat, schema, table);
		auto k2 = TableIdKey("", schema, table);
		auto k3 = TableIdKey("", "", table);
		std::lock_guard<std::mutex> guard(names_lock);
		return fact_tables.count(k1) || fact_tables.count(k2) || fact_tables.count(k3);
	}

	bool MightBeOurs(const string &query) {
		auto lower = StringUtil::Lower(query);
		if (ContainsIdentifier(lower, "semantic")) {
			return true;
		}
		std::lock_guard<std::mutex> guard(names_lock);
		for (auto &name : names) {
			if (name.empty()) {
				continue;
			}
			if (ContainsIdentifier(lower, name)) {
				return true;
			}
			if (name.find('"') != string::npos && ContainsIdentifier(lower, StringUtil::Replace(name, "\"", "\"\""))) {
				return true;
			}
		}
		return false;
	}
};

struct DaxSqlFunctionInfo : public TableFunctionInfo {
	explicit DaxSqlFunctionInfo(shared_ptr<DaxSqlState> state_p) : state(std::move(state_p)) {
	}
	shared_ptr<DaxSqlState> state;
};

// Set while the extension runs statements of its own (the stored rows, SHOW's rows, the keys):
// their errors are theirs, not a model query's.
static thread_local bool framing = false;

//! While it lives, the statements the extension runs are its own (`framing`)
struct Framing {
	Framing() : was(framing) {
		framing = true;
	}
	~Framing() {
		framing = was;
	}
	bool was;
};

static string JsonString(const string &s);

//! What a connection of the extension's own takes from the caller's, so that a name in a subquery it
//! runs is the table the caller's query reads: the search path and the default database (USE)
struct CallerSession {
	explicit CallerSession(ClientContext &context)
	    : db(context.db), paths(ClientData::Get(context).catalog_search_path->GetSetPaths()),
	      default_database(ClientData::Get(context).default_database) {
	}

	unique_ptr<Connection> Connect() const {
		auto con = make_uniq<Connection>(*db);
		auto &data = ClientData::Get(*con->context);
		data.default_database = default_database;
		data.catalog_search_path = make_uniq<CatalogSearchPath>(*con->context, paths);
		return con;
	}

	//! Its text, in front of a subquery's in the caches' keys
	string Key() const {
		return default_database.GetIdentifierName() + '\n' + CatalogSearchEntry::ListToString(paths) + '\n';
	}

	shared_ptr<DatabaseInstance> db;
	vector<CatalogSearchEntry> paths;
	Identifier default_database;
};

//===--------------------------------------------------------------------===//
// Model queries: plain SQL that DuckDB parses, and that fails to bind on the view's name. On that
// error the statement's own text goes to the glue (dax-sql's compileStatement for each model query
// in it, DESCRIBE v as its rows); the SQL that comes back is parsed, its body put in the
// statement's place, and DuckDB binds it again. The extension's own statements are grammar rules
// (dax_sql_grammar.cpp).
//===--------------------------------------------------------------------===//
static unique_ptr<SQLStatement> ParseOne(ClientContext &context, const string &sql) {
	// the connection's parser settings
	auto options = ParserOptions::Builtin();
	options.identifier_case_mode = Settings::Get<PreserveIdentifierCaseSetting>(context);
	options.integer_division = Settings::Get<IntegerDivisionSetting>(context);
	options.regex_match_operator_semantics = Settings::Get<RegexMatchOperatorSemanticsSetting>(context);
	options.max_expression_depth = Settings::Get<MaxExpressionDepthSetting>(context);
	Parser parser(options);
	parser.ParseQuery(sql);
	if (parser.statements.size() != 1) {
		return nullptr;
	}
	return std::move(parser.statements[0]);
}

//! The body of `fresh` in place of `statement`'s: both the same kind of statement, parsed from the
//! same text but for its model queries
static bool SwapBody(SQLStatement &statement, SQLStatement &fresh) {
	if (statement.type != fresh.type) {
		return false;
	}
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
		statement.Cast<SelectStatement>().node = std::move(fresh.Cast<SelectStatement>().node);
		break;
	case StatementType::EXPLAIN_STATEMENT:
		statement.Cast<ExplainStatement>().stmt = std::move(fresh.Cast<ExplainStatement>().stmt);
		break;
	case StatementType::CREATE_STATEMENT:
		statement.Cast<CreateStatement>().info = std::move(fresh.Cast<CreateStatement>().info);
		break;
	case StatementType::INSERT_STATEMENT:
		statement.Cast<InsertStatement>().node = std::move(fresh.Cast<InsertStatement>().node);
		break;
	case StatementType::COPY_STATEMENT:
		statement.Cast<CopyStatement>().info = std::move(fresh.Cast<CopyStatement>().info);
		break;
	case StatementType::PREPARE_STATEMENT:
		statement.Cast<PrepareStatement>().statement = std::move(fresh.Cast<PrepareStatement>().statement);
		break;
	default:
		return false;
	}
	statement.named_param_map = fresh.named_param_map;
	statement.has_anonymous_parameters = fresh.has_anonymous_parameters;
	return true;
}

static vector<vector<string>> QueryRows(Connection &con, const string &sql);

//===--------------------------------------------------------------------===//
// A dimension's filter as the fact's keys (EXTENSION.md, Keys from a dimension). dax-sql
// filters a fact by a dimension with an inner join to the dimension's keys that pass the filter:
//   fact JOIN (SELECT DISTINCT key FROM (dimension) WHERE ...) AS r ON (fact_key = key)
// The join's side of keys reads OneLake tables only, whose metadata the attached catalog keeps for
// the session, so its keys stay the same until REFRESH: they are read once (and kept, by the
// subquery's text), and the join's
// condition is given them as constants: false when there are none, the keys themselves when they
// are few, their range otherwise. The rows are the same (a = b and b in K: a in K); the fact's
// scan gets a filter it can skip files with. DuckDB 2.0.1 skips none for a join's keys alone,
// and none at all when there are no keys.
//===--------------------------------------------------------------------===//
static constexpr idx_t INLINE_KEYS = 1000;
//! The most rows a keys' subquery is read for: a dimension's, not a fact's
static constexpr idx_t READ_KEYS = 1000000;

static bool IsAllowedLakeTable(const std::set<string> &lakes, const string &cat, const string &sch, const string &tbl) {
	// a temporary table of that name is what the query reads, and the extension's connections see none
	if (cat.empty() && lakes.count("t:" + tbl)) {
		return false;
	}
	if (lakes.count("*") || lakes.count(cat)) {
		return true;
	}
	return lakes.count("v:" + TableIdKey(cat, sch, tbl)) > 0;
}

//! Whether an expression calls a function whose value changes by itself (the time, random()) or with
//! the session (getvariable): what a subquery holding one gives is not kept. A subquery inside it is
//! the caller's to check.
static bool IsVolatile(const ParsedExpression &expr) {
	static const std::set<string> FUNCTIONS = {"now",
	                                           "today",
	                                           "current_date",
	                                           "current_time",
	                                           "current_timestamp",
	                                           "current_localtime",
	                                           "current_localtimestamp",
	                                           "get_current_time",
	                                           "get_current_timestamp",
	                                           "transaction_timestamp",
	                                           "localtime",
	                                           "localtimestamp",
	                                           "random",
	                                           "setseed",
	                                           "uuid",
	                                           "uuidv4",
	                                           "uuidv7",
	                                           "gen_random_uuid",
	                                           "nextval",
	                                           "currval",
	                                           "getvariable",
	                                           "current_setting"};
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION &&
	    FUNCTIONS.count(StringUtil::Lower(expr.Cast<FunctionExpression>().FunctionName().GetIdentifierName()))) {
		return true;
	}
	// current_date and the like are parsed as a column's name
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &column = expr.Cast<ColumnRefExpression>();
		return !column.IsQualified() && FUNCTIONS.count(StringUtil::Lower(column.GetColumnName().GetIdentifierName()));
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { found = found || IsVolatile(child); });
	return found;
}

//! Whether a table reference reads nothing but the tables of a lakehouse the extension attached,
//! an external file view (read_parquet/delta_scan/...), or a CTE defined within the same probe query.
static bool ReadsLakeOnly(TableRef &ref, bool &ok, const std::set<string> &lakes, const std::set<string> &ctes) {
	switch (ref.type) {
	case TableReferenceType::BASE_TABLE: {
		auto &qn = ref.Cast<BaseTableRef>().GetQualifiedName();
		auto cat = StringUtil::Lower(qn.Catalog().GetIdentifierName());
		auto sch = StringUtil::Lower(qn.Schema().GetIdentifierName());
		auto tbl = StringUtil::Lower(qn.Name().GetIdentifierName());
		if (cat.empty() && sch.empty() && ctes.count(tbl)) {
			break;
		}
		if (!IsAllowedLakeTable(lakes, cat, sch, tbl)) {
			ok = false;
		}
		break;
	}
	case TableReferenceType::SUBQUERY:
	case TableReferenceType::JOIN:
	case TableReferenceType::EMPTY_FROM:
		break;
	default:
		ok = false;
		break;
	}
	return ok;
}

// Every table reference in a node, however deep (DuckDB's enumeration visits each one, nested
// joins, CTEs and subqueries included), checked with ReadsLakeOnly. When `allow_cte` is false
// (AST subqueries extracted from an outer statement), CTEs and nested expression subqueries are
// rejected; when `allow_cte` is true (standalone probe SQL from dax-sql), CTEs defined on the node
// and lake-only expression subqueries are checked recursively.
static void CheckLake(QueryNode &node, bool &ok, const std::set<string> &lakes, bool allow_cte = false,
                      const std::set<string> *outer_ctes = nullptr) {
	if (!ok) {
		return;
	}
	if (node.type != QueryNodeType::SELECT_NODE && (!allow_cte || node.type != QueryNodeType::SET_OPERATION_NODE)) {
		ok = false;
		return;
	}
	if (!allow_cte && !node.cte_map.map.empty()) {
		ok = false;
		return;
	}
	if (node.type == QueryNodeType::SELECT_NODE && !node.Cast<SelectNode>().from_table) {
		ok = false;
		return;
	}
	std::set<string> ctes;
	if (outer_ctes) {
		ctes = *outer_ctes;
	}
	if (allow_cte) {
		for (auto &kv : node.cte_map.map) {
			ctes.insert(StringUtil::Lower(kv.first.GetIdentifierName()));
		}
	}
	auto check_subquery = [&](const ParsedExpression &expr) {
		if (!allow_cte) {
			ok = false;
			return;
		}
		auto &sub = expr.Cast<SubqueryExpression>().Subquery();
		if (!sub || !sub->node) {
			ok = false;
			return;
		}
		CheckLake(*sub->node, ok, lakes, true, &ctes);
	};
	auto expressions = [&](unique_ptr<ParsedExpression> &child) {
		if (IsVolatile(*child)) {
			ok = false;
			return;
		}
		ParsedExpressionIterator::VisitExpressionClass(*child, ExpressionClass::SUBQUERY, check_subquery);
	};
	auto refs = [&](TableRef &ref) {
		ReadsLakeOnly(ref, ok, lakes, ctes);
	};
	ParsedExpressionIterator::EnumerateQueryNodeChildren(node, expressions, refs);
}

//! The name a select list's only column has (its alias, or the column it reads)
static string OnlyColumn(SelectStatement &statement) {
	if (statement.node->type != QueryNodeType::SELECT_NODE) {
		return "";
	}
	auto &select = statement.node->Cast<SelectNode>();
	if (select.select_list.size() != 1) {
		return "";
	}
	auto &e = *select.select_list[0];
	if (!e.GetAlias().empty()) {
		return e.GetAlias().GetIdentifierName();
	}
	if (e.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		return e.Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName();
	}
	return "";
}

//! A join whose one side is a lakehouse subquery of keys: the subquery, and the condition's side that
//! is the fact's key
struct KeyJoin {
	JoinRef *join;
	SubqueryRef *keys;
	idx_t fact_side; // 0: the condition's left names the fact's key, 1: its right
};

static void FindKeyJoins(QueryNode &node, vector<KeyJoin> &found, const std::set<string> &lakes);

static void FindKeyJoinsIn(TableRef &ref, vector<KeyJoin> &found, const std::set<string> &lakes) {
	if (ref.type == TableReferenceType::JOIN) {
		auto &join = ref.Cast<JoinRef>();
		if (join.type == JoinType::INNER && join.ref_type == JoinRefType::REGULAR && join.condition &&
		    join.condition->GetExpressionType() == ExpressionType::COMPARE_EQUAL) {
			auto &eq = join.condition->Cast<ComparisonExpression>();
			auto &a = eq.Left(), &b = eq.Right();
			bool columns = a.GetExpressionClass() == ExpressionClass::COLUMN_REF &&
			               b.GetExpressionClass() == ExpressionClass::COLUMN_REF;
			for (idx_t side = 0; columns && side < 2; side++) {
				auto &keys = side == 0 ? join.right : join.left;
				if (keys->type != TableReferenceType::SUBQUERY) {
					continue;
				}
				auto &sub = keys->Cast<SubqueryRef>();
				auto column = OnlyColumn(*sub.subquery);
				auto &ca = a.Cast<ColumnRefExpression>(), &cb = b.Cast<ColumnRefExpression>();
				if (column.empty() || ca.IsQualified() || cb.IsQualified()) {
					continue;
				}
				auto l = ca.GetColumnName().GetIdentifierName();
				auto r = cb.GetColumnName().GetIdentifierName();
				// the condition's side that is not the keys' column is the fact's key
				idx_t fact_side = r == column && l != column ? 0 : l == column && r != column ? 1 : 2;
				if (fact_side == 2) {
					continue;
				}
				bool ok = true;
				CheckLake(*sub.subquery->node, ok, lakes);
				if (ok) {
					found.push_back({&join, &sub, fact_side});
				}
			}
		}
	}
}

// Every join in a node, however deep: DuckDB's enumeration visits each table reference once (in
// CTEs, nested joins and subqueries too); a subquery in an expression is walked as a node of its own.
static void FindKeyJoins(QueryNode &node, vector<KeyJoin> &found, const std::set<string> &lakes) {
	auto subquery = [&](ParsedExpression &e) {
		auto &sub = e.Cast<SubqueryExpression>().SubqueryMutable();
		if (sub && sub->node) {
			FindKeyJoins(*sub->node, found, lakes);
		}
	};
	auto expressions = [&](unique_ptr<ParsedExpression> &child) {
		ParsedExpressionIterator::VisitExpressionClassMutable(*child, ExpressionClass::SUBQUERY, subquery);
	};
	auto refs = [&](TableRef &ref) {
		FindKeyJoinsIn(ref, found, lakes);
	};
	ParsedExpressionIterator::EnumerateQueryNodeChildren(node, expressions, refs);
}

//! The keys a dimension subquery gives (its one column's values, NULL left out), read once: its tree
//! run as it is, a copy of it, by the extension's own connection. Kept by the subquery as DuckDB
//! prints it, until REFRESH. Null when they could not be read, or are too many to hold.
static shared_ptr<DimensionKeys> ReadKeys(ClientContext &context, DaxSqlState &state, SubqueryRef &sub) {
	CallerSession session(context);
	auto key = session.Key() + sub.subquery->ToString();
	{
		std::lock_guard<std::mutex> guard(state.keys_lock);
		auto it = state.keys.find(key);
		if (it != state.keys.end()) {
			return it->second;
		}
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = sub.subquery->node->Copy();
	auto con = session.Connect();
	auto result = con->Query(std::move(statement));
	if (result->HasError() || result->ColumnCount() != 1) {
		return nullptr;
	}
	auto found = make_shared_ptr<DimensionKeys>();
	std::set<Value> distinct;
	idx_t rows = 0;
	while (auto chunk = result->Fetch()) {
		rows += chunk->size();
		if (rows > READ_KEYS) {
			return nullptr;
		}
		for (idx_t r = 0; r < chunk->size(); r++) {
			auto v = chunk->GetValue(0, r);
			if (!v.IsNull()) {
				distinct.insert(std::move(v));
			}
		}
	}
	if (result->HasError()) {
		return nullptr;
	}
	found->keys.assign(distinct.begin(), distinct.end());
	std::lock_guard<std::mutex> guard(state.keys_lock);
	if (state.keys.size() > 2000) {
		state.keys.clear();
	}
	state.keys[key] = found;
	return found;
}

//! A scalar subquery's value, if it reads only lakehouse tables: run once (a copy of its tree, by
//! the extension's own connection) and kept by the subquery as DuckDB prints it, until REFRESH.
//! False when it does not read so, or does not give exactly one row.
static bool ReadScalar(ClientContext &context, DaxSqlState &state, SelectStatement &sub, Value &value,
                       const std::set<string> &lakes) {
	bool ok = true;
	CheckLake(*sub.node, ok, lakes);
	if (!ok || OnlyColumn(sub).empty()) {
		return false;
	}
	CallerSession session(context);
	auto key = session.Key() + sub.ToString();
	{
		std::lock_guard<std::mutex> guard(state.keys_lock);
		auto it = state.scalars.find(key);
		if (it != state.scalars.end()) {
			value = it->second;
			return true;
		}
	}
	auto statement = make_uniq<SelectStatement>();
	statement->node = sub.node->Copy();
	auto con = session.Connect();
	auto result = con->Query(std::move(statement));
	if (result->HasError() || result->ColumnCount() != 1) {
		return false;
	}
	idx_t rows = 0;
	Value found;
	while (auto chunk = result->Fetch()) {
		if (chunk->size() == 0) {
			continue;
		}
		rows += chunk->size();
		if (rows > 1) {
			return false;
		}
		found = chunk->GetValue(0, 0);
	}
	// one row: its value, typed as it was read (no row would be an untyped NULL: left as it is)
	if (result->HasError() || rows != 1) {
		return false;
	}
	std::lock_guard<std::mutex> guard(state.keys_lock);
	if (state.scalars.size() > 2000) {
		state.scalars.clear();
	}
	state.scalars[key] = found;
	value = std::move(found);
	return true;
}

//! An uncorrelated EXISTS (or NOT EXISTS) that reads only lakehouse tables, as its answer: run once
//! (a copy of it, alone in a SELECT, by the extension's own connection) and kept by the subquery as
//! DuckDB prints it, until REFRESH. dax-sql's test of DAX's blank row is one: whether a fact holds a
//! key its dimension lacks (fact LEFT JOIN dimension WHERE the dimension's key IS NULL), a scan of
//! the fact's whole key column that the first query needing it pays and the next ones skip. False
//! when it reads other tables, or is correlated (alone it does not bind).
//! A physical relationship detected from dax-sql's orphan check EXISTS AST:
//! EXISTS (SELECT * FROM (SELECT t1."mk" AS _c1 FROM cat.sch.many) LEFT JOIN (SELECT t2."ok" AS _c2 FROM cat.sch.one)
//! ON _c2 = _c1 WHERE _c2 IS NULL)
struct OrphanTarget {
	string many_cat, many_schema, many_table, many_col;
	string one_cat, one_schema, one_table, one_col;
};

//! Resolves `alias_col` from a single-table subquery `SELECT t."phys" AS alias_col FROM cat.sch.tbl`
static bool ResolveSingleTableCol(TableRef &ref, const string &alias_col, string &cat, string &schema, string &table,
                                  string &col) {
	if (ref.type != TableReferenceType::SUBQUERY) {
		return false;
	}
	auto &sub = ref.Cast<SubqueryRef>().subquery;
	if (!sub || !sub->node || sub->node->type != QueryNodeType::SELECT_NODE) {
		return false;
	}
	auto &sel = sub->node->Cast<SelectNode>();
	if (sel.where_clause || !sel.from_table || sel.from_table->type != TableReferenceType::BASE_TABLE) {
		return false;
	}
	auto &qn = sel.from_table->Cast<BaseTableRef>().GetQualifiedName();
	cat = qn.Catalog().GetIdentifierName();
	schema = qn.Schema().GetIdentifierName();
	table = qn.Name().GetIdentifierName();
	if (table.empty()) {
		return false;
	}
	for (auto &item : sel.select_list) {
		if (item->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			continue;
		}
		auto &cr = item->Cast<ColumnRefExpression>();
		auto out_name =
		    item->GetAlias().empty() ? cr.GetColumnName().GetIdentifierName() : item->GetAlias().GetIdentifierName();
		if (StringUtil::CIEquals(out_name, alias_col)) {
			col = cr.GetColumnName().GetIdentifierName();
			return !col.empty();
		}
	}
	return false;
}

//! Detects dax-sql's orphanTest(one, many) EXISTS shape so its result can be fed back via setFacts (#17)
static bool ExtractOrphanJoin(SelectStatement &sub, OrphanTarget &out) {
	if (!sub.node || sub.node->type != QueryNodeType::SELECT_NODE) {
		return false;
	}
	auto &sel = sub.node->Cast<SelectNode>();
	if (!sel.from_table || sel.from_table->type != TableReferenceType::JOIN || !sel.where_clause) {
		return false;
	}
	if (sel.where_clause->GetExpressionType() != ExpressionType::OPERATOR_IS_NULL) {
		return false;
	}
	auto &is_null = sel.where_clause->Cast<OperatorExpression>();
	if (is_null.GetChildren().size() != 1 ||
	    is_null.GetChildren()[0]->GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	auto &null_cr = is_null.GetChildren()[0]->Cast<ColumnRefExpression>();
	if (null_cr.IsQualified()) {
		return false;
	}
	auto one_alias = null_cr.GetColumnName().GetIdentifierName();
	auto &join = sel.from_table->Cast<JoinRef>();
	if (join.type != JoinType::LEFT || !join.condition ||
	    join.condition->GetExpressionType() != ExpressionType::COMPARE_EQUAL) {
		return false;
	}
	auto &eq = join.condition->Cast<ComparisonExpression>();
	if (eq.Left().GetExpressionClass() != ExpressionClass::COLUMN_REF ||
	    eq.Right().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
		return false;
	}
	auto &ca = eq.Left().Cast<ColumnRefExpression>(), &cb = eq.Right().Cast<ColumnRefExpression>();
	if (ca.IsQualified() || cb.IsQualified()) {
		return false;
	}
	auto a = ca.GetColumnName().GetIdentifierName(), b = cb.GetColumnName().GetIdentifierName();
	string many_alias;
	if (StringUtil::CIEquals(a, one_alias) && !StringUtil::CIEquals(b, one_alias)) {
		many_alias = b;
	} else if (StringUtil::CIEquals(b, one_alias) && !StringUtil::CIEquals(a, one_alias)) {
		many_alias = a;
	} else {
		return false;
	}
	return ResolveSingleTableCol(*join.left, many_alias, out.many_cat, out.many_schema, out.many_table, out.many_col) &&
	       ResolveSingleTableCol(*join.right, one_alias, out.one_cat, out.one_schema, out.one_table, out.one_col);
}

static bool ReadExists(ClientContext &context, DaxSqlState &state, ParsedExpression &expr, SelectStatement &sub,
                       Value &value, const std::set<string> &lakes,
                       vector<std::pair<OrphanTarget, bool>> *discovered_orphans = nullptr) {
	bool ok = true;
	CheckLake(*sub.node, ok, lakes);
	if (!ok) {
		return false;
	}
	CallerSession session(context);
	auto key = session.Key() + "EXISTS " + expr.ToString();
	{
		std::lock_guard<std::mutex> guard(state.keys_lock);
		auto it = state.scalars.find(key);
		if (it != state.scalars.end()) {
			value = it->second;
			return true;
		}
	}
	auto node = make_uniq<SelectNode>();
	auto test = expr.Copy();
	test->ClearAlias();
	node->select_list.push_back(std::move(test));
	node->from_table = make_uniq<EmptyTableRef>();
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(node);
	auto con = session.Connect();
	auto result = con->Query(std::move(statement));
	if (result->HasError() || result->ColumnCount() != 1) {
		return false;
	}
	auto chunk = result->Fetch();
	if (result->HasError() || !chunk || chunk->size() != 1) {
		return false;
	}
	auto found = chunk->GetValue(0, 0);
	if (found.IsNull()) {
		return false;
	}
	bool bool_val = BooleanValue::Get(found.DefaultCastAs(LogicalType::BOOLEAN));
	found = Value::BOOLEAN(bool_val);
	if (discovered_orphans) {
		OrphanTarget target;
		auto sub_type = expr.Cast<SubqueryExpression>().GetSubqueryType();
		if (ExtractOrphanJoin(sub, target)) {
			bool has_orphans = (sub_type == SubqueryType::NOT_EXISTS) ? !bool_val : bool_val;
			discovered_orphans->emplace_back(std::move(target), has_orphans);
		}
	}
	std::lock_guard<std::mutex> guard(state.keys_lock);
	if (state.scalars.size() > 2000) {
		state.scalars.clear();
	}
	state.scalars[key] = found;
	value = std::move(found);
	return true;
}

//! Candidate lakehouse scalar/EXISTS subquery to prefetch in parallel (#15)
struct ScalarProbeJob {
	string key;
	bool is_exists = false;
	bool is_not_exists = false;
	bool has_orphan = false;
	OrphanTarget orphan;
	unique_ptr<SelectStatement> statement;
};

static void CollectUncachedScalars(DaxSqlState &state, const string &session_key, unique_ptr<ParsedExpression> &expr,
                                   const std::set<string> &lakes, std::set<string> &seen_keys,
                                   vector<ScalarProbeJob> &jobs) {
	if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY) {
		auto &sub = expr->Cast<SubqueryExpression>();
		auto &select = sub.SubqueryMutable();
		auto type = sub.GetSubqueryType();
		if (select && select->node) {
			if (type == SubqueryType::SCALAR) {
				bool ok = true;
				CheckLake(*select->node, ok, lakes);
				if (ok && !OnlyColumn(*select).empty()) {
					auto key = session_key + select->ToString();
					bool cached = false;
					{
						std::lock_guard<std::mutex> guard(state.keys_lock);
						cached = state.scalars.count(key) > 0;
					}
					if (!cached && seen_keys.insert(key).second) {
						ScalarProbeJob job;
						job.key = std::move(key);
						job.statement = make_uniq<SelectStatement>();
						job.statement->node = select->node->Copy();
						jobs.push_back(std::move(job));
					}
					return;
				}
			} else if (type == SubqueryType::EXISTS || type == SubqueryType::NOT_EXISTS) {
				bool ok = true;
				CheckLake(*select->node, ok, lakes);
				if (ok) {
					auto key = session_key + "EXISTS " + expr->ToString();
					bool cached = false;
					{
						std::lock_guard<std::mutex> guard(state.keys_lock);
						cached = state.scalars.count(key) > 0;
					}
					if (!cached && seen_keys.insert(key).second) {
						ScalarProbeJob job;
						job.key = std::move(key);
						job.is_exists = true;
						job.is_not_exists = (type == SubqueryType::NOT_EXISTS);
						job.has_orphan = ExtractOrphanJoin(*select, job.orphan);
						auto node = make_uniq<SelectNode>();
						auto test = expr->Copy();
						test->ClearAlias();
						node->select_list.push_back(std::move(test));
						node->from_table = make_uniq<EmptyTableRef>();
						job.statement = make_uniq<SelectStatement>();
						job.statement->node = std::move(node);
						jobs.push_back(std::move(job));
					}
					return;
				}
			}
			auto inner = [&](unique_ptr<ParsedExpression> &child) {
				CollectUncachedScalars(state, session_key, child, lakes, seen_keys, jobs);
			};
			ParsedExpressionIterator::EnumerateQueryNodeChildren(*select->node, inner);
		}
	}
	auto children = [&](unique_ptr<ParsedExpression> &child) {
		CollectUncachedScalars(state, session_key, child, lakes, seen_keys, jobs);
	};
	ParsedExpressionIterator::EnumerateChildren(*expr, children);
}

//! Runs independent uncached lakehouse scalar / EXISTS probes concurrently (#15) and populates
//! state.scalars + discovered_orphans before InlineScalars substitutes constants.
static void PrefetchScalars(ClientContext &context, DaxSqlState &state, QueryNode &node, const std::set<string> &lakes,
                            vector<std::pair<OrphanTarget, bool>> &discovered_orphans) {
	CallerSession session(context);
	auto session_key = session.Key();
	std::set<string> seen_keys;
	vector<ScalarProbeJob> jobs;
	auto collect = [&](unique_ptr<ParsedExpression> &child) {
		CollectUncachedScalars(state, session_key, child, lakes, seen_keys, jobs);
	};
	ParsedExpressionIterator::EnumerateQueryNodeChildren(node, collect);
	if (jobs.size() <= 1) {
		return;
	}
	struct ProbeOutcome {
		bool ok = false;
		Value value;
	};
	auto run_one = [session](ScalarProbeJob &job) -> ProbeOutcome {
		Framing own;
		ProbeOutcome out;
		auto con = session.Connect();
		auto result = con->Query(std::move(job.statement));
		if (result->HasError() || result->ColumnCount() != 1) {
			return out;
		}
		if (job.is_exists) {
			auto chunk = result->Fetch();
			if (result->HasError() || !chunk || chunk->size() != 1) {
				return out;
			}
			auto found = chunk->GetValue(0, 0);
			if (found.IsNull()) {
				return out;
			}
			out.value = Value::BOOLEAN(BooleanValue::Get(found.DefaultCastAs(LogicalType::BOOLEAN)));
			out.ok = true;
			return out;
		}
		idx_t rows = 0;
		Value found;
		while (auto chunk = result->Fetch()) {
			if (chunk->size() == 0) {
				continue;
			}
			rows += chunk->size();
			if (rows > 1) {
				return out;
			}
			found = chunk->GetValue(0, 0);
		}
		if (result->HasError() || rows != 1) {
			return out;
		}
		out.value = std::move(found);
		out.ok = true;
		return out;
	};
	vector<std::future<ProbeOutcome>> futures;
	futures.reserve(jobs.size());
	for (auto &job : jobs) {
		futures.push_back(std::async(std::launch::async, run_one, std::ref(job)));
	}
	for (idx_t i = 0; i < jobs.size(); i++) {
		auto out = futures[i].get();
		if (!out.ok) {
			continue;
		}
		if (jobs[i].is_exists && jobs[i].has_orphan) {
			bool bool_val = BooleanValue::Get(out.value);
			bool has_orphans = jobs[i].is_not_exists ? !bool_val : bool_val;
			discovered_orphans.emplace_back(jobs[i].orphan, has_orphans);
		}
		std::lock_guard<std::mutex> guard(state.keys_lock);
		if (state.scalars.size() > 2000) {
			state.scalars.clear();
		}
		state.scalars[jobs[i].key] = std::move(out.value);
	}
}

//! Each scalar subquery of an expression that reads only lakehouse tables, as its value (a typed
//! constant): a measure that ignores the query's filters (REMOVEFILTERS) is the same value for
//! every query until REFRESH, and a constant in a filter lets the scan skip files
static void InlineScalars(ClientContext &context, DaxSqlState &state, unique_ptr<ParsedExpression> &expr,
                          const std::set<string> &lakes,
                          vector<std::pair<OrphanTarget, bool>> *discovered_orphans = nullptr) {
	if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY) {
		auto &sub = expr->Cast<SubqueryExpression>();
		auto &select = sub.SubqueryMutable();
		Value value;
		auto type = sub.GetSubqueryType();
		if (select && select->node &&
		    ((type == SubqueryType::SCALAR && ReadScalar(context, state, *select, value, lakes)) ||
		     ((type == SubqueryType::EXISTS || type == SubqueryType::NOT_EXISTS) &&
		      ReadExists(context, state, *expr, *select, value, lakes, discovered_orphans)))) {
			auto constant = ConstantExpression::FromValue(value);
			constant->SetAlias(expr->GetAlias());
			expr = std::move(constant);
			return;
		}
		if (select && select->node) {
			auto inner = [&](unique_ptr<ParsedExpression> &child) {
				InlineScalars(context, state, child, lakes, discovered_orphans);
			};
			ParsedExpressionIterator::EnumerateQueryNodeChildren(*select->node, inner);
		}
	}
	auto children = [&](unique_ptr<ParsedExpression> &child) {
		InlineScalars(context, state, child, lakes, discovered_orphans);
	};
	ParsedExpressionIterator::EnumerateChildren(*expr, children);
}

//! The parsed statement with each dimension's filter given to its join as the fact's keys:
//! the join's condition and false (no key), the fact's key IN (the keys), or BETWEEN the first
//! and the last. Returns true if any new orphan=false fact was recorded in dax-sql (#17).
static bool InlineKeysIn(ClientContext &context, DaxSqlState &state, QueryNode &node, const std::set<string> &lakes,
                         const string &scope);

//! The queries a statement runs: a SELECT's, and the one inside an EXPLAIN, a PREPARE, a CREATE
//! (TABLE AS, VIEW, TYPE AS ENUM: the values a PIVOT with no IN list reads first), an INSERT, a COPY
static void QueriesOf(SQLStatement &statement, vector<reference<QueryNode>> &nodes) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
		if (statement.Cast<SelectStatement>().node) {
			nodes.push_back(*statement.Cast<SelectStatement>().node);
		}
		break;
	case StatementType::EXPLAIN_STATEMENT:
		if (statement.Cast<ExplainStatement>().stmt) {
			QueriesOf(*statement.Cast<ExplainStatement>().stmt, nodes);
		}
		break;
	case StatementType::PREPARE_STATEMENT:
		if (statement.Cast<PrepareStatement>().statement) {
			QueriesOf(*statement.Cast<PrepareStatement>().statement, nodes);
		}
		break;
	case StatementType::CREATE_STATEMENT: {
		auto &info = *statement.Cast<CreateStatement>().info;
		if (info.type == CatalogType::TABLE_ENTRY && info.Cast<CreateTableInfo>().query) {
			QueriesOf(*info.Cast<CreateTableInfo>().query, nodes);
		} else if (info.type == CatalogType::VIEW_ENTRY && info.Cast<CreateViewInfo>().query) {
			QueriesOf(*info.Cast<CreateViewInfo>().query, nodes);
		} else if (info.type == CatalogType::TYPE_ENTRY && info.Cast<CreateTypeInfo>().query) {
			QueriesOf(*info.Cast<CreateTypeInfo>().query, nodes);
		}
		break;
	}
	case StatementType::INSERT_STATEMENT:
		if (statement.Cast<InsertStatement>().node) {
			nodes.push_back(*statement.Cast<InsertStatement>().node);
		}
		break;
	case StatementType::COPY_STATEMENT:
		if (statement.Cast<CopyStatement>().info && statement.Cast<CopyStatement>().info->select_statement) {
			nodes.push_back(*statement.Cast<CopyStatement>().info->select_statement);
		}
		break;
	case StatementType::MULTI_STATEMENT:
		for (auto &each : statement.Cast<MultiStatement>().statements) {
			QueriesOf(*each, nodes);
		}
		break;
	default:
		break;
	}
}

static bool InlineKeys(ClientContext &context, DaxSqlState &state, SQLStatement &statement,
                       const std::set<string> &lakes, const string &scope) {
	bool new_no_orphans = false;
	vector<reference<QueryNode>> nodes;
	QueriesOf(statement, nodes);
	for (auto &node : nodes) {
		if (InlineKeysIn(context, state, node.get(), lakes, scope)) {
			new_no_orphans = true;
		}
	}
	return new_no_orphans;
}

static bool InlineKeysIn(ClientContext &context, DaxSqlState &state, QueryNode &node, const std::set<string> &lakes,
                         const string &scope) {
	// the extension's own statements meanwhile (the keys' subqueries): not model queries
	Framing own;
	bool new_no_orphans = false;
	try {
		// Prefetch independent uncached lakehouse scalar / EXISTS subqueries concurrently (#15),
		// then substitute constants and feed discovered orphan facts back into dax-sql (#17).
		vector<std::pair<OrphanTarget, bool>> discovered_orphans;
		PrefetchScalars(context, state, node, lakes, discovered_orphans);
		auto scalars = [&](unique_ptr<ParsedExpression> &child) {
			InlineScalars(context, state, child, lakes, &discovered_orphans);
		};
		ParsedExpressionIterator::EnumerateQueryNodeChildren(node, scalars);
		for (auto &entry : discovered_orphans) {
			auto &t = entry.first;
			bool has_orphans = entry.second;
			auto changed =
			    state.js.Call("record_orphan", {scope, t.many_cat, t.many_schema, t.many_table, t.many_col, t.one_cat,
			                                    t.one_schema, t.one_table, t.one_col, has_orphans ? "true" : "false"});
			if (!changed.empty() && !has_orphans) {
				new_no_orphans = true;
			}
		}
		vector<KeyJoin> found;
		FindKeyJoins(node, found, lakes);
		for (auto &f : found) {
			auto keys = ReadKeys(context, state, *f.keys);
			if (!keys) {
				continue;
			}
			// a condition given keys already (a join whose two sides are keys) is left so
			if (f.join->condition->GetExpressionType() != ExpressionType::COMPARE_EQUAL) {
				continue;
			}
			auto &eq = f.join->condition->Cast<ComparisonExpression>();
			auto fact = (f.fact_side == 0 ? eq.Left() : eq.Right()).Copy();
			unique_ptr<ParsedExpression> filter;
			if (keys->keys.empty()) {
				filter = ConstantExpression::Boolean(false);
			} else if (keys->keys.size() <= INLINE_KEYS) {
				vector<unique_ptr<ParsedExpression>> in;
				in.push_back(std::move(fact));
				for (auto &v : keys->keys) {
					in.push_back(ConstantExpression::FromValue(v));
				}
				filter = make_uniq<OperatorExpression>(ExpressionType::COMPARE_IN, std::move(in));
			} else {
				auto first = ConstantExpression::FromValue(keys->keys.front());
				auto last = ConstantExpression::FromValue(keys->keys.back());
				filter = make_uniq<BetweenExpression>(std::move(fact), std::move(first), std::move(last));
			}
			f.join->condition = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
			                                                     std::move(f.join->condition), std::move(filter));
		}
	} catch (std::exception &) {
		// a join left as it was is still the same rows
	}
	return new_no_orphans;
}

//===--------------------------------------------------------------------===//
// 2-stage key probe protocol (#15, #43): dax-sql's views.rewrite(sql, { probes, maxKeys })
// discovers closed, selective single-key dimension semi-joins (EXISTS and INNER JOIN) and rewrites
// them cleanly when given host-executed probe results (dropping redundant dim joins and
// short-circuiting empty filters).
//===--------------------------------------------------------------------===//
static void AppendUtf8(string &out, uint32_t cp) {
	if (cp <= 0x7F) {
		out.push_back(static_cast<char>(cp));
	} else if (cp <= 0x7FF) {
		out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else if (cp <= 0xFFFF) {
		out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	} else {
		out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
		out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
	}
}

static bool ParseHex4(const string &s, size_t pos, uint32_t &val) {
	if (pos + 4 > s.size()) {
		return false;
	}
	val = 0;
	for (size_t i = 0; i < 4; i++) {
		char c = s[pos + i];
		val <<= 4;
		if (c >= '0' && c <= '9') {
			val |= static_cast<uint32_t>(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			val |= static_cast<uint32_t>(c - 'a' + 10);
		} else if (c >= 'A' && c <= 'F') {
			val |= static_cast<uint32_t>(c - 'A' + 10);
		} else {
			return false;
		}
	}
	return true;
}

//! Decodes a JSON string literal `"..."` produced by JSON.stringify.
static bool ParseJsonString(const string &json, string &out) {
	if (json.size() < 2 || json.front() != '"' || json.back() != '"') {
		return false;
	}
	out.clear();
	out.reserve(json.size() - 2);
	for (size_t i = 1; i + 1 < json.size(); i++) {
		char c = json[i];
		if (c != '\\') {
			out.push_back(c);
			continue;
		}
		if (++i + 1 >= json.size()) {
			return false;
		}
		switch (json[i]) {
		case '"':
		case '\\':
		case '/':
			out.push_back(json[i]);
			break;
		case 'b':
			out.push_back('\b');
			break;
		case 'f':
			out.push_back('\f');
			break;
		case 'n':
			out.push_back('\n');
			break;
		case 'r':
			out.push_back('\r');
			break;
		case 't':
			out.push_back('\t');
			break;
		case 'u': {
			uint32_t cp = 0;
			if (!ParseHex4(json, i + 1, cp)) {
				return false;
			}
			i += 4;
			if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < json.size() && json[i + 1] == '\\' && json[i + 2] == 'u') {
				uint32_t lo = 0;
				if (ParseHex4(json, i + 3, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
					cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
					i += 6;
				}
			}
			AppendUtf8(out, cp);
			break;
		}
		default:
			return false;
		}
	}
	return true;
}

static bool IsRangeProbeType(const string &type) {
	return type == "int" || type == "double" || type == "decimal" || type == "date" || type == "datetime";
}

//! Encodes a non-null DuckDB Value as a JSON value compatible with dax-sql's probes.js normalizeValue.
static bool JsonProbeValue(const Value &v, const string &probe_type, string &out) {
	try {
		if (probe_type == "int") {
			auto n = BigIntValue::Get(v.DefaultCastAs(LogicalType::BIGINT));
			// Preserve exactness across JSON -> JS Number (Number.MAX_SAFE_INTEGER = 2^53 - 1)
			if (n > 9007199254740991LL || n < -9007199254740991LL) {
				return false;
			}
			out = to_string(n);
			return true;
		}
		if (probe_type == "double" || probe_type == "decimal") {
			auto d = DoubleValue::Get(v.DefaultCastAs(LogicalType::DOUBLE));
			if (!std::isfinite(d)) {
				return false;
			}
			std::ostringstream oss;
			oss.imbue(std::locale::classic());
			oss << std::setprecision(17) << d;
			out = oss.str();
			return true;
		}
		if (probe_type == "bool") {
			out = BooleanValue::Get(v.DefaultCastAs(LogicalType::BOOLEAN)) ? "true" : "false";
			return true;
		}
		out = JsonString(v.ToString());
		return true;
	} catch (std::exception &) {
		return false;
	}
}

//! Executes one closed lakehouse key probe SQL and returns its JSON answer for dax-sql's probes.js:
//!   - [] or [v1, ...] for <= INLINE_KEYS distinct values
//!   - {"min":lo,"max":hi,"hasNull":b,"count":n} for > INLINE_KEYS numeric/date values (up to READ_KEYS)
//!   - {"skip":true} on error, overflow, non-range type > INLINE_KEYS, or unsafe precision.
static string RunKeyProbe(CallerSession session, unique_ptr<SQLStatement> statement, const string &probe_type) {
	Framing own;
	try {
		auto con = session.Connect();
		auto result = con->Query(std::move(statement));
		if (result->HasError() || result->ColumnCount() != 1) {
			return "{\"skip\":true}";
		}
		bool range_type = IsRangeProbeType(probe_type);
		bool has_null = false;
		bool overflowed = false;
		bool has_minmax = false;
		Value min_val;
		Value max_val;
		std::set<Value> distinct;
		idx_t rows = 0;
		while (auto chunk = result->Fetch()) {
			rows += chunk->size();
			if (rows > READ_KEYS) {
				return "{\"skip\":true}";
			}
			for (idx_t r = 0; r < chunk->size(); r++) {
				auto v = chunk->GetValue(0, r);
				if (v.IsNull()) {
					has_null = true;
					continue;
				}
				if (range_type) {
					if (!has_minmax) {
						min_val = v;
						max_val = v;
						has_minmax = true;
					} else {
						if (v < min_val) {
							min_val = v;
						}
						if (v > max_val) {
							max_val = v;
						}
					}
				}
				if (!overflowed) {
					distinct.insert(std::move(v));
					if (distinct.size() > INLINE_KEYS) {
						overflowed = true;
						distinct.clear();
						if (!range_type) {
							return "{\"skip\":true}";
						}
					}
				}
			}
		}
		if (result->HasError()) {
			return "{\"skip\":true}";
		}
		if (!overflowed) {
			string json = "[";
			bool first = true;
			if (has_null) {
				json += "null";
				first = false;
			}
			for (auto &v : distinct) {
				string encoded;
				if (!JsonProbeValue(v, probe_type, encoded)) {
					return "{\"skip\":true}";
				}
				if (!first) {
					json += ",";
				}
				json += encoded;
				first = false;
			}
			json += "]";
			return json;
		}
		if (!range_type || !has_minmax) {
			return "{\"skip\":true}";
		}
		string lo, hi;
		if (!JsonProbeValue(min_val, probe_type, lo) || !JsonProbeValue(max_val, probe_type, hi)) {
			return "{\"skip\":true}";
		}
		return "{\"min\":" + lo + ",\"max\":" + hi + ",\"hasNull\":" + (has_null ? "true" : "false") +
		       ",\"count\":" + to_string(rows) + "}";
	} catch (std::exception &) {
		return "{\"skip\":true}";
	}
}

struct ProbeSpec {
	string key;
	string type;
	string sql;
};

static bool ParseProbedReply(const string &reply, string &sql, vector<ProbeSpec> &probes) {
	if (reply.empty()) {
		return false;
	}
	auto lines = StringUtil::Split(reply, '\n');
	if (lines.empty() || !ParseJsonString(lines[0], sql)) {
		return false;
	}
	probes.clear();
	for (idx_t i = 1; i < lines.size(); i++) {
		if (lines[i].empty()) {
			continue;
		}
		auto parts = StringUtil::Split(lines[i], '\t');
		if (parts.size() != 3) {
			continue;
		}
		ProbeSpec spec;
		if (ParseJsonString(parts[0], spec.key) && ParseJsonString(parts[1], spec.type) &&
		    ParseJsonString(parts[2], spec.sql)) {
			probes.push_back(std::move(spec));
		}
	}
	return true;
}

static string SerializeProbeCache(DaxSqlState &state, const string &scope) {
	std::lock_guard<std::mutex> guard(state.keys_lock);
	auto answers = state.probe_cache.find(scope);
	if (answers == state.probe_cache.end()) {
		return "{}";
	}
	string out = "{";
	bool first = true;
	for (auto &kv : answers->second) {
		if (!first) {
			out += ",";
		}
		out += JsonString(kv.first) + ":" + kv.second;
		first = false;
	}
	out += "}";
	return out;
}

struct PhysicalTableRef {
	string cat;
	string schema;
	string table;
};

//! Collects distinct base tables referenced anywhere in `node` (CTEs and subqueries included),
//! excluding CTE names.
static void CollectBaseTables(QueryNode &node, vector<PhysicalTableRef> &out, std::set<string> &seen,
                              const std::set<string> *outer_ctes = nullptr) {
	std::set<string> ctes;
	if (outer_ctes) {
		ctes = *outer_ctes;
	}
	for (auto &kv : node.cte_map.map) {
		ctes.insert(StringUtil::Lower(kv.first.GetIdentifierName()));
	}
	auto check_subquery = [&](const ParsedExpression &expr) {
		auto &sub = expr.Cast<SubqueryExpression>().Subquery();
		if (sub && sub->node) {
			CollectBaseTables(*sub->node, out, seen, &ctes);
		}
	};
	auto expressions = [&](unique_ptr<ParsedExpression> &child) {
		ParsedExpressionIterator::VisitExpressionClass(*child, ExpressionClass::SUBQUERY, check_subquery);
	};
	auto refs = [&](TableRef &ref) {
		if (ref.type != TableReferenceType::BASE_TABLE) {
			return;
		}
		auto &qn = ref.Cast<BaseTableRef>().GetQualifiedName();
		auto cat = qn.Catalog().GetIdentifierName();
		auto schema = qn.Schema().GetIdentifierName();
		auto table = qn.Name().GetIdentifierName();
		if (table.empty()) {
			return;
		}
		if (cat.empty() && schema.empty() && ctes.count(StringUtil::Lower(table))) {
			return;
		}
		auto key = TableIdKey(cat, schema, table);
		if (seen.insert(key).second) {
			out.push_back({std::move(cat), std::move(schema), std::move(table)});
		}
	};
	ParsedExpressionIterator::EnumerateQueryNodeChildren(node, expressions, refs);
}

static void ClearSessionCaches(DaxSqlState &state, const string &catalog = "") {
	{
		std::lock_guard<std::mutex> guard(state.keys_lock);
		state.keys.clear();
		state.scalars.clear();
		state.probe_cache.clear();
		if (catalog.empty()) {
			state.table_rows.clear();
			state.ext_view_sqls.clear();
			state.ext_view_scan.reset();
			state.native_rows_loaded = false;
		} else {
			auto prefix = StringUtil::Lower(catalog) + '\0';
			for (auto it = state.table_rows.begin(); it != state.table_rows.end();) {
				it = StringUtil::StartsWith(it->first, prefix) ? state.table_rows.erase(it) : std::next(it);
			}
		}
	}
	state.js.Call("reset_facts", {catalog});
}

//! Checks native local DuckDB catalogs directly in C++ for a base table's estimated cardinality
//! (0 ms, never touches Iceberg/remote catalogs). Returns true if the table is a native DuckDB table.
static bool TryNativeTableRows(Connection &con, const PhysicalTableRef &t, const std::set<string> &attached,
                               int64_t &rows_out) {
	auto lcat = StringUtil::Lower(t.cat);
	if (!lcat.empty() && attached.count(lcat)) {
		return false;
	}
	auto lsch = StringUtil::Lower(t.schema);
	auto ltbl = StringUtil::Lower(t.table);
	bool found = false;
	con.BeginTransaction();
	try {
		for (auto &db_ptr : DatabaseManager::Get(*con.context->db).GetDatabases()) {
			if (!db_ptr || db_ptr->IsSystem()) {
				continue;
			}
			auto &catalog = db_ptr->GetCatalog();
			if (catalog.GetCatalogType() != "duckdb") {
				continue;
			}
			auto db_name = StringUtil::Lower(db_ptr->GetName().GetIdentifierName());
			if (!lcat.empty() && db_name != lcat) {
				continue;
			}
			catalog.ScanSchemas(*con.context, [&](SchemaCatalogEntry &schema) {
				if (found) {
					return;
				}
				auto sname = StringUtil::Lower(schema.name.GetIdentifierName());
				if (!lsch.empty() && sname != lsch) {
					return;
				}
				schema.Scan(*con.context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
					if (found || entry.internal || entry.type != CatalogType::TABLE_ENTRY) {
						return;
					}
					if (StringUtil::Lower(entry.name.GetIdentifierName()) != ltbl) {
						return;
					}
					auto info = entry.Cast<TableCatalogEntry>().GetStorageInfo(*con.context);
					if (info.cardinality.IsValid()) {
						rows_out = static_cast<int64_t>(info.cardinality.GetIndex());
						found = true;
					}
				});
			});
			if (found) {
				break;
			}
		}
		con.Commit();
	} catch (std::exception &) {
		con.Rollback();
		return false;
	}
	return found;
}

//! Queries exact row count for a view (e.g. Parquet footer metadata) or remote table.
static bool QueryExactRowCount(Connection &con, const PhysicalTableRef &t, int64_t &rows_out) {
	auto res = con.Query("SELECT count(*) FROM " + QualifiedTableSql(t.cat, t.schema, t.table));
	if (res->HasError() || res->ColumnCount() != 1) {
		return false;
	}
	auto chunk = res->Fetch();
	if (res->HasError() || !chunk || chunk->size() != 1) {
		return false;
	}
	auto v = chunk->GetValue(0, 0);
	if (v.IsNull()) {
		return false;
	}
	rows_out = BigIntValue::Get(v.DefaultCastAs(LogicalType::BIGINT));
	return true;
}

static bool IsExternalFileViewSql(const string &sql) {
	auto low = StringUtil::Lower(sql);
	return low.find("read_parquet") != string::npos || low.find("parquet_scan") != string::npos ||
	       low.find("delta_scan") != string::npos || low.find("iceberg_scan") != string::npos ||
	       low.find("read_csv") != string::npos || low.find("read_json") != string::npos;
}

//! Whether a view's query reads files and nothing else: every table in it is a file reader's (or a CTE
//! of its own, or VALUES), and no function in it changes by itself. A table beside the file can change
//! between queries, so what is read from such a view is not kept.
static bool ReadsFilesOnly(QueryNode &node, std::set<string> ctes = {}) {
	static const std::set<string> READERS = {
	    "read_parquet",  "parquet_scan",     "delta_scan",         "iceberg_scan",      "read_csv",
	    "read_csv_auto", "read_json",        "read_json_auto",     "read_json_objects", "read_json_objects_auto",
	    "read_ndjson",   "read_ndjson_auto", "read_ndjson_objects"};
	if (node.type != QueryNodeType::SELECT_NODE && node.type != QueryNodeType::SET_OPERATION_NODE) {
		return false;
	}
	for (auto &kv : node.cte_map.map) {
		ctes.insert(StringUtil::Lower(kv.first.GetIdentifierName()));
	}
	bool ok = true;
	auto subquery = [&](const ParsedExpression &expr) {
		auto &sub = expr.Cast<SubqueryExpression>().Subquery();
		ok = ok && sub && sub->node && ReadsFilesOnly(*sub->node, ctes);
	};
	auto expressions = [&](unique_ptr<ParsedExpression> &child) {
		ok = ok && !IsVolatile(*child);
		ParsedExpressionIterator::VisitExpressionClass(*child, ExpressionClass::SUBQUERY, subquery);
	};
	auto refs = [&](TableRef &ref) {
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE: {
			auto &name = ref.Cast<BaseTableRef>().GetQualifiedName();
			ok = ok && name.Catalog().GetIdentifierName().empty() && name.Schema().GetIdentifierName().empty() &&
			     ctes.count(StringUtil::Lower(name.Name().GetIdentifierName()));
			break;
		}
		case TableReferenceType::TABLE_FUNCTION: {
			auto &function = *ref.Cast<TableFunctionRef>().function;
			ok = ok && function.GetExpressionClass() == ExpressionClass::FUNCTION &&
			     READERS.count(
			         StringUtil::Lower(function.Cast<FunctionExpression>().FunctionName().GetIdentifierName()));
			break;
		}
		case TableReferenceType::SUBQUERY:
		case TableReferenceType::JOIN:
		case TableReferenceType::EXPRESSION_LIST:
		case TableReferenceType::EMPTY_FROM:
			break;
		default:
			ok = false;
			break;
		}
	};
	ParsedExpressionIterator::EnumerateQueryNodeChildren(node, expressions, refs);
	return ok;
}

//! Scans ONLY native local DuckDB catalogs (type == "duckdb") directly in C++ for external file
//! views (read_parquet/delta_scan/...) so Iceberg/OneLake REST catalogs are never touched. The last
//! scan is given again while the catalogs are the same. Returns nullptr when a catalog cannot be read.
static shared_ptr<const ExternalViewScan> ScanExternalViews(ClientContext &context, DaxSqlState &state) {
	Framing own;
	Connection con(*context.db);
	std::unordered_map<string, string> cur;
	auto scan = make_shared_ptr<ExternalViewScan>();
	con.BeginTransaction();
	try {
		// read in this transaction, as the catalogs are: the versions are of what it sees
		auto databases = DatabaseManager::Get(*context.db).GetDatabases();
		for (auto &db_ptr : databases) {
			if (!db_ptr || db_ptr->IsSystem()) {
				continue;
			}
			auto &catalog = db_ptr->GetCatalog();
			optional_idx version;
			if (catalog.GetCatalogType() == "duckdb") {
				version = catalog.GetCatalogVersion(*con.context);
			}
			scan->scanned.push_back({db_ptr, StringUtil::Lower(db_ptr->GetName().GetIdentifierName()), version});
		}
		{
			std::lock_guard<std::mutex> guard(state.keys_lock);
			if (state.ext_view_scan && state.ext_view_scan->Matches(scan->scanned)) {
				auto last = state.ext_view_scan;
				con.Commit();
				return last;
			}
		}
		for (auto &source : scan->scanned) {
			auto &db = source.name;
			scan->databases.insert(db);
			auto &catalog = source.database.lock()->GetCatalog();
			if (catalog.GetCatalogType() != "duckdb") {
				continue;
			}
			scan->native.insert(db);
			catalog.ScanSchemas(*con.context, [&](SchemaCatalogEntry &schema) {
				auto sch = StringUtil::Lower(schema.name.GetIdentifierName());
				// a schema's tables and views are one set
				schema.Scan(*con.context, CatalogType::VIEW_ENTRY, [&](CatalogEntry &entry) {
					if (entry.internal) {
						return;
					}
					auto name = StringUtil::Lower(entry.name.GetIdentifierName());
					scan->tables.insert(TableIdKey(db, sch, name));
					if (entry.type != CatalogType::VIEW_ENTRY) {
						return;
					}
					auto &view = entry.Cast<ViewCatalogEntry>();
					auto sql = view.ToSQL();
					if (!IsExternalFileViewSql(sql) || !ReadsFilesOnly(*view.GetQuery().node->Copy())) {
						return;
					}
					cur[TableIdKey(db, sch, name)] = sql;
					scan->views.push_back({db, sch, name});
				});
			});
		}
		con.Commit();
	} catch (std::exception &) {
		con.Rollback();
		return nullptr;
	}
	bool changed = false;
	{
		std::lock_guard<std::mutex> guard(state.keys_lock);
		for (auto &kv : state.ext_view_sqls) {
			auto it = cur.find(kv.first);
			if (it == cur.end() || it->second != kv.second) {
				changed = true;
				break;
			}
		}
	}
	if (changed) {
		ClearSessionCaches(state);
	}
	std::lock_guard<std::mutex> guard(state.keys_lock);
	state.ext_view_sqls = std::move(cur);
	state.ext_view_scan = scan;
	return scan;
}

//! Adds the external file views to `lakes`. A view is allowed by a name with no catalog only when that
//! name reads it on the session's search path.
static void CollectExternalViews(ClientContext &context, DaxSqlState &state, std::set<string> &lakes) {
	auto scan = ScanExternalViews(context, state);
	if (!scan) {
		return;
	}
	auto &tables = scan->tables;
	auto &native = scan->native;
	auto &databases = scan->databases;
	if (!scan->views.empty()) {
		auto home = StringUtil::Lower(DatabaseManager::TryGetDefaultDatabase(context).GetIdentifierName());
		vector<std::pair<string, string>> path;
		for (auto &entry : ClientData::Get(context).catalog_search_path->Get()) {
			auto db = StringUtil::Lower(entry.GetCatalog().GetIdentifierName());
			if (db != TEMP_CATALOG && db != SYSTEM_CATALOG) {
				path.emplace_back(db.empty() ? home : db, StringUtil::Lower(entry.GetSchemaName()));
			}
		}
		// the table `schema`.`name` reads (`schema` may be empty); empty when it is not known without
		// asking a remote catalog
		auto reads = [&](const string &schema, const string &name) -> string {
			for (auto &entry : path) {
				if (!schema.empty() && entry.second != schema) {
					continue;
				}
				if (!native.count(entry.first)) {
					return "";
				}
				auto key = TableIdKey(entry.first, entry.second, name);
				if (tables.count(key)) {
					return key;
				}
			}
			auto key = TableIdKey(home, schema, name);
			return !schema.empty() && tables.count(key) ? key : "";
		};
		for (auto &view : scan->views) {
			auto key = TableIdKey(view.db, view.schema, view.name);
			lakes.insert("v:" + key);
			if (!databases.count(view.schema) && reads(view.schema, view.name) == key) {
				lakes.insert("v:" + TableIdKey("", view.schema, view.name));
			}
			if (reads("", view.name) == key) {
				lakes.insert("v:" + TableIdKey("", "", view.name));
			}
		}
	}
}

//! The session's temporary tables and views, as "t:<name>": a name with no catalog reads them first
static void CollectTemporaryNames(ClientContext &context, std::set<string> &lakes) {
	Framing own;
	Connection con(*context.db);
	con.BeginTransaction();
	// in the caller's transaction when it has one: it may have created some
	auto &reader = context.transaction.HasActiveTransaction() ? context : *con.context;
	ClientData::Get(context).temporary_objects->GetCatalog().ScanSchemas(reader, [&](SchemaCatalogEntry &schema) {
		schema.Scan(reader, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
			if (!entry.internal) {
				lakes.insert("t:" + StringUtil::Lower(entry.name.GetIdentifierName()));
			}
		});
	});
	con.Commit();
}

//! The lakehouses the extension attached, those still attached. One whose catalog is gone, or is
//! another database now, is forgotten with what was read from it.
static std::set<string> AttachedLakes(ClientContext &context, DaxSqlState &state) {
	auto &manager = DatabaseManager::Get(*context.db);
	std::set<string> lakes;
	vector<string> gone;
	{
		std::lock_guard<std::mutex> guard(state.lakes_lock);
		for (auto it = state.attached.begin(); it != state.attached.end();) {
			auto ours = it->second.lock();
			auto current = manager.GetDatabase(Identifier(it->first));
			if (ours && ours.get() == current.get()) {
				lakes.insert(it->first);
				++it;
			} else {
				gone.push_back(it->first);
				it = state.attached.erase(it);
			}
		}
	}
	for (auto &catalog : gone) {
		ClearSessionCaches(state, catalog);
	}
	return lakes;
}

//! Whether the caller's transaction changed a database: the extension's own connections do not see it
static bool HasUncommittedChanges(ClientContext &context) {
	return context.transaction.HasActiveTransaction() && context.transaction.ActiveTransaction().ModifiedDatabase();
}

//! Whether a statement's SQL is kept to run later (a view's, a macro's, a prepared statement's): data
//! written into it would outlive the tables' next load. A CREATE TABLE AS runs its query now, and so
//! does a CREATE TYPE AS ENUM.
static bool KeepsSql(SQLStatement &statement) {
	if (statement.type == StatementType::PREPARE_STATEMENT) {
		return true;
	}
	if (statement.type != StatementType::CREATE_STATEMENT) {
		return false;
	}
	auto type = statement.Cast<CreateStatement>().info->type;
	return type != CatalogType::TABLE_ENTRY && type != CatalogType::TYPE_ENTRY;
}

//! Feeds catalog cardinality hints from native local DuckDB tables (>= 100k rows) once per session
//! so dax-sql's tableRows heuristics activate on large DuckDB databases (e.g. TPC-DS) with zero scan.
static void WarmNativeTableRows(ClientContext &context, DaxSqlState &state) {
	{
		std::lock_guard<std::mutex> guard(state.keys_lock);
		if (state.native_rows_loaded) {
			return;
		}
		state.native_rows_loaded = true;
	}
	Framing own;
	Connection con(*context.db);
	vector<std::pair<string, int64_t>> rows;
	bool has_large = false;
	con.BeginTransaction();
	try {
		for (auto &db_ptr : DatabaseManager::Get(*context.db).GetDatabases()) {
			if (!db_ptr || db_ptr->IsSystem()) {
				continue;
			}
			auto &catalog = db_ptr->GetCatalog();
			if (catalog.GetCatalogType() != "duckdb") {
				continue;
			}
			catalog.ScanSchemas(*con.context, [&](SchemaCatalogEntry &schema) {
				schema.Scan(*con.context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
					if (entry.internal || entry.type != CatalogType::TABLE_ENTRY) {
						return;
					}
					auto info = entry.Cast<TableCatalogEntry>().GetStorageInfo(*con.context);
					if (!info.cardinality.IsValid() || info.cardinality.GetIndex() == 0) {
						return;
					}
					auto n = static_cast<int64_t>(info.cardinality.GetIndex());
					if (n >= 100000) {
						has_large = true;
					}
					rows.emplace_back(entry.name.GetIdentifierName(), n);
				});
			});
		}
		con.Commit();
	} catch (std::exception &) {
		con.Rollback();
		return;
	}
	if (!has_large) {
		return;
	}
	for (auto &t : rows) {
		state.js.Call("set_table_rows", {"", "", t.first, to_string(t.second)});
	}
}

//! Lazily measures row counts for dax-sql's tableRows hints and the key probe size guard.
static bool WarmTableRows(ClientContext &context, DaxSqlState &state, SQLStatement &statement,
                          const std::set<string> &lakes, bool probe_local) {
	Framing own;
	vector<reference<QueryNode>> nodes;
	QueriesOf(statement, nodes);
	vector<PhysicalTableRef> tables;
	std::set<string> seen;
	for (auto &n : nodes) {
		CollectBaseTables(n.get(), tables, seen);
	}
	if (tables.empty()) {
		return false;
	}
	auto attached = AttachedLakes(context, state);
	unique_ptr<Connection> con;
	bool changed = false;
	for (auto &t : tables) {
		auto lcat = StringUtil::Lower(t.cat);
		auto lsch = StringUtil::Lower(t.schema);
		auto ltbl = StringUtil::Lower(t.table);
		if (!IsAllowedLakeTable(lakes, lcat, lsch, ltbl)) {
			continue;
		}
		auto key = TableIdKey(t.cat, t.schema, t.table);
		{
			std::lock_guard<std::mutex> guard(state.keys_lock);
			if (state.table_rows.count(key)) {
				continue;
			}
		}
		// Avoid extra remote catalog/footer reads on OneLake fact tables.
		if (!probe_local && attached.count(lcat) && state.IsFactTable(t.cat, t.schema, t.table)) {
			continue;
		}
		if (!con) {
			con = CallerSession(context).Connect();
		}
		int64_t rows = -1;
		bool has_rows = TryNativeTableRows(*con, t, attached, rows) || QueryExactRowCount(*con, t, rows);
		if (!has_rows || rows < 0) {
			continue;
		}
		{
			std::lock_guard<std::mutex> guard(state.keys_lock);
			state.table_rows[key] = rows;
		}
		if (!state.js.Call("set_table_rows", {t.cat, t.schema, t.table, to_string(rows)}).empty()) {
			changed = true;
		}
	}
	return changed;
}

//! Returns true if a key probe references any fact table or large table (> PROBE_MAX_TABLE_ROWS),
//! preventing dax-sql's probes.js from ever scanning a multi-million-row fact table as a probe.
static bool ProbeTouchesFactOrLarge(DaxSqlState &state, QueryNode &node) {
	vector<PhysicalTableRef> tables;
	std::set<string> seen;
	CollectBaseTables(node, tables, seen);
	for (auto &t : tables) {
		if (state.IsFactTable(t.cat, t.schema, t.table)) {
			return true;
		}
		auto key = TableIdKey(t.cat, t.schema, t.table);
		std::lock_guard<std::mutex> guard(state.keys_lock);
		auto it = state.table_rows.find(key);
		if (it != state.table_rows.end() && it->second > PROBE_MAX_TABLE_ROWS) {
			return true;
		}
	}
	return false;
}

//! Shared 2-stage key probe + parallel scalar/orphan compilation driver used by
//! both CompileModelQuery (SQL model queries) and CompileDaxQuery (dax_query table function).
static unique_ptr<SQLStatement>
RunProbedCompile(ClientContext &context, DaxSqlState &state, const std::function<string(const string &)> &compile_plain,
                 const std::function<string(const string &, const string &)> &compile_probed, string &out_sql) {
	bool inline_on = true;
	context.TryGetCurrentSetting("dax_sql_inline_keys", inline_on);
	bool probe_local = false;
	context.TryGetCurrentSetting("dax_sql_probe_local", probe_local);
	if (!inline_on || HasUncommittedChanges(context)) {
		// no fact learned from the data either
		out_sql = compile_plain("");
		return out_sql.empty() ? nullptr : ParseOne(context, out_sql);
	}
	auto lakes = AttachedLakes(context, state);
	if (probe_local) {
		lakes.insert("*");
	} else {
		CollectExternalViews(context, state, lakes);
	}
	CallerSession session(context);
	if (lakes.empty()) {
		WarmNativeTableRows(context, state);
		out_sql = compile_plain(session.Key());
		return out_sql.empty() ? nullptr : ParseOne(context, out_sql);
	}
	CollectTemporaryNames(context, lakes);
	// what the statement's names mean, and whose data is kept: an answer is used only where they are
	// the same
	string scope = session.Key();
	for (auto &lake : lakes) {
		scope += lake + '\n';
	}
	auto run_probed = [&](string &sql, vector<ProbeSpec> &probes) -> bool {
		auto reply = compile_probed(scope, SerializeProbeCache(state, scope));
		return ParseProbedReply(reply, sql, probes);
	};

	vector<ProbeSpec> probes;
	if (!run_probed(out_sql, probes)) {
		return nullptr;
	}

	auto fresh = ParseOne(context, out_sql);
	if (!fresh) {
		return nullptr;
	}

	if (WarmTableRows(context, state, *fresh, lakes, probe_local)) {
		probes.clear();
		if (!run_probed(out_sql, probes)) {
			return nullptr;
		}
		fresh = ParseOne(context, out_sql);
		if (!fresh) {
			return nullptr;
		}
	}

	// Stage 1 -> execute any uncached dimension-only key probes in parallel, then Stage 2 rewrite.
	// Probes that touch any fact table or table > PROBE_MAX_TABLE_ROWS are skipped immediately.
	if (!probes.empty()) {
		struct PendingProbe {
			string key;
			string type;
			unique_ptr<SQLStatement> stmt;
		};
		vector<PendingProbe> runnable;
		vector<std::pair<string, string>> immediate;
		{
			Framing own;
			for (auto &p : probes) {
				unique_ptr<SQLStatement> stmt;
				bool ok = false;
				try {
					stmt = ParseOne(context, p.sql);
					if (stmt && stmt->type == StatementType::SELECT_STATEMENT && stmt->Cast<SelectStatement>().node) {
						auto &pnode = *stmt->Cast<SelectStatement>().node;
						ok = true;
						CheckLake(pnode, ok, lakes, true);
						if (ok && ProbeTouchesFactOrLarge(state, pnode)) {
							ok = false;
						}
					}
				} catch (std::exception &) {
					ok = false;
				}
				if (ok && stmt) {
					runnable.push_back({p.key, p.type, std::move(stmt)});
				} else {
					immediate.emplace_back(p.key, "{\"skip\":true}");
				}
			}
		}
		vector<std::pair<string, string>> answers = std::move(immediate);
		if (runnable.size() == 1) {
			answers.emplace_back(runnable[0].key, RunKeyProbe(session, std::move(runnable[0].stmt), runnable[0].type));
		} else if (runnable.size() > 1) {
			vector<std::future<string>> futures;
			futures.reserve(runnable.size());
			for (auto &r : runnable) {
				futures.push_back(std::async(std::launch::async, RunKeyProbe, session, std::move(r.stmt), r.type));
			}
			for (idx_t i = 0; i < runnable.size(); i++) {
				answers.emplace_back(runnable[i].key, futures[i].get());
			}
		}
		{
			std::lock_guard<std::mutex> guard(state.keys_lock);
			if (state.probe_cache.size() > 50) {
				state.probe_cache.clear();
			}
			auto &kept = state.probe_cache[scope];
			if (kept.size() > 2000) {
				kept.clear();
			}
			for (auto &kv : answers) {
				kept[kv.first] = std::move(kv.second);
			}
		}
		if (!runnable.empty()) {
			probes.clear();
			if (!run_probed(out_sql, probes)) {
				return nullptr;
			}
			fresh = ParseOne(context, out_sql);
			if (!fresh) {
				return nullptr;
			}
		}
	}

	bool new_no_orphans = InlineKeys(context, state, *fresh, lakes, scope);
	if (new_no_orphans) {
		// Recompile once now that dax-sql knows the relationship has no orphans (#17): probes,
		// tableRows and scalar values are already warm, so this immediately eliminates
		// blank-row / extra fact scans on the first query too.
		string refined_sql;
		vector<ProbeSpec> unused_probes;
		if (run_probed(refined_sql, unused_probes)) {
			auto refined = ParseOne(context, refined_sql);
			if (refined) {
				InlineKeys(context, state, *refined, lakes, scope);
				out_sql = std::move(refined_sql);
				fresh = std::move(refined);
			}
		}
	}
	return fresh;
}

//! Compiles a model query statement, using dax-sql's 2-stage key probe protocol + parallel scalar/
//! orphan pruning when dax_sql_inline_keys is on and OneLake catalogs are attached (or
//! dax_sql_probe_local is true). Returns nullptr when the statement names no view.
static unique_ptr<SQLStatement> CompileModelQuery(ClientContext &context, DaxSqlState &state, SQLStatement &statement,
                                                  string &out_sql) {
	auto &query = statement.query;
	if (KeepsSql(statement)) {
		out_sql = state.js.Call("bind_sql", {"", query});
		return out_sql.empty() ? nullptr : ParseOne(context, out_sql);
	}
	return RunProbedCompile(
	    context, state,
	    [&](const string &scope) {
		    return state.js.Call("bind_sql", {scope, query});
	    },
	    [&](const string &scope, const string &cache) {
		    return state.js.Call("bind_sql_probed", {scope, query, cache, to_string(INLINE_KEYS)});
	    },
	    out_sql);
}

//! Compiles a DAX query against a named semantic view for dax_query(view, dax [, idx [, opts]]).
static unique_ptr<SQLStatement> CompileDaxQuery(ClientContext &context, DaxSqlState &state, const string &view,
                                                const string &dax, idx_t stmt_index, const string &opts_json,
                                                string &out_sql) {
	auto idx = to_string(stmt_index);
	return RunProbedCompile(
	    context, state,
	    [&](const string &scope) {
		    return state.js.Call("compile_dax", {scope, view, dax, idx, opts_json});
	    },
	    [&](const string &scope, const string &cache) {
		    return state.js.Call("compile_dax_probed",
		                         {scope, view, dax, cache, to_string(INLINE_KEYS), idx, opts_json});
	    },
	    out_sql);
}

//! dax_query(view, dax [, stmt_index [, options_json]]): compiles a DAX EVALUATE query through the
//! semantic view's embedded dax-sql compiler and returns its compiled SQL as a DuckDB SubqueryRef.
static unique_ptr<TableRef> DaxQueryBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs.size() < 2 || input.inputs.size() > 4) {
		throw InvalidInputException("dax_query takes (view, dax [, statement_index [, options_json]])");
	}
	if (input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw InvalidInputException("dax_query: view and dax must not be NULL");
	}
	auto view = StringValue::Get(input.inputs[0]);
	auto dax = StringValue::Get(input.inputs[1]);
	idx_t stmt_index = 0;
	if (input.inputs.size() >= 3) {
		if (input.inputs[2].IsNull()) {
			throw InvalidInputException("dax_query: statement_index must not be NULL");
		}
		auto raw = BigIntValue::Get(input.inputs[2]);
		if (raw < 0) {
			throw InvalidInputException("dax_query: statement_index must be non-negative");
		}
		stmt_index = static_cast<idx_t>(raw);
	}
	string opts_json;
	if (input.inputs.size() == 4 && !input.inputs[3].IsNull()) {
		opts_json = StringValue::Get(input.inputs[3]);
	}
	auto &state = *input.info->Cast<DaxSqlFunctionInfo>().state;
	string sql;
	auto stmt = CompileDaxQuery(context, state, view, dax, stmt_index, opts_json, sql);
	if (!stmt || stmt->type != StatementType::SELECT_STATEMENT) {
		throw ParserException("dax_query: compiled DAX did not produce a SELECT statement");
	}
	auto select_stmt = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(stmt));
	return make_uniq<SubqueryRef>(std::move(select_stmt));
}

static vector<string> Statement(DaxSqlState &state, TableFunctionBindInput &input, const char *function,
                                const string &kind, idx_t size);

class DaxSqlRebindState : public ClientContextState {
public:
	static constexpr const char *KEY = "dax_sql_rebind";

	explicit DaxSqlRebindState(shared_ptr<DaxSqlState> state_p) : state(std::move(state_p)) {
	}

	bool CanRequestRebind() override {
		return true;
	}

	RebindQueryInfo OnPlanningError(ClientContext &context, SQLStatement &statement, ErrorData &error) override {
		if (framing || (error.Type() != ExceptionType::CATALOG && error.Type() != ExceptionType::BINDER)) {
			return RebindQueryInfo::DO_NOT_REBIND;
		}
		if (statement.query.empty() || !state->MightBeOurs(statement.query)) {
			return RebindQueryInfo::DO_NOT_REBIND;
		}
		// a compiler error (SEMANTIC, UNSUPPORTED, ...) is thrown from here, as the statement's error
		string sql;
		auto fresh = CompileModelQuery(context, *state, statement, sql);
		if (!fresh || !SwapBody(statement, *fresh)) {
			return RebindQueryInfo::DO_NOT_REBIND;
		}
		// the compiled text names no view: a second failure is DuckDB's own
		statement.query = sql;
		return RebindQueryInfo::ATTEMPT_TO_REBIND;
	}

private:
	shared_ptr<DaxSqlState> state;
};

//===--------------------------------------------------------------------===//
// Model queries compiled as they are parsed, so a client that binds a statement before it runs
// it binds plain SQL. The Python client does (con.sql: ClientContext::BindStatement, which takes
// no rebind), and so would every caller of a statement's schema. DuckDB calls a parser override
// only when allow_parser_override_extension is not 'default': LOAD sets it to 'fallback', where a
// text the override does not claim is parsed as usual.
//
// The override claims a text only when it compiled a model query in it. A text that holds one of
// the extension's own statements (a CALL) is left to the usual parse: the views it creates or
// replaces change what the statements after it compile to. A statement that does not compile
// here is left as it is, and DaxSqlRebindState compiles it when it fails to bind, or reports the
// compiler's error then.
//===--------------------------------------------------------------------===//
struct DaxSqlParserInfo : public ParserExtensionInfo {
	explicit DaxSqlParserInfo(shared_ptr<DaxSqlState> state_p) : state(std::move(state_p)) {
	}
	shared_ptr<DaxSqlState> state;
};

static ParserOverrideResult DaxSqlParserOverride(ParserExtensionInfo *info, const string &query,
                                                 ParserOptions &options) {
	auto &state = *info->Cast<DaxSqlParserInfo>().state;
	if (framing || !options.context) {
		return ParserOverrideResult();
	}
	if (!state.MightBeOurs(query)) {
		return ParserOverrideResult();
	}
	// A model query dax-sql read and refused (SEMANTIC, UNSUPPORTED): its error is the statement's,
	// thrown after the usual parse's errors had their turn (#6). A text it does not read (SYNTAX) is
	// DuckDB's.
	ErrorData refused;
	try {
		// the usual parse of the whole text, with this override off
		auto usual = options;
		usual.parser_override_setting = AllowParserOverride::DEFAULT_OVERRIDE;
		Parser parser(usual);
		parser.ParseQuery(query);
		bool compiled = false;
		// the statements, those of a multi-statement each in turn (a PIVOT with no IN list is a
		// CREATE TYPE of its values and its SELECT: compiled here, neither fails to bind, so DuckDB
		// never lists the whole OneLake catalog for its error's suggestions)
		vector<reference<unique_ptr<SQLStatement>>> each;
		for (auto &statement : parser.statements) {
			if (statement->type == StatementType::MULTI_STATEMENT) {
				for (auto &part : statement->Cast<MultiStatement>().statements) {
					each.push_back(part);
				}
			} else {
				each.push_back(statement);
			}
		}
		for (auto &ref : each) {
			auto &statement = ref.get();
			if (statement->type == StatementType::CALL_STATEMENT) {
				return ParserOverrideResult();
			}
			if (statement->query.empty() || !state.MightBeOurs(statement->query)) {
				continue;
			}
			string sql;
			unique_ptr<SQLStatement> fresh;
			try {
				fresh = CompileModelQuery(*options.context, state, *statement, sql);
			} catch (std::exception &ex) {
				ErrorData error(ex);
				// in a text of one statement: in a script, a statement before it may replace the view
				if (parser.statements.size() == 1 &&
				    (error.Type() == ExceptionType::BINDER || error.Type() == ExceptionType::NOT_IMPLEMENTED)) {
					refused = std::move(error);
					break;
				}
				continue;
			}
			if (!fresh || !SwapBody(*statement, *fresh)) {
				continue;
			}
			// The statement keeps its own text: its location and length are in the text parsed, and
			// a client takes the text as the query (the Python client wraps it again to show it,
			// which compiles it again here).
			compiled = true;
		}
		if (!refused.HasError()) {
			if (!compiled) {
				return ParserOverrideResult();
			}
			return ParserOverrideResult(std::move(parser.statements));
		}
	} catch (std::exception &) {
		// a syntax error is the usual parse's to report
		return ParserOverrideResult();
	}
	refused.Throw();
}

class DaxSqlConnectionCallback : public ExtensionCallback {
public:
	explicit DaxSqlConnectionCallback(shared_ptr<DaxSqlState> state_p) : state(std::move(state_p)) {
	}
	void OnConnectionOpened(ClientContext &context) override {
		context.registered_state->GetOrCreate<DaxSqlRebindState>(DaxSqlRebindState::KEY, state);
	}

private:
	shared_ptr<DaxSqlState> state;
};

//===--------------------------------------------------------------------===//
// dax_sql_define(db, schema, name, path, mode): what CREATE SEMANTIC VIEW is rewritten to ('' for
// the session's database or schema). It reads the file, defines the view in the glue (an error if
// the file does not compile) and attaches its OneLake lakehouses. The view lives in the session:
// nothing is stored in the database.
//===--------------------------------------------------------------------===//
//! The rows a table function of the extension's returns, computed at bind
struct DefineData : public TableFunctionData {
	vector<vector<Value>> rows;
};

struct DefineState : public GlobalTableFunctionState {
	idx_t offset = 0;
};

static string ReadFile(ClientContext &context, const string &path) {
	auto &fs = FileSystem::GetFileSystem(context);
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	auto size = handle->GetFileSize();
	string text(size, '\0');
	if (size > 0) {
		handle->Read(&text[0], size, 0);
	}
	return text;
}

static string JsonString(const string &s) {
	string out = "\"";
	for (unsigned char c : s) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			if (c < 0x20) {
				char buf[8];
				snprintf(buf, sizeof(buf), "\\u%04x", c);
				out += buf;
			} else {
				out += static_cast<char>(c);
			}
		}
	}
	return out + "\"";
}

// A model's text, as the glue reads it: a file's own text, or for a folder (a PBIP's definition/,
// a .SemanticModel folder, a Fabric semantic view's folder of Ossie files) one JSON object of its
// files' texts, { "<file in it>": "<text>", ... }. The path is read as a file first; one that is no
// file is a folder: its files at any depth are listed, and those dax-sql's modelFiles says readModel
// reads are read and given to it, which refuses what is no model (#11).
static string ReadModel(ClientContext &context, DaxSqlState &state, const string &path) {
	string not_a_file;
	try {
		auto text = ReadFile(context, path);
		// a OneLake folder reads as an empty file: no model is empty
		if (!text.empty()) {
			return text;
		}
		not_a_file = path + " is empty";
	} catch (std::exception &ex) {
		not_a_file = ErrorData(ex).RawMessage();
	}
	auto &fs = FileSystem::GetFileSystem(context);
	auto dir = path;
	while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) {
		dir.pop_back();
	}
	vector<string> files;
	try {
		for (auto &info : fs.Glob(dir + "/**/*")) {
			files.push_back(info.path);
		}
	} catch (std::exception &) {
		files.clear();
	}
	if (files.empty()) {
		bool folder = false;
		try {
			folder = fs.DirectoryExists(dir);
		} catch (std::exception &) {
		}
		if (!folder) {
			throw IOException("%s", not_a_file);
		}
	}
	std::sort(files.begin(), files.end());
	auto key = [&](const string &file) {
		return StringUtil::StartsWith(file, dir) ? file.substr(dir.size() + 1) : file;
	};
	string listed;
	for (auto &file : files) {
		listed += key(file) + "\n";
	}
	auto wanted = StringUtil::Split(state.js.Call("model_files", {listed}), '\n');
	std::set<string> reads(wanted.begin(), wanted.end());
	string out = "{";
	idx_t read = 0;
	for (auto &file : files) {
		if (!reads.count(key(file))) {
			continue;
		}
		out += (read++ ? ",\n" : "") + JsonString(key(file)) + ": " + JsonString(ReadFile(context, file));
	}
	return out + "}";
}

//===--------------------------------------------------------------------===//
// OneLake: a Direct Lake view's lakehouses, each attached once through OneLake's Iceberg REST
// catalog under the name the glue gives it (EXTENSION.md, Where the data comes from). The token
// is the one of a secret DuckDB finds for the lakehouse, when that secret holds one.
//===--------------------------------------------------------------------===//
static constexpr const char *ONELAKE_CATALOG = "https://onelake.table.fabric.microsoft.com/iceberg";
//! How long a lakehouse's table metadata is kept between queries (MAX_TABLE_STALENESS): for the
//! session; REFRESH attaches afresh. A warm session asks OneLake's catalog nothing (from a laptop each ask
//! is a slow round trip, and the user pays its egress).
static constexpr const char *ONELAKE_STALENESS = "36500 days";

// The value of `key` in the secret of `type` DuckDB finds for `path`; empty when there is none (or
// no such secret type, as azure in the browser).
static string SecretValue(ClientContext &context, const string &path, const string &type, const char *key) {
	try {
		auto &secrets = SecretManager::Get(context);
		auto match = secrets.LookupSecret(CatalogTransaction::GetSystemCatalogTransaction(context), path, type);
		if (!match.HasMatch()) {
			return "";
		}
		auto secret = dynamic_cast<const KeyValueSecret *>(&match.GetSecret());
		Value value;
		if (!secret || !secret->TryGetValue(key, value) || value.IsNull()) {
			return "";
		}
		return value.ToString();
	} catch (std::exception &) {
		return "";
	}
}

// A storage token from the Azure CLI, as a credential_chain secret's `cli` step gets it. A POC hack:
// the azure extension resolves the chain but keeps the token to itself, until duckdb-azure#191
// stores it in the secret.
static constexpr const char *AZ_STORAGE_TOKEN =
    "az account get-access-token --resource https://storage.azure.com --query accessToken -o tsv";

static string RunCliToken() {
#ifdef _WIN32
	// cmd.exe looks for a command in the current directory first, unless this is set
	auto command = "set NoDefaultCurrentDirectoryInExePath=1&& " + string(AZ_STORAGE_TOKEN) + " 2>NUL";
	auto pipe = _popen(command.c_str(), "r");
#else
	auto command = string(AZ_STORAGE_TOKEN) + " 2>/dev/null";
	auto pipe = popen(command.c_str(), "r");
#endif
	if (!pipe) {
		return "";
	}
	string out;
	char buffer[4096];
	while (fgets(buffer, sizeof(buffer), pipe)) {
		out += buffer;
	}
#ifdef _WIN32
	_pclose(pipe);
#else
	pclose(pipe);
#endif
	StringUtil::Trim(out);
	return out;
}

// The CLI's token, asked for on a thread of its own and kept for the process: `az` takes seconds
// to start, so CREATE starts it before it reads the model's file, and the attach after picks it
// up. Kept 30 minutes (Entra's tokens live an hour or more); a failed ask is asked again.
static std::mutex cli_lock;
static std::shared_future<string> cli_token;
static std::chrono::steady_clock::time_point cli_since;

static void StartCliToken() {
	std::lock_guard<std::mutex> guard(cli_lock);
	auto now = std::chrono::steady_clock::now();
	if (cli_token.valid() && now - cli_since < std::chrono::minutes(30)) {
		return;
	}
	cli_token = std::async(std::launch::async, RunCliToken).share();
	cli_since = now;
}

static string CliToken() {
	StartCliToken();
	std::shared_future<string> token;
	{
		std::lock_guard<std::mutex> guard(cli_lock);
		token = cli_token;
	}
	auto value = token.get();
	if (value.empty()) {
		std::lock_guard<std::mutex> guard(cli_lock);
		cli_token = std::shared_future<string>();
	}
	return value;
}

//! The kept CLI token dropped, if `token` is it: true then (the next CliToken asks `az` again)
static bool ForgetCliToken(const string &token) {
	std::lock_guard<std::mutex> guard(cli_lock);
	if (!cli_token.valid() || cli_token.wait_for(std::chrono::seconds(0)) != std::future_status::ready ||
	    cli_token.get() != token) {
		return false;
	}
	cli_token = std::shared_future<string>();
	return true;
}

// The chain of the credential_chain Azure secret DuckDB finds for `path`, lower case ("default" when
// it names none); empty when that secret is not a credential_chain one.
static string CredentialChain(ClientContext &context, const string &path) {
	try {
		auto &secrets = SecretManager::Get(context);
		auto match = secrets.LookupSecret(CatalogTransaction::GetSystemCatalogTransaction(context), path, "azure");
		if (!match.HasMatch() || match.GetSecret().GetProvider().GetIdentifierName() != "credential_chain") {
			return "";
		}
		auto chain = StringUtil::Lower(SecretValue(context, path, "azure", "chain"));
		return chain.empty() ? "default" : chain;
	} catch (std::exception &) {
		return "";
	}
}

static string Env(const char *name) {
	auto value = std::getenv(name);
	return value ? string(value) : string();
}

// The string value of `key` in a flat JSON object, as an OAuth token response has it.
static string JsonString(const string &json, const string &key) {
	auto at = json.find("\"" + key + "\"");
	if (at == string::npos) {
		return "";
	}
	auto start = json.find('"', json.find(':', at) + 1);
	auto end = start == string::npos ? string::npos : json.find('"', start + 1);
	return end == string::npos ? "" : json.substr(start + 1, end - start - 1);
}

// A storage token for a federated (OIDC) identity, as the chain's `workload_identity` step gets it,
// with no CLI. The JWT in AZURE_FEDERATED_TOKEN_FILE (GitHub Actions' OIDC token, a Kubernetes
// service account's) is exchanged with Entra for AZURE_CLIENT_ID in AZURE_TENANT_ID, through
// DuckDB's own HTTP client (httpfs's). A hack until duckdb-azure#191 stores the chain's token in
// the secret. `why` says what went wrong when there is no token.
static string WorkloadIdentityToken(ClientContext &context, string &why) {
	auto tenant = Env("AZURE_TENANT_ID");
	auto client = Env("AZURE_CLIENT_ID");
	auto file = Env("AZURE_FEDERATED_TOKEN_FILE");
	if (tenant.empty() || client.empty() || file.empty()) {
		why = "workload_identity needs AZURE_TENANT_ID, AZURE_CLIENT_ID and AZURE_FEDERATED_TOKEN_FILE";
		return "";
	}
	try {
		auto assertion = ReadFile(context, file);
		StringUtil::Trim(assertion);
		auto url = "https://login.microsoftonline.com/" + tenant + "/oauth2/v2.0/token";
		string body = "client_id=" + client;
		body += "&scope=https%3A%2F%2Fstorage.azure.com%2F.default&grant_type=client_credentials";
		body += "&client_assertion_type=urn%3Aietf%3Aparams%3Aoauth%3Aclient-assertion-type%3Ajwt-bearer";
		body += "&client_assertion=" + assertion;
		ExtensionHelper::TryAutoLoadExtension(context, "httpfs");
		auto &http = HTTPUtil::Get(*context.db);
		auto params = http.InitializeParameters(context, url);
		HTTPHeaders headers;
		headers.Insert("Content-Type", "application/x-www-form-urlencoded");
		PostRequestInfo post(url, headers, *params, const_data_ptr_cast(body.c_str()), body.size());
		auto response = http.Request(post);
		auto &reply = post.buffer_out.empty() ? response->body : post.buffer_out;
		auto token = JsonString(reply, "access_token");
		if (token.empty()) {
			auto status = to_string(int(response->status));
			why = "workload_identity: Entra answered " + status + " " + JsonString(reply, "error_description");
		}
		return token;
	} catch (std::exception &ex) {
		why = string("workload_identity: ") + ex.what();
		return "";
	}
}

//! `asked` is set when the token is one the extension asked for itself (the CLI, workload identity),
//! not one a secret holds.
static string AzureToken(ClientContext &context, const string &workspace, const string &item, string &why,
                         bool &asked) {
	asked = false;
	auto abfss = "abfss://" + workspace + "@onelake.dfs.fabric.microsoft.com/" + item;
	auto token = SecretValue(context, abfss, "azure", "access_token");
	if (token.empty()) {
		// A credential_chain secret that keeps its token (REFRESH 'auto', duckdb-azure#191).
		token = SecretValue(context, abfss, "azure", "token");
	}
	// A credential_chain secret: its steps, in the chain's order as far as these two go.
	auto chain = CredentialChain(context, abfss);
	auto has = [&](const char *step) {
		return chain == "default" || chain.find(step) != string::npos;
	};
	if (token.empty() && has("workload_identity")) {
		token = WorkloadIdentityToken(context, why);
		asked = !token.empty();
	}
	if (token.empty() && has("cli")) {
		token = CliToken();
		asked = !token.empty();
	}
	if (token.empty() && why.empty()) {
		why = chain.empty() ? "no credential_chain azure secret for " + abfss : "chain '" + chain + "' gave none";
	}
	if (token.empty()) {
		// No azure extension (the browser): the bearer token of an http secret for OneLake.
		auto https = "https://onelake.dfs.fabric.microsoft.com/" + workspace + "/" + item;
		token = SecretValue(context, https, "http", "bearer_token");
	}
	return token;
}

// A GET of OneLake's blob endpoint with a storage token: the body, empty when it does not answer 200.
//! Why the last BlobGet on this thread answered nothing
static thread_local string blob_error;

static string BlobGet(ClientContext &context, const string &url, const string &token) {
	try {
		ExtensionHelper::TryAutoLoadExtension(context, "httpfs");
		auto &http = HTTPUtil::Get(*context.db);
		auto params = http.InitializeParameters(context, url);
		HTTPHeaders headers;
		headers.Insert("Authorization", "Bearer " + token);
		headers.Insert("x-ms-version", "2023-11-03");
		string body;
		GetRequestInfo get(
		    url, headers, *params, [](const HTTPResponse &) { return true; },
		    [&](const_data_ptr_t data, idx_t length) {
			    body.append(const_char_ptr_cast(data), length);
			    return true;
		    });
		auto response = http.Request(get);
		if (!response || int(response->status) != 200) {
			blob_error =
			    "OneLake's blob listing answered " + (response ? to_string(int(response->status)) : string("nothing"));
			return "";
		}
		return body.empty() ? response->body : body;
	} catch (std::exception &ex) {
		blob_error = "OneLake's blob listing: " + ErrorData(ex).RawMessage();
		return "";
	}
}

// The text of each <tag>...</tag> in `xml`, XML's escapes undone.
static vector<string> XmlValues(const string &xml, const string &tag) {
	vector<string> values;
	auto open = "<" + tag + ">", close = "</" + tag + ">";
	for (auto at = xml.find(open); at != string::npos; at = xml.find(open, at)) {
		at += open.size();
		auto end = xml.find(close, at);
		if (end == string::npos) {
			break;
		}
		auto value = xml.substr(at, end - at);
		for (auto &e : vector<std::pair<string, string>> {
		         {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}}) {
			value = StringUtil::Replace(value, e.first, e.second);
		}
		values.push_back(value);
		at = end;
	}
	return values;
}

static constexpr int MAX_BLOB_PAGES = 5;

// Each listed <block> of a blob listing, up to MAX_BLOB_PAGES pages, stopping as soon as
// `stop_id` (lower case) is found on the current page (#18): the block's <name> and its
// metadata's <id>.
static vector<std::pair<string, string>> BlobListing(ClientContext &context, const string &url, const string &token,
                                                     const string &block, const string &id,
                                                     const string &stop_id = "") {
	vector<std::pair<string, string>> out;
	string marker;
	for (int page = 0; page < MAX_BLOB_PAGES; page++) {
		auto xml = BlobGet(context, url + (marker.empty() ? "" : "&marker=" + StringUtil::URLEncode(marker)), token);
		if (xml.empty()) {
			break;
		}
		bool found_target = false;
		auto open = "<" + block + ">", close = "</" + block + ">";
		for (auto at = xml.find(open); at != string::npos; at = xml.find(open, at)) {
			auto end = xml.find(close, at);
			if (end == string::npos) {
				break;
			}
			auto part = xml.substr(at, end - at);
			auto names = XmlValues(part, "Name");
			auto ids = XmlValues(part, id);
			if (!names.empty() && !ids.empty()) {
				if (!stop_id.empty() && StringUtil::Lower(ids[0]) == stop_id) {
					found_target = true;
				}
				out.emplace_back(names[0], ids[0]);
			}
			at = end;
		}
		if (found_target) {
			break;
		}
		auto next = XmlValues(xml, "NextMarker");
		if (next.empty() || next[0].empty()) {
			break;
		}
		marker = next[0];
	}
	return out;
}

// A lakehouse's name in Fabric, from OneLake's blob listings with the storage token: the workspaces
// the identity sees (each one's name and GUID), then the workspace's items (each one's name and
// GUID). Kept for the session; empty when it is not found or dax_sql_resolve_names is false (#18).
static string LakehouseName(ClientContext &context, DaxSqlState &state, const string &workspace, const string &item,
                            const string &token, string &why) {
	bool resolve_names = true;
	context.TryGetCurrentSetting("dax_sql_resolve_names", resolve_names);
	if (!resolve_names) {
		why = "dax_sql_resolve_names is false";
		return "";
	}
	blob_error.clear();
	auto ws = StringUtil::Lower(workspace), id = StringUtil::Lower(item);
	{
		std::lock_guard<std::mutex> guard(state.lakes_lock);
		auto found = state.display.find(id);
		if (found != state.display.end()) {
			return found->second;
		}
	}
	if (token.empty()) {
		why = "no storage token";
		return "";
	}
	static constexpr const char *BLOB = "https://onelake.blob.fabric.microsoft.com/";
	string ws_name;
	{
		std::lock_guard<std::mutex> guard(state.lakes_lock);
		auto found = state.display.find(ws);
		if (found != state.display.end()) {
			ws_name = found->second;
		}
	}
	if (ws_name.empty()) {
		for (auto &w : BlobListing(context, string(BLOB) + "?comp=list&include=metadata", token, "Container",
		                           "WorkspaceObjectId", ws)) {
			std::lock_guard<std::mutex> guard(state.lakes_lock);
			state.display[StringUtil::Lower(w.second)] = w.first;
			if (StringUtil::Lower(w.second) == ws) {
				ws_name = w.first;
			}
		}
	}
	string name;
	if (!ws_name.empty()) {
		auto url =
		    string(BLOB) + StringUtil::URLEncode(ws_name) + "?restype=container&comp=list&delimiter=/&include=metadata";
		for (auto &i : BlobListing(context, url, token, "BlobPrefix", "ArtifactId", id)) {
			// "nem.Lakehouse/": a lakehouse is its name; another kind keeps its kind ("x_warehouse")
			auto text = i.first;
			if (StringUtil::EndsWith(text, "/")) {
				text.pop_back();
			}
			auto dot = text.rfind('.');
			if (dot != string::npos) {
				auto kind = text.substr(dot + 1);
				text = text.substr(0, dot) + (kind == "Lakehouse" ? "" : "_" + StringUtil::Lower(kind));
			}
			std::lock_guard<std::mutex> guard(state.lakes_lock);
			state.display[StringUtil::Lower(i.second)] = text;
			if (StringUtil::Lower(i.second) == id) {
				name = text;
			}
		}
	}
	if (name.empty()) {
		why = !blob_error.empty() ? blob_error
		      : ws_name.empty()   ? "workspace " + workspace + " is not among those its identity lists"
		                          : "item " + item + " is not in workspace " + ws_name;
		return "";
	}
	std::lock_guard<std::mutex> guard(state.lakes_lock);
	state.display[id] = name;
	return name;
}

// The lines after the first of the glue's define: "<catalog> <workspace>/<item>", one per lakehouse.
// The secret is looked up in `lookup`, a context in a transaction (the statement's), or else in a
// transaction of `con`'s own. Returns the first attach's error, empty when every lakehouse is attached.
//
// Each lakehouse is attached read-only (the extension never writes to it), its tables' metadata
// kept for ONELAKE_STALENESS between queries instead of asked of the catalog each time (the data
// files are cached by DuckDB's external file cache). Attaching reads no table: each one's metadata
// is loaded when a query first reads it. A lakehouse the extension attached already stays as it is
// (CREATE of another view over it); `fresh` (REFRESH) attaches it again, with a new token, and
// drops the keys and values read from the old metadata.
//
// The token the extension asked for itself (from `az`, or workload identity) given to the lakehouse's
// table files too, as a temporary access_token secret scoped to them (abfss://<workspace>@.../<item>/
// Tables/): the files are read with it, and a credential_chain secret does not run `az` again for
// each storage client it makes (seconds each on Windows, and a timeout now and then). Its scope does
// not cover the lakehouse itself (AzureToken's path), so the next attach (REFRESH) asks the chain
// again, and replaces it.
static void StorageSecret(Connection &con, const string &workspace, const string &item, const string &token) {
	auto name = "dax_sql_onelake_" + StringUtil::Replace(StringUtil::Lower(item), "-", "") + "_files";
	auto scope = "abfss://" + StringUtil::Lower(workspace) + "@onelake.dfs.fabric.microsoft.com/" +
	             StringUtil::Lower(item) + "/Tables/";
	con.Query("CREATE OR REPLACE TEMPORARY SECRET " + KeywordHelper::WriteQuoted(name, '"') +
	          " (TYPE azure, PROVIDER access_token, ACCESS_TOKEN " + KeywordHelper::WriteQuoted(token) + ", SCOPE " +
	          KeywordHelper::WriteQuoted(scope) + ")");
}

// The catalog is the lakehouse's name in Fabric (`nem`), so its tables are nem.schema.table; the
// GUID name the glue gives when the name is not found. A catalog of that name already in the
// session, and not the extension's, is the session's tables: they are read as they are, and
// nothing is attached. The glue is told which catalog each lakehouse is read from.
static string AttachOneLake(Connection &con, optional_ptr<ClientContext> lookup, const vector<string> &outcome,
                            DaxSqlState &state, bool fresh = false) {
	for (idx_t i = 1; i < outcome.size(); i++) {
		auto space = outcome[i].find(' ');
		auto slash = outcome[i].find('/');
		if (space == string::npos || slash == string::npos) {
			continue;
		}
		auto catalog = outcome[i].substr(0, space);
		auto location = outcome[i].substr(space + 1);
		auto workspace = outcome[i].substr(space + 1, slash - space - 1);
		auto item = outcome[i].substr(slash + 1);
		// the token and the lakehouse's name, in a context with a transaction: the statement's, or one
		// of `con`'s own (HTTP's settings and the secrets are read in one)
		string token, why, named, unnamed;
		bool asked = false;
		if (lookup) {
			token = AzureToken(*lookup, workspace, item, why, asked);
			named = LakehouseName(*lookup, state, workspace, item, token, unnamed);
		} else {
			con.BeginTransaction();
			token = AzureToken(*con.context, workspace, item, why, asked);
			named = LakehouseName(*con.context, state, workspace, item, token, unnamed);
			con.Commit();
		}
		// A DuckDB database of the lakehouse's name (a file named after it: nem.duckdb) is not the
		// lakehouse: it keeps its name, and the lakehouse is attached under the extension's own.
		auto own = "SELECT 1 FROM duckdb_databases() WHERE type = 'duckdb' AND lower(database_name) = lower(" +
		           KeywordHelper::WriteQuoted(named) + ")";
		if (!named.empty() && !QueryRows(con, own).empty()) {
			unnamed = "a DuckDB database is named " + named;
			named = "dax_sql_onelake_" + StringUtil::Replace(item, "-", "");
		}
		if (!named.empty()) {
			catalog = named;
		}
		state.js.Call("set_catalog", {item, catalog, unnamed});
		state.RefreshNames();
		auto taken = !QueryRows(con, "SELECT 1 FROM duckdb_databases() WHERE lower(database_name) = lower(" +
		                                 KeywordHelper::WriteQuoted(catalog) + ")")
		                  .empty();
		// the session's own (its tables are the view's), or attached by the extension already (its
		// metadata kept)
		if (taken && (!fresh || !AttachedLakes(*con.context, state).count(StringUtil::Lower(catalog)))) {
			continue;
		}
		ClearSessionCaches(state, catalog);
		con.Query("DETACH DATABASE IF EXISTS " + KeywordHelper::WriteQuoted(catalog, '"'));
		string sql = "ATTACH " + KeywordHelper::WriteQuoted(location);
		sql += " AS " + KeywordHelper::WriteQuoted(catalog, '"');
		sql += " (TYPE iceberg, URI " + KeywordHelper::WriteQuoted(ONELAKE_CATALOG) + ", ACCESS_DELEGATION_MODE 'none'";
		sql += ", READ_ONLY, MAX_TABLE_STALENESS " + KeywordHelper::WriteQuoted(ONELAKE_STALENESS);
		if (!token.empty()) {
			sql += ", TOKEN " + KeywordHelper::WriteQuoted(token);
		}
		sql += ")";
		auto result = con.Query(sql);
		if (result->HasError() && !token.empty() && ForgetCliToken(token)) {
			// a token kept from `az` that the catalog refuses (a sign-in changed since it was asked
			// for): asked for again, once
			auto renewed = CliToken();
			if (!renewed.empty() && renewed != token) {
				auto again =
				    StringUtil::Replace(sql, KeywordHelper::WriteQuoted(token), KeywordHelper::WriteQuoted(renewed));
				con.Query("DETACH DATABASE IF EXISTS " + KeywordHelper::WriteQuoted(catalog, '"'));
				result = con.Query(again);
				token = renewed;
			}
		}
		if (result->HasError()) {
			return result->GetError() + (token.empty() && !why.empty() ? " (no token: " + why + ")" : "");
		}
		{
			std::lock_guard<std::mutex> guard(state.lakes_lock);
			state.attached[StringUtil::Lower(catalog)] =
			    DatabaseManager::Get(*con.context->db).GetDatabase(Identifier(catalog));
		}
		if (asked) {
			StorageSecret(con, workspace, item, token);
		}
	}
	return "";
}

// dax_sql_refresh(name): what REFRESH SEMANTIC VIEW is rewritten to. The view's lakehouses attached
// again: each table's metadata read afresh when a query next reads it, and the keys and values
// kept from the old metadata dropped. One row, the view and what SHOW SEMANTIC VIEWS says of it.
static unique_ptr<FunctionData> RefreshBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &state = *input.info->Cast<DaxSqlFunctionInfo>().state;
	auto parsed = Statement(state, input, "dax_sql_refresh", "refresh", 3);
	// the view by its full name; its rows say its own
	auto &name = parsed[1];
	{
		auto catalogs = StringUtil::Split(state.js.Call("catalogs", {name}), '\n');
		if (catalogs.size() <= 1) {
			ClearSessionCaches(state);
		} else {
			Connection con(*context.db);
			// a view whose lakehouse could not be attached reads the search path: attached now, it
			// reads the lakehouse; otherwise it stays as it is
			auto offline = !state.js.Call("offline", {name}).empty();
			auto error = AttachOneLake(con, &context, catalogs, state, true);
			if (!error.empty() && !offline) {
				throw IOException("REFRESH SEMANTIC VIEW: %s", error);
			}
			if (offline) {
				state.js.Call("localize", {name, error});
				state.RefreshNames();
				ClearSessionCaches(state);
			}
		}
	}
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR};
	names = {"view_name", "data_as_of"};
	auto data = make_uniq<DefineData>();
	data->rows.push_back({Value(parsed[2]), Value(state.js.Call("data_as_of", {name}))});
	return std::move(data);
}

//! A view defined from its file, as dax_sql_define and dax_sql_create do it
struct DefinedView {
	string db, schema, name, path, text;
	bool created = false;
};

static vector<string> StringArgs(TableFunctionBindInput &input, const char *function) {
	vector<string> args;
	for (auto &v : input.inputs) {
		if (v.IsNull()) {
			throw InvalidInputException("%s: an argument is NULL", function);
		}
		args.push_back(v.type().id() == LogicalTypeId::BOOLEAN ? (BooleanValue::Get(v) ? "true" : "false")
		                                                       : StringValue::Get(v));
	}
	return args;
}

// Reads the file, defines the view in the glue (an error if the file does not compile) and attaches
// its OneLake lakehouses (no table read: each is loaded when a query first reads it). db and
// schema '' are the session's.
// A view's name in full, every part quoted, as the glue finds it among views of the same name.
static string FullName(const string &db, const string &schema, const string &name) {
	auto quote = [](const string &part) {
		return KeywordHelper::WriteQuoted(part, '"');
	};
	return quote(db) + "." + quote(schema) + "." + quote(name);
}

static DefinedView DefineView(ClientContext &context, DaxSqlState &state, const vector<string> &args) {
	DefinedView v;
	v.db = args[0];
	v.schema = args[1];
	v.name = args[2];
	v.path = args[3];
	auto &mode = args[4];
	if (v.db.empty()) {
		v.db = DatabaseManager::GetDefaultDatabase(context).GetIdentifierName();
	}
	if (v.schema.empty()) {
		v.schema = ClientData::Get(context).catalog_search_path->GetDefault().GetSchema().GetIdentifierName();
	}
	if (v.schema.empty()) {
		v.schema = DEFAULT_SCHEMA;
	}
	// A model in OneLake read with the CLI's sign-in: the catalog's token asked for meanwhile
	if (StringUtil::StartsWith(StringUtil::Lower(v.path), "abfss://")) {
		auto chain = CredentialChain(context, v.path);
		if (chain == "default" || chain.find("cli") != string::npos) {
			StartCliToken();
		}
	}
	v.text = ReadModel(context, state, v.path);
	auto outcome = StringUtil::Split(
	    state.js.Call("define", {v.db, v.schema, v.name, v.path, v.text, mode, state.Own(v.db)}), '\n');
	state.RefreshNames();
	if (outcome.size() > 1) {
		Connection con(*context.db);
		// Not attached: the view reads its tables from the search path (a copy of the lakehouse).
		auto error = AttachOneLake(con, &context, outcome, state);
		if (!error.empty()) {
			state.js.Call("localize", {FullName(v.db, v.schema, v.name), error});
			state.RefreshNames();
		}
	}
	v.created = !outcome.empty() && outcome[0] == "created";
	return v;
}

// What CREATE SEMANTIC VIEW gives: one row, the view, its data_as_of and its warnings (what of its
// file could not be read, NULL when all was); none when IF NOT EXISTS finds it.
static unique_ptr<FunctionData> DefinedRow(DaxSqlState &state, const DefinedView &v, vector<LogicalType> &return_types,
                                           vector<Identifier> &names) {
	return_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	names = {"view_name", "data_as_of", "warnings"};
	auto data = make_uniq<DefineData>();
	if (v.created) {
		auto name = FullName(v.db, v.schema, v.name);
		auto warnings = state.js.Call("warnings", {name});
		data->rows.push_back({Value(v.name), Value(state.js.Call("data_as_of", {name})),
		                      warnings.empty() ? Value(LogicalType::VARCHAR) : Value(warnings)});
	}
	return std::move(data);
}

// One of the extension's statements, as the grammar wrote it (its one argument), read by the glue
// (dax-sql's rewrite): its fields, the first its kind, which must be `kind`, with `size` fields.
static vector<string> Statement(DaxSqlState &state, TableFunctionBindInput &input, const char *function,
                                const string &kind, idx_t size) {
	auto args = StringArgs(input, function);
	if (args.size() != 1) {
		throw InvalidInputException("%s takes the statement's text", function);
	}
	auto line = state.js.Call("statement", {args[0]});
	vector<string> fields;
	if (kind == "sql") {
		// SHOW's SELECT may hold a tab: only the first one splits
		auto tab = line.find('\t');
		fields = {line.substr(0, tab), tab == string::npos ? "" : line.substr(tab + 1)};
	} else {
		// every field kept, an empty one too (CREATE's db and schema may be '')
		idx_t start = 0;
		for (idx_t i = 0; i <= line.size(); i++) {
			if (i == line.size() || line[i] == '\t') {
				fields.push_back(line.substr(start, i - start));
				start = i + 1;
			}
		}
	}
	if (fields.size() != size || fields[0] != kind) {
		throw InvalidInputException("%s: %s is not a %s statement", function, args[0], kind);
	}
	return fields;
}

// dax_sql_create(db, schema, name, path, mode): what CREATE SEMANTIC VIEW is (dax_sql_grammar.cpp).
// mode: 'create', 'replace' or 'if_not_exists'. Its row is DefinedRow's.
static unique_ptr<FunctionData> CreateBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &state = *input.info->Cast<DaxSqlFunctionInfo>().state;
	auto parsed = Statement(state, input, "dax_sql_create", "create", 6);
	vector<string> args(parsed.begin() + 1, parsed.end());
	auto v = DefineView(context, state, args);
	return DefinedRow(state, v, return_types, names);
}

// dax_sql_drop(db, schema, name, if_exists): what DROP SEMANTIC VIEW is. The view forgotten; one
// row, the view, or none when IF EXISTS finds none.
static unique_ptr<FunctionData> DropBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &state = *input.info->Cast<DaxSqlFunctionInfo>().state;
	auto parsed = Statement(state, input, "dax_sql_drop", "drop", 3);
	auto dropped = state.js.Call("forget", {parsed[1], parsed[2]});
	state.RefreshNames();
	return_types = {LogicalType::VARCHAR};
	names = {"view_name"};
	auto data = make_uniq<DefineData>();
	if (!dropped.empty()) {
		auto parts = StringUtil::Split(dropped, '\t');
		if (parts.size() == 3) {
			data->rows.push_back({Value(parts[2])});
		}
	}
	return std::move(data);
}

// dax_sql_show(kind, view, metric): what SHOW SEMANTIC VIEWS / DIMENSIONS / METRICS is, as a
// statement or as a table. The glue lists the rows as a SELECT over VALUES, run here.
static unique_ptr<FunctionData> ShowBind(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &state = *input.info->Cast<DaxSqlFunctionInfo>().state;
	auto parsed = Statement(state, input, "dax_sql_show", "sql", 2);
	auto &sql = parsed[1];
	Framing guard;
	Connection con(*context.db);
	auto result = con.Query(sql);
	if (result->HasError()) {
		result->ThrowError();
	}
	return_types = result->GetTypes();
	names = result->GetNames();
	auto data = make_uniq<DefineData>();
	auto &collection = result->Collection();
	for (auto &chunk : collection.Chunks()) {
		for (idx_t r = 0; r < chunk.size(); r++) {
			vector<Value> values;
			for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
				values.push_back(chunk.GetValue(c, r));
			}
			data->rows.push_back(std::move(values));
		}
	}
	return std::move(data);
}

// dax_sql_define(db, schema, name, path, mode): the view defined; its row is DefinedRow's. What
// dax_sql_rewrite() shows CREATE SEMANTIC VIEW as.
static unique_ptr<FunctionData> DefineBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto &state = *input.info->Cast<DaxSqlFunctionInfo>().state;
	auto v = DefineView(context, state, StringArgs(input, "dax_sql_define"));
	return DefinedRow(state, v, return_types, names);
}

static unique_ptr<GlobalTableFunctionState> DefineInit(ClientContext &context, TableFunctionInitInput &input) {
	return make_uniq<DefineState>();
}

static void DefineFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &data = input.bind_data->Cast<DefineData>();
	auto &state = input.global_state->Cast<DefineState>();
	idx_t count = 0;
	while (state.offset < data.rows.size() && count < STANDARD_VECTOR_SIZE) {
		auto &row = data.rows[state.offset++];
		for (idx_t c = 0; c < row.size(); c++) {
			output.SetValue(c, count, row[c]);
		}
		count++;
	}
	output.SetCardinality(count);
}

//===--------------------------------------------------------------------===//
// Load: the grammar and the rebind hook.
//===--------------------------------------------------------------------===//
// The rows of a query, as text; none when it fails.
static vector<vector<string>> QueryRows(Connection &con, const string &sql) {
	vector<vector<string>> rows;
	auto result = con.Query(sql);
	if (result->HasError()) {
		return rows;
	}
	while (true) {
		auto chunk = result->FetchRaw();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		for (idx_t r = 0; r < chunk->size(); r++) {
			vector<string> row;
			for (idx_t c = 0; c < chunk->ColumnCount(); c++) {
				row.push_back(chunk->GetValue(c, r).ToString());
			}
			rows.push_back(std::move(row));
		}
	}
	return rows;
}

// dax_sql_rewrite(sql): the SQL a text stands for, its model queries compiled in place and the
// extension's statements as the SQL they are, without running it or changing a view; the text
// itself when nothing in it is the extension's. For the drift check and for reading.
static scalar_function_t RewriteFunction(shared_ptr<DaxSqlState> state) {
	return [state](DataChunk &args, ExpressionState &expr, Vector &result) {
		UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t sql) {
			auto text = sql.GetString();
			auto out = state->js.Call("rewrite", {text, "dry"});
			return StringVector::AddString(result, out.empty() ? text : out);
		});
	};
}

static scalar_function_t TrailingSpacesSqlFunction(shared_ptr<DaxSqlState> state) {
	return [state](DataChunk &args, ExpressionState &expr, Vector &result) {
		UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t view) {
			return StringVector::AddString(result, state->js.Call("trailing_spaces_sql", {view.GetString()}));
		});
	};
}

static void DaxSqlVersionFun(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	ConstantVector::GetData<string_t>(result)[0] = StringVector::AddString(result, DaxSqlExtension().Version());
}

static void LoadInternal(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	auto state = make_shared_ptr<DaxSqlState>();
	DBConfig::GetConfig(db).AddExtensionOption("dax_sql_inline_keys",
	                                           "Give a dimension's filter to the fact's join as its keys "
	                                           "(constants the fact's scan can skip files with)",
	                                           LogicalType::BOOLEAN, Value::BOOLEAN(true));
	DBConfig::GetConfig(db).AddExtensionOption("dax_sql_probe_local",
	                                           "Also allow 2-stage key probes, lazy orphan discovery, and scalar "
	                                           "inlining over local tables for read-only workloads",
	                                           LogicalType::BOOLEAN, Value::BOOLEAN(false));
	DBConfig::GetConfig(db).AddExtensionOption("dax_sql_resolve_names",
	                                           "Resolve OneLake lakehouse display names via blob listings "
	                                           "on CREATE SEMANTIC VIEW (false uses GUID catalog names)",
	                                           LogicalType::BOOLEAN, Value::BOOLEAN(true));

	loader.RegisterFunction(ScalarFunction("dax_sql_version", {}, LogicalType::VARCHAR, DaxSqlVersionFun));
	ScalarFunction rewrite("dax_sql_rewrite", {LogicalType::VARCHAR}, LogicalType::VARCHAR, RewriteFunction(state));
	loader.RegisterFunction(rewrite);
	ScalarFunction trailing_sql("dax_sql_trailing_spaces_sql", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                            TrailingSpacesSqlFunction(state));
	loader.RegisterFunction(trailing_sql);
	TableFunctionSet dax_query("dax_query");
	TableFunction dax_query_2("dax_query", {LogicalType::VARCHAR, LogicalType::VARCHAR}, nullptr, nullptr);
	dax_query_2.bind_replace = DaxQueryBindReplace;
	dax_query_2.function_info = make_shared_ptr<DaxSqlFunctionInfo>(state);
	dax_query.AddFunction(dax_query_2);
	TableFunction dax_query_3("dax_query", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT}, nullptr,
	                          nullptr);
	dax_query_3.bind_replace = DaxQueryBindReplace;
	dax_query_3.function_info = make_shared_ptr<DaxSqlFunctionInfo>(state);
	dax_query.AddFunction(dax_query_3);
	TableFunction dax_query_4("dax_query",
	                          {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::VARCHAR},
	                          nullptr, nullptr);
	dax_query_4.bind_replace = DaxQueryBindReplace;
	dax_query_4.function_info = make_shared_ptr<DaxSqlFunctionInfo>(state);
	dax_query.AddFunction(dax_query_4);
	loader.RegisterFunction(dax_query);
	TableFunction define(
	    "dax_sql_define",
	    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	    DefineFunction, DefineBind, DefineInit);
	define.function_info = make_shared_ptr<DaxSqlFunctionInfo>(state);
	loader.RegisterFunction(define);
	TableFunction refresh("dax_sql_refresh", {LogicalType::VARCHAR}, DefineFunction, RefreshBind, DefineInit);
	refresh.function_info = make_shared_ptr<DaxSqlFunctionInfo>(state);
	loader.RegisterFunction(refresh);
	// CREATE, DROP and SHOW SEMANTIC: the statement's text (dax_sql_grammar.cpp), which the glue reads
	TableFunction create("dax_sql_create", {LogicalType::VARCHAR}, DefineFunction, CreateBind, DefineInit);
	create.function_info = make_shared_ptr<DaxSqlFunctionInfo>(state);
	loader.RegisterFunction(create);
	TableFunction drop("dax_sql_drop", {LogicalType::VARCHAR}, DefineFunction, DropBind, DefineInit);
	drop.function_info = make_shared_ptr<DaxSqlFunctionInfo>(state);
	loader.RegisterFunction(drop);
	TableFunction show("dax_sql_show", {LogicalType::VARCHAR}, DefineFunction, ShowBind, DefineInit);
	show.function_info = make_shared_ptr<DaxSqlFunctionInfo>(state);
	loader.RegisterFunction(show);

	for (auto &attached : DatabaseManager::Get(db).GetDatabases()) {
		if (attached->IsInitialDatabase()) {
			state->home = attached->GetName().GetIdentifierName();
		}
	}

	// The statements: grammar rules (dax_sql_grammar.cpp). The model queries: compiled when they fail
	// to bind, on every connection, those open now and those opened later.
	RegisterDaxSqlGrammar(db);
	ExtensionCallback::Register(DBConfig::GetConfig(db), make_shared_ptr<DaxSqlConnectionCallback>(state));
	for (auto &connection : db.GetConnectionManager().GetConnectionList()) {
		connection->registered_state->GetOrCreate<DaxSqlRebindState>(DaxSqlRebindState::KEY, state);
	}

	// ... and as they are parsed (DaxSqlParserOverride), with the parser override allowed unless the
	// user chose a setting of their own
	ParserExtension parser;
	parser.parser_override = DaxSqlParserOverride;
	parser.parser_info = make_shared_ptr<DaxSqlParserInfo>(state);
	ParserExtension::Register(DBConfig::GetConfig(db), std::move(parser));
	{
		Connection con(db);
		auto current = QueryRows(con, "SELECT current_setting('allow_parser_override_extension')::VARCHAR");
		if (current.size() == 1 && StringUtil::CIEquals(current[0][0], "default")) {
			con.Query("SET GLOBAL allow_parser_override_extension = 'fallback'");
		}
	}
}

void DaxSqlExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}
std::string DaxSqlExtension::Name() {
	return "dax_sql";
}

std::string DaxSqlExtension::Version() const {
#ifdef EXT_VERSION_DAX_SQL
	return EXT_VERSION_DAX_SQL;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(dax_sql, loader) {
	duckdb::LoadInternal(loader);
}
}
