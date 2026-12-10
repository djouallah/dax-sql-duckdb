#pragma once

#include "duckdb.hpp"

#include <memory>
#include <mutex>

struct JSRuntime;
struct JSContext;

namespace duckdb {

//! dax-sql and the glue (js/glue.js) running in QuickJS: one runtime per database on a persistent
//! 16 MB-stack worker thread, used by one caller at a time.
class JsEngine {
public:
	JsEngine();
	~JsEngine();

	//! Calls globalThis.dax_sql[fn] with string arguments and returns its result as a string. A JS
	//! error is thrown as the DuckDB exception its code names (SYNTAX, SEMANTIC, UNSUPPORTED,
	//! CATALOG; any other is invalid input), keeping its message.
	string Call(const char *fn, const vector<string> &args);

private:
	struct Worker;

	//! The runtime and the glue, set up on the JS worker thread.
	void Start();
	//! Frees the context and runtime on the JS worker thread.
	void Cleanup();
	//! Call's work, on the JS worker thread.
	string CallHere(const char *fn, const vector<string> &args);

	std::mutex lock;
	std::unique_ptr<Worker> worker;
	JSRuntime *rt = nullptr;
	JSContext *ctx = nullptr;
};

} // namespace duckdb
