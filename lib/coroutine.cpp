#include "coroutine.hpp"
#include <stdexcept>

thread_local LuaCoroutine* current_coroutine = nullptr;

LuaCoroutine::LuaCoroutine(LuaCallable* f) : func(f) {
	luax_gc_register(this);
	if (func) func->retain();
#if !defined(__linux__)
	// Start the persistent worker thread
	worker = std::thread(&LuaCoroutine::run, this);
#endif
}

LuaCoroutine::~LuaCoroutine() {
#if defined(__linux__)
	// Destroy the suspended state-machine frame before releasing its callable.
	root_task = LuaTask{};
#else
	// Signal the worker thread to terminate and wake it up
	{
		std::lock_guard<std::mutex> lock(mtx);
		terminate = true;
	}
	cv.notify_all();
	
	// Wait for the worker thread to safely destroy its own memory and exit
	if (worker.joinable()) {
		worker.join();
	}
#endif
	if (func) func->release();
}

void LuaCoroutine::trace(
	LuaClosureEnvironment::TraceVisitor visitor, void* context) const {
	if (!visitor) return;
	if (func) {
		LuaValue function(func);
		visitor(function, context);
		func->trace(visitor, context);
	}
#if defined(__linux__)
	root_task.trace(visitor, context);
#endif
}

void LuaCoroutine::gc_trace(LuaGCVisitor visitor, void* context) const {
	if (func) visitor(func, context);
#if defined(__linux__)
	struct TraceContext {
		LuaGCVisitor visitor;
		void* context;
	} trace_context{visitor, context};
	root_task.trace([](const LuaValue& value, void* opaque) {
		auto& state = *static_cast<TraceContext*>(opaque);
		luax_gc_visit_value(value, state.visitor, state.context);
	}, &trace_context);
#endif
}

void LuaCoroutine::gc_clear() {
#if defined(__linux__)
	root_task.clear();
#endif
	auto* previous = func;
	func = nullptr;
	if (previous) previous->release();
	status = Status::DEAD;
}

#if !defined(__linux__)
// Internal exception used to safely unwind the C++ stack if a coroutine is
// garbage-collected while its fallback worker is suspended.
struct CoroutineTerminated : public std::exception {};

void LuaCoroutine::run() {
	while (true) {
		{
			std::unique_lock<std::mutex> lock(mtx);
			cv.wait(lock, [this] { return (started && status == Status::RUNNING) || terminate; });
			if (terminate) break;

			// Safely copy inbound arguments onto the Worker Thread's allocator
			args.assign(in_args_ptr, in_args_ptr + in_args_size);
		}

		try {
			current_coroutine = this;
			LuaValueVector exec_results;
			
			// Execute the Lua function
			func->call(args.data(), args.size(), exec_results);

			// Normal completion
			std::unique_lock<std::mutex> lock(mtx);
			results = std::move(exec_results);
			out_args_ptr = results.data();
			out_args_size = results.size();
			status = Status::DEAD;
			results_copied = false;
		}
		catch (const CoroutineTerminated&) {
			// Thread was GC'd by Lua while yielding; unwind stack cleanly
			std::unique_lock<std::mutex> lock(mtx);
			status = Status::DEAD;
			out_args_size = 0;
			results_copied = false;
		}
		catch (const std::exception& e) {
			std::unique_lock<std::mutex> lock(mtx);
			results = { LuaValue(std::string(e.what())) };
			out_args_ptr = results.data();
			out_args_size = results.size();
			status = Status::DEAD;
			error_occurred = true;
			results_copied = false;
		}
		catch (...) {
			std::unique_lock<std::mutex> lock(mtx);
			results = { LuaValue(std::string_view("unknown error")) };
			out_args_ptr = results.data();
			out_args_size = results.size();
			status = Status::DEAD;
			error_occurred = true;
			results_copied = false;
		}

		current_coroutine = nullptr;

		{
			std::unique_lock<std::mutex> lock(mtx);
			cv.notify_all(); // Wake up the caller of resume()
			
			// Wait until the Main Thread has finished copying the results
			cv.wait(lock, [this] { return results_copied || terminate; });
			
			// Safely clear memory allocated by THIS thread
			results.clear();
			args.clear();

			if (status == Status::DEAD) {
				// Wait for ~LuaCoroutine to set terminate
				cv.wait(lock, [this] { return terminate; });
				break;
			}
		}
	}

	// ==========================================
	// CRITICAL LIFETIME FIX FOR NESTED COROUTINES
	// ==========================================
	LuaCallable* local_func;
	{
		std::lock_guard<std::mutex> lock(mtx);
		args.clear();
		results.clear();
		local_func = func; // Take ownership of the function
		func = nullptr;
	}
	
	// Destroy the function environment (which contains nested coroutines) 
	// ON THE THREAD THAT CREATED THEM. This prevents cross-thread frees 
	// from triggering "unaligned tcache chunk" crashes.
	if (local_func) local_func->release();

	// Safely flush the pool now that all LuaValues on this thread are dead
	luax_flush_thread_pool();

	{
		std::lock_guard<std::mutex> lock(mtx);
		status = Status::DEAD;
		cv.notify_all();
	}
}

void LuaCoroutine::resume(const LuaValue* resume_args, size_t n_resume_args, LuaValueVector& out) {
	std::unique_lock<std::mutex> lock(mtx);

	if (status == Status::DEAD) {
		out.assign({ LuaValue(false), LuaValue(std::string_view("cannot resume dead coroutine")) });
		return;
	}

	// Provide pointers for the worker thread to copy
	in_args_ptr = resume_args;
	in_args_size = n_resume_args;
	status = Status::RUNNING;
	started = true;

	cv.notify_all();

	// Wait for the worker thread to suspend or die
	cv.wait(lock, [this] { return status != Status::RUNNING; });

	// Deep copy the results to the Main Thread's pool
	try {
		if (error_occurred) {
			out.assign({ LuaValue(false), out_args_size ? out_args_ptr[0] : LuaValue() });
		} else {
			out.reserve(out_args_size + 1);
			out.assign({ LuaValue(true) });
			out.insert(out.end(), out_args_ptr, out_args_ptr + out_args_size);
		}
	} catch (...) {
		results_copied = true;
		cv.notify_all();
		throw;
	}

	// Tell the worker it can now safely clear its results buffer
	results_copied = true;
	cv.notify_all();
}

void LuaCoroutine::yield(const LuaValue* yield_args, size_t n_args, LuaValueVector& out) {
	LuaCoroutine* self = current_coroutine;
	if (!self) throw std::runtime_error("attempt to yield from outside a coroutine");

	std::unique_lock<std::mutex> lock(self->mtx);
	
	// Allocate results on the Worker Thread
	self->results.assign(yield_args, yield_args + n_args);
	self->out_args_ptr = self->results.data();
	self->out_args_size = self->results.size();
	self->status = Status::SUSPENDED;
	self->results_copied = false;

	self->cv.notify_all(); // Wake up resume() caller

	// Wait until the coroutine is resumed again
	self->cv.wait(lock, [self] { return self->status == Status::RUNNING || self->terminate; });

	// If garbage collected while waiting, unwind the C++ stack gracefully
	if (self->terminate) {
		throw CoroutineTerminated();
	}

	// Waking up from resume! Deep copy new inbound arguments
	self->args.assign(self->in_args_ptr, self->in_args_ptr + self->in_args_size);
	out = self->args; 
	self->results.clear(); // Safely clear old yield results
}
#else
namespace {
struct CurrentCoroutineScope {
	LuaCoroutine* previous;
	explicit CurrentCoroutineScope(LuaCoroutine* value)
		: previous(current_coroutine) { current_coroutine = value; }
	~CurrentCoroutineScope() { current_coroutine = previous; }
};
}

void LuaCoroutine::resume(
	const LuaValue* resume_args, size_t n_resume_args, LuaValueVector& out) {
	if (status == Status::DEAD) {
		out.assign({LuaValue(false), LuaValue(std::string_view("cannot resume dead coroutine"))});
		return;
	}

	try {
		status = Status::RUNNING;
		CurrentCoroutineScope scope(this);
		const LuaSmallResults* yielded;
		if (!started) {
			started = true;
			root_task = func->start(call_context, resume_args, n_resume_args);
			yielded = root_task.resume_yielded();
		} else {
			yielded = root_task.resume_yielded(resume_args, n_resume_args);
		}

		if (yielded) {
			if (yielded->size() == 1) {
				out.assign_inline({LuaValue(true), (*yielded)[0]});
			} else {
				out.clear();
				out.reserve(yielded->size() + 1);
				out.push_back(LuaValue(true));
				for (const auto& value : *yielded) out.push_back(value);
			}
			status = Status::SUSPENDED;
			return;
		}

		if (!root_task.done()) {
			throw std::runtime_error("coroutine suspended without yielding");
		}
		auto completed = root_task.take_results();
		out.clear();
		out.reserve(completed.size() + 1);
		out.push_back(LuaValue(true));
		for (auto& value : completed) out.push_back(std::move(value));
		status = Status::DEAD;
	} catch (const std::exception& error) {
		status = Status::DEAD;
		out.assign({LuaValue(false), LuaValue(std::string(error.what()))});
	} catch (...) {
		status = Status::DEAD;
		out.assign({LuaValue(false), LuaValue(std::string_view("unknown error"))});
	}
}

void LuaCoroutine::yield(const LuaValue*, size_t, LuaValueVector&) {
	if (!current_coroutine) {
		throw std::runtime_error("attempt to yield from outside a coroutine");
	}
	throw std::runtime_error("attempt to yield across a C-call boundary");
}
#endif

// --- Bindings ---

void coroutine_create(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args > 0) {
		switch (args[0].index()) {
			case INDEX_FUNCTION:
				out.push_back(LuaValue(new LuaCoroutine(args[0].get<LuaCallable*>())));
				return;
			default:
				break;
		}
	}
	throw std::runtime_error("function expected");
}

void coroutine_resume(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args > 0) {
		switch (args[0].index()) {
			case INDEX_COROUTINE: {
				auto co = args[0].get<LuaCoroutine*>();
				co->resume(n_args > 1 ? args + 1 : nullptr, n_args > 1 ? n_args - 1 : 0, out);
				return;
			}
			default:
				break;
		}
	}
	throw std::runtime_error("thread expected");
}

void coroutine_yield(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	LuaCoroutine::yield(args, n_args, out);
}

LuaValue coroutine_status_value(const LuaValue& thread) {
	enum StatusIndex { Running, Dead, Suspended, Invalid };
	static const LuaValue names[] = {"running", "dead", "suspended", "invalid"};
	if ((thread.raw_data() & TAG_MASK) != TAG_CORO) return names[Invalid];
	const auto* co = thread.get<LuaCoroutine*>();
	if (co == current_coroutine) return names[Running];
	return names[co->status == LuaCoroutine::Status::DEAD ? Dead : Suspended];
}

void coroutine_status(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	out.push_back(coroutine_status_value(n_args > 0 ? args[0] : LuaValue()));
}

void coroutine_running(const LuaValue*, size_t, LuaValueVector& out) {
	if (current_coroutine) out.assign({LuaValue(current_coroutine), LuaValue(false)});
	else out.assign({LuaValue(), LuaValue(true)});
}

void coroutine_wrap(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	LuaValueVector res;
	coroutine_create(args, n_args, res);
	LuaValue co_val = res[0];
	auto environment = make_lua_closure_environment(co_val);
	auto* roots = environment.get();
	out.push_back(LuaValue(make_lua_callable([roots](const LuaValue* a, size_t n, LuaValueVector& o) {
		const LuaValue& co_val = std::get<0>(roots->values);
		auto co = co_val.get<LuaCoroutine*>();
		LuaValueVector w_out;
		co->resume(a, n, w_out);
		if (w_out.empty()) return;
		
		switch (w_out[0].index()) {
			case INDEX_BOOLEAN:
				if (!w_out[0].get<bool>()) {
					throw std::runtime_error(w_out.size() > 1 ? to_cpp_string(w_out[1]) : "unknown error");
				}
				break;
			default:
				break;
		}
		w_out.erase(w_out.begin());
		o = std::move(w_out);
	}, environment)));
}

LuaObject* create_coroutine_library() {
	auto lib = new LuaObject();
	lib->set("create", LUA_C_FUNC(coroutine_create));
	lib->set("resume", LUA_C_FUNC(coroutine_resume));
	lib->set("yield", LUA_C_FUNC(coroutine_yield));
	lib->set("status", LUA_C_FUNC(coroutine_status));
	lib->set("running", LUA_C_FUNC(coroutine_running));
	lib->set("wrap", LUA_C_FUNC(coroutine_wrap));
	return lib;
}
