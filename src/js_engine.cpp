#include "js_engine.hpp"

#include "dax_sql_js_modules.hpp"
#include "duckdb/common/exception.hpp"
#include "quickjs.h"

#include <condition_variable>
#include <cstring>
#include <exception>
#include <functional>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace duckdb {

// The JS runs on a persistent worker thread of its own, with a stack of this size: the thread a
// query is planned on can have 1 MB (Windows' main thread), less than compiling a large model
// takes. The JS may use half of it, so a deeper query is a JS error, not a crash.
static constexpr size_t THREAD_STACK_SIZE = 16 * 1024 * 1024;
static constexpr size_t JS_STACK_SIZE = THREAD_STACK_SIZE / 2;

// One persistent OS thread with a THREAD_STACK_SIZE stack per JsEngine. Callers serialize on
// JsEngine::lock and submit one job at a time via Run(); ~Worker() stops and joins the thread.
struct JsEngine::Worker {
	std::mutex mu;
	std::condition_variable work_cv;
	std::condition_variable done_cv;
	const std::function<void()> *task = nullptr;
	std::exception_ptr error;
	bool has_work = false;
	bool done = false;
	bool stop = false;
	bool started = false;
#ifdef _WIN32
	HANDLE handle = nullptr;
#else
	pthread_t thread {};
#endif

	Worker() {
#ifdef _WIN32
		auto entry = [](void *arg) -> unsigned {
			static_cast<Worker *>(arg)->Loop();
			return 0;
		};
		handle = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, static_cast<unsigned>(THREAD_STACK_SIZE), entry, this,
		                                                 STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
		if (!handle) {
			throw InternalException("dax_sql: could not start the JS thread");
		}
		started = true;
#else
		auto entry = [](void *arg) -> void * {
			static_cast<Worker *>(arg)->Loop();
			return nullptr;
		};
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);
		auto rc = pthread_create(&thread, &attr, entry, this);
		pthread_attr_destroy(&attr);
		if (rc != 0) {
			throw InternalException("dax_sql: could not start the JS thread");
		}
		started = true;
#endif
	}

	~Worker() {
		Stop();
	}

	void Loop() {
		std::unique_lock<std::mutex> lk(mu);
		for (;;) {
			work_cv.wait(lk, [&]() { return has_work || stop; });
			if (stop && !has_work) {
				break;
			}
			auto fn = task;
			task = nullptr;
			has_work = false;
			lk.unlock();
			std::exception_ptr ex;
			try {
				(*fn)();
			} catch (...) {
				ex = std::current_exception();
			}
			lk.lock();
			error = ex;
			done = true;
			done_cv.notify_one();
		}
	}

	void Run(const std::function<void()> &work) {
		std::unique_lock<std::mutex> lk(mu);
		task = &work;
		error = nullptr;
		done = false;
		has_work = true;
		work_cv.notify_one();
		done_cv.wait(lk, [&]() { return done; });
		auto ex = error;
		error = nullptr;
		if (ex) {
			std::rethrow_exception(ex);
		}
	}

	void Stop() {
		if (!started) {
			return;
		}
		{
			std::lock_guard<std::mutex> lk(mu);
			stop = true;
		}
		work_cv.notify_one();
#ifdef _WIN32
		WaitForSingleObject(handle, INFINITE);
		CloseHandle(handle);
		handle = nullptr;
#else
		pthread_join(thread, nullptr);
#endif
		started = false;
	}
};

static const dax_sql_js::Module *FindModule(const char *name) {
	for (size_t i = 0; i < dax_sql_js::MODULE_COUNT; i++) {
		if (strcmp(dax_sql_js::MODULES[i].name, name) == 0) {
			return &dax_sql_js::MODULES[i];
		}
	}
	return nullptr;
}

// The modules are the ones embedded at build time (cmake/embed_js.cmake), by their path:
// glue.js, dax-sql/src/..., dax-sql/formats/..., yaml/dist/...
static JSModuleDef *LoadModule(JSContext *ctx, const char *name, void *opaque) {
	auto module = FindModule(name);
	if (!module) {
		JS_ThrowReferenceError(ctx, "module %s is not part of the dax_sql extension", name);
		return nullptr;
	}
	auto compiled = JS_Eval(ctx, reinterpret_cast<const char *>(module->data), module->size, name,
	                        JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
	if (JS_IsException(compiled)) {
		return nullptr;
	}
	auto def = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(compiled));
	JS_FreeValue(ctx, compiled);
	return def;
}

static string ToString(JSContext *ctx, JSValueConst value) {
	size_t len;
	auto text = JS_ToCStringLen(ctx, &len, value);
	if (!text) {
		return "(no message)";
	}
	string result(text, len);
	JS_FreeCString(ctx, text);
	return result;
}

// The pending exception, as the DuckDB exception its code names.
[[noreturn]] static void ThrowPending(JSContext *ctx) {
	auto error = JS_GetException(ctx);
	string message;
	string code;
	if (JS_IsError(error)) {
		auto m = JS_GetPropertyStr(ctx, error, "message");
		message = ToString(ctx, m);
		JS_FreeValue(ctx, m);
		auto c = JS_GetPropertyStr(ctx, error, "code");
		if (JS_IsString(c)) {
			code = ToString(ctx, c);
		}
		JS_FreeValue(ctx, c);
	} else {
		message = ToString(ctx, error);
	}
	JS_FreeValue(ctx, error);
	if (code == "SYNTAX") {
		throw ParserException(message);
	}
	if (code == "SEMANTIC") {
		throw BinderException(message);
	}
	if (code == "UNSUPPORTED") {
		throw NotImplementedException(message);
	}
	if (code == "CATALOG") {
		throw CatalogException(message);
	}
	throw InvalidInputException(message);
}

JsEngine::JsEngine() : worker(std::make_unique<Worker>()) {
	try {
		worker->Run([&]() { Start(); });
	} catch (...) {
		try {
			worker->Run([&]() { Cleanup(); });
		} catch (...) {
		}
		worker.reset();
		throw;
	}
}

// QuickJS does not ship ECMA-402 (Intl), which dax-sql uses at module load time for
// Intl.Collator('en', { sensitivity: 'accent' }) (constant text comparisons) and
// Intl.DateTimeFormat (localized weekday/month names in FORMAT). Install a minimal shim on
// globalThis before evaluating ES modules.
static const char *const INTL_SHIM = R"JS(
if (typeof globalThis.Intl === 'undefined') {
  const EN = {
    dl: ['Sunday','Monday','Tuesday','Wednesday','Thursday','Friday','Saturday'],
    ds: ['Sun','Mon','Tue','Wed','Thu','Fri','Sat'],
    ml: ['January','February','March','April','May','June','July','August','September','October','November','December'],
    ms: ['Jan','Feb','Mar','Apr','May','Jun','Jul','Aug','Sep','Oct','Nov','Dec'],
  };
  const FR = {
    dl: ['dimanche','lundi','mardi','mercredi','jeudi','vendredi','samedi'],
    ds: ['dim.','lun.','mar.','mer.','jeu.','ven.','sam.'],
    ml: ['janvier','f\u00e9vrier','mars','avril','mai','juin','juillet','ao\u00fbt','septembre','octobre','novembre','d\u00e9cembre'],
    ms: ['janv.','f\u00e9vr.','mars','avr.','mai','juin','juil.','ao\u00fbt','sept.','oct.','nov.','d\u00e9c.'],
  };
  const DE = {
    dl: ['Sonntag','Montag','Dienstag','Mittwoch','Donnerstag','Freitag','Samstag'],
    ds: ['So','Mo','Di','Mi','Do','Fr','Sa'],
    ml: ['Januar','Februar','M\u00e4rz','April','Mai','Juni','Juli','August','September','Oktober','November','Dezember'],
    ms: ['Jan','Feb','M\u00e4r','Apr','Mai','Jun','Jul','Aug','Sep','Okt','Nov','Dez'],
  };
  const ES = {
    dl: ['domingo','lunes','martes','mi\u00e9rcoles','jueves','viernes','s\u00e1bado'],
    ds: ['dom','lun','mar','mi\u00e9','jue','vie','s\u00e1b'],
    ml: ['enero','febrero','marzo','abril','mayo','junio','julio','agosto','septiembre','octubre','noviembre','diciembre'],
    ms: ['ene','feb','mar','abr','may','jun','jul','ago','sept','oct','nov','dic'],
  };
  const LOC = { 'fr-fr': FR, 'fr-ch': FR, fr: FR, 'de-de': DE, 'de-ch': DE, de: DE, 'es-es': ES, es: ES };
  const stripMarks = s => s.normalize('NFD').replace(/[\u0300-\u036f]/g, '');
  const cmpStr = (a, b) => (a < b ? -1 : a > b ? 1 : 0);
  globalThis.Intl = {
    Collator: class Collator {
      constructor(_locale, opts = {}) { this.sensitivity = opts.sensitivity || 'variant'; }
      compare(a, b) {
        const sa = String(a), sb = String(b);
        if (sa === sb) return 0;
        const pa = stripMarks(sa).toLowerCase(), pb = stripMarks(sb).toLowerCase();
        const p = cmpStr(pa, pb);
        if (p !== 0 || this.sensitivity === 'base') return p;
        const la = sa.normalize('NFC').toLowerCase(), lb = sb.normalize('NFC').toLowerCase();
        const c = cmpStr(la, lb);
        if (c !== 0 || this.sensitivity === 'accent') return c;
        return cmpStr(sa.normalize('NFC'), sb.normalize('NFC'));
      }
    },
    DateTimeFormat: class DateTimeFormat {
      constructor(locale, opts = {}) {
        this.opts = opts;
        this.loc = LOC[String(locale || '').toLowerCase()] || EN;
      }
      format(d) {
        const dt = d instanceof Date ? d : new Date(d);
        if (this.opts.weekday) return (this.opts.weekday === 'short' ? this.loc.ds : this.loc.dl)[dt.getUTCDay()];
        if (this.opts.month) return (this.opts.month === 'short' ? this.loc.ms : this.loc.ml)[dt.getUTCMonth()];
        return dt.toISOString();
      }
    },
  };
}
)JS";

void JsEngine::Start() {
	rt = JS_NewRuntime();
	JS_SetMaxStackSize(rt, JS_STACK_SIZE);
	JS_SetModuleLoaderFunc(rt, nullptr, LoadModule, nullptr);
	ctx = JS_NewContext(rt);
	auto shim = JS_Eval(ctx, INTL_SHIM, strlen(INTL_SHIM), "<intl-shim>", JS_EVAL_TYPE_GLOBAL);
	if (JS_IsException(shim)) {
		ThrowPending(ctx);
	}
	JS_FreeValue(ctx, shim);
	auto glue = FindModule("glue.js");
	if (!glue) {
		throw InternalException("dax_sql: glue.js is not embedded");
	}
	auto evaluated =
	    JS_Eval(ctx, reinterpret_cast<const char *>(glue->data), glue->size, "glue.js", JS_EVAL_TYPE_MODULE);
	if (JS_IsException(evaluated)) {
		ThrowPending(ctx);
	}
	// A module's evaluation is a promise: settle it.
	JSContext *job_ctx;
	while (JS_ExecutePendingJob(rt, &job_ctx) > 0) {
	}
	if (JS_IsPromise(evaluated) && JS_PromiseState(ctx, evaluated) == JS_PROMISE_REJECTED) {
		auto reason = JS_PromiseResult(ctx, evaluated);
		JS_FreeValue(ctx, evaluated);
		JS_Throw(ctx, reason);
		ThrowPending(ctx);
	}
	JS_FreeValue(ctx, evaluated);
}

void JsEngine::Cleanup() {
	if (ctx) {
		JS_FreeContext(ctx);
		ctx = nullptr;
	}
	if (rt) {
		JS_FreeRuntime(rt);
		rt = nullptr;
	}
}

JsEngine::~JsEngine() {
	if (worker) {
		try {
			worker->Run([&]() { Cleanup(); });
		} catch (...) {
		}
		worker.reset();
	}
}

string JsEngine::Call(const char *fn, const vector<string> &args) {
	std::lock_guard<std::mutex> guard(lock);
	string text;
	worker->Run([&]() { text = CallHere(fn, args); });
	return text;
}

string JsEngine::CallHere(const char *fn, const vector<string> &args) {
	// Keep the stack limit anchored to this worker thread's current frame.
	JS_UpdateStackTop(rt);
	auto global = JS_GetGlobalObject(ctx);
	auto api = JS_GetPropertyStr(ctx, global, "dax_sql");
	auto function = JS_GetPropertyStr(ctx, api, fn);
	vector<JSValue> argv;
	for (auto &arg : args) {
		argv.push_back(JS_NewStringLen(ctx, arg.c_str(), arg.size()));
	}
	auto result = JS_Call(ctx, function, api, static_cast<int>(argv.size()), argv.data());
	for (auto &arg : argv) {
		JS_FreeValue(ctx, arg);
	}
	JS_FreeValue(ctx, function);
	JS_FreeValue(ctx, api);
	JS_FreeValue(ctx, global);
	if (JS_IsException(result)) {
		ThrowPending(ctx);
	}
	auto text = ToString(ctx, result);
	JS_FreeValue(ctx, result);
	return text;
}

} // namespace duckdb
