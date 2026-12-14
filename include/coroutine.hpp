#ifndef COROUTINE_HPP
#define COROUTINE_HPP

#include "lua_object.hpp"
#include <memory>
#include <vector>
#include <exception>
#if !defined(__linux__)
#include <thread>
#include <mutex>
#include <condition_variable>
#endif

class LuaCoroutine : public LuaRefCounted {
public:
	enum class Status { SUSPENDED, RUNNING, DEAD };

	LuaCallable* func;
	Status status = Status::SUSPENDED;
	bool started = false;

#if defined(__linux__)
	LuaCallContext call_context{true};
	LuaTask root_task;
#else
	std::thread worker;
	
	std::mutex mtx;
	std::condition_variable cv;

	// Memory exclusively owned and mutated by the worker thread
	LuaValueVector args;
	LuaValueVector results;
	bool error_occurred = false;
	
	// Synchronization states
	bool terminate = false;
	bool results_copied = false;

	// Handover pointers (read-only for the receiving thread)
	const LuaValue* in_args_ptr = nullptr;
	size_t in_args_size = 0;
	
	const LuaValue* out_args_ptr = nullptr;
	size_t out_args_size = 0;
#endif

	LuaCoroutine(LuaCallable* f);
	~LuaCoroutine();
	void* operator new(std::size_t size) {
		luax_gc_allocation_checkpoint(size);
		void* result = LuaObjectPool::allocate(size);
		luax_alloc_stats::record_object_allocate(LuaAllocObjectType::Coroutine, size);
		return result;
	}
	void operator delete(void* ptr, std::size_t size) noexcept {
		luax_alloc_stats::record_object_deallocate(LuaAllocObjectType::Coroutine);
		LuaObjectPool::deallocate(ptr, size);
	}

#if !defined(__linux__)
	void run();
#endif
	void resume(const LuaValue* args, size_t n_args, LuaValueVector& out);
	static void yield(const LuaValue* args, size_t n_args, LuaValueVector& out);
	void trace(LuaClosureEnvironment::TraceVisitor visitor, void* context) const;
	bool gc_is_container() const noexcept override { return true; }
	void gc_trace(LuaGCVisitor visitor, void* context) const override;
	void gc_clear() override;
};

extern thread_local LuaCoroutine* current_coroutine;

void coroutine_create(const LuaValue* args, size_t n_args, LuaValueVector& out);
void coroutine_resume(const LuaValue* args, size_t n_args, LuaValueVector& out);
void coroutine_yield(const LuaValue* args, size_t n_args, LuaValueVector& out);
void coroutine_status(const LuaValue* args, size_t n_args, LuaValueVector& out);
void coroutine_running(const LuaValue* args, size_t n_args, LuaValueVector& out);
void coroutine_wrap(const LuaValue* args, size_t n_args, LuaValueVector& out);

inline bool is_coroutine_yield(const LuaValue& callable) {
	return callable.raw_data() == LuaValue(LUA_C_FUNC(coroutine_yield)).raw_data();
}

LuaValue coroutine_status_value(const LuaValue& thread);

inline LuaValue lua_coroutine_status(const LuaValue& callable, const LuaValue& thread) {
	if (callable.raw_data() == LuaValue(LUA_C_FUNC(coroutine_status)).raw_data()) [[likely]]
		return coroutine_status_value(thread);
	return lua_call1(callable, thread);
}

inline void lua_coroutine_resume(const LuaValue& callable, LuaValueVector& out,
	const LuaValue& thread, const LuaValue& value) {
	if (callable.raw_data() == LuaValue(LUA_C_FUNC(coroutine_resume)).raw_data() &&
		(thread.raw_data() & TAG_MASK) == TAG_CORO) [[likely]] {
		const LuaValue target = thread;
		const LuaValue argument = value;
		out.clear();
		target.get<LuaCoroutine*>()->resume(&argument, 1, out);
		return;
	}
	call_lua_value(callable, out, thread, value);
}

// Generated calls use this awaiter after resolving the actual builtin.
struct LuaYieldAwaiter {
	LuaValue* args;
	size_t count;
	LuaSmallResults& out;
	LuaTask::promise_type* promise{};

	bool await_ready() const noexcept { return false; }
	void await_suspend(LuaTask::handle_type handle) {
		promise = &handle.promise();
		auto& values = promise->yielded_values;
		if (count == 0) values.clear();
		else values.assign(std::make_move_iterator(args), std::make_move_iterator(args + count));
		promise->has_yielded = true;
	}
	void await_resume() noexcept { out = std::move(promise->resume_values); }
};

LuaObject* create_coroutine_library();

#endif
