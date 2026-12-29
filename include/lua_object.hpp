#ifndef LUA_OBJECT_HPP
#define LUA_OBJECT_HPP

#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <variant>
#include <memory>
#include <optional>
#include <functional>
#include <stdexcept>
#include "lua_value.hpp"
#include "pool_allocator.hpp"
#include "flat_lua_map.hpp"
#include <cmath>
#include <algorithm>
#include <iostream>
#include <atomic>
#include <climits>
#include <exception>
#include <coroutine>
#include <tuple>
#include <type_traits>

// Forward declaration
class LuaObject;

LuaValueVector& luax_get_ret_buf();
void luax_release_ret_buf();

struct LuaRetBufGuard {
	LuaValueVector& buf;
	LuaRetBufGuard() : buf(luax_get_ret_buf()) {}
	~LuaRetBufGuard() { luax_release_ret_buf(); }
};

struct LuaString : public LuaRefCounted {
private:
    friend class LuaValue;
    friend class LuaObject;
    std::string str;
    // If a table already interned this key, reuse its tagged identity.
    // The extra word fits in the existing 64-byte slab class on x86-64.
    uint64_t interned_key{0};
public:
    // Only the unique-owner concatenation paths mutate an existing string.
    std::string& writable() noexcept {
        interned_key = 0;
        return str;
    }
    LuaString(std::string_view s) : str(s) {}
    LuaString(std::in_place_t, std::string&& s) : str(std::move(s)) {}

    void* operator new(std::size_t size) {
		luax_gc_allocation_checkpoint(size);
		void* result = LuaObjectPool::allocate(size);
		luax_alloc_stats::record_object_allocate(LuaAllocObjectType::String, size);
		return result;
    }
    void operator delete(void* ptr, std::size_t size) noexcept {
		luax_alloc_stats::record_object_deallocate(LuaAllocObjectType::String);
        LuaObjectPool::deallocate(ptr, size);
    }
};

struct LuaCallContext {
	bool continuation_aware{false};
};

class LuaTaskAwaiter;
class LuaFrameRootRegistration;

class LuaTask {
public:
	using TraceVisitor = void (*)(const LuaValue&, void*);
	enum class Status : unsigned char { Completed, Suspended, Failed };
	struct promise_type;
	struct RootRegistrationAwaiter;
	using handle_type = std::coroutine_handle<promise_type>;

	LuaTask() = default;
	explicit LuaTask(LuaSmallResults results)
		: status_(Status::Completed), results_(std::move(results)) {}
	explicit LuaTask(std::exception_ptr error)
		: status_(Status::Failed), error_(std::move(error)) {}
	explicit LuaTask(handle_type handle) : status_(Status::Suspended), handle_(handle) {}
	LuaTask(const LuaTask&) = delete;
	LuaTask& operator=(const LuaTask&) = delete;
	LuaTask(LuaTask&& other) noexcept;
	LuaTask& operator=(LuaTask&& other) noexcept;
	~LuaTask();

	[[nodiscard]] Status status() const noexcept;
	[[nodiscard]] bool done() const noexcept;
	[[nodiscard]] bool yielded() const noexcept;
	[[nodiscard]] const LuaSmallResults* yielded_values() const noexcept;
	LuaSmallResults& results() &;
	const LuaSmallResults& results() const &;
	const LuaSmallResults& yielded_results() const;
	LuaSmallResults take_results();
	void rethrow_if_failed() const;
	void resume(const LuaValue* args = nullptr, size_t n_args = 0);
	[[nodiscard]] const LuaSmallResults* resume_yielded(const LuaValue* args = nullptr, size_t n_args = 0);
	void run_synchronously();
	void trace(TraceVisitor visitor, void* context) const;
	void clear() noexcept { reset(); }

	static LuaTask make_yield(LuaSmallResults values);
	static RootRegistrationAwaiter register_roots(
		const LuaSmallResults& first, const LuaSmallResults& second,
		const LuaSmallResults& third, const LuaSmallResults& fourth);
	LuaTaskAwaiter operator co_await() &&;

private:
	friend class LuaTaskAwaiter;
	handle_type active_leaf() const noexcept;
	void reset() noexcept;

	Status status_{Status::Completed};
	LuaSmallResults results_;
	std::exception_ptr error_;
	handle_type handle_{};
	bool yield_request_{false};
};

struct LuaTask::promise_type {
	static void* operator new(std::size_t size) {
		luax_gc_allocation_checkpoint(size);
		return LuaObjectPool::allocate(size);
	}
	static void operator delete(void* pointer, std::size_t size) noexcept {
		LuaObjectPool::deallocate(pointer, size);
	}
	LuaSmallResults results;
	LuaSmallResults yielded_values;
	LuaSmallResults resume_values;
	std::exception_ptr error;
	handle_type awaiting_child{};
	std::coroutine_handle<> parent{};
	const LuaSmallResults* frame_roots[4]{};
	LuaFrameRootRegistration* frame_value_roots{};
	bool has_yielded{false};

	LuaTask get_return_object() { return LuaTask(handle_type::from_promise(*this)); }
	std::suspend_always initial_suspend() const noexcept { return {}; }
	struct FinalAwaiter {
		bool await_ready() const noexcept { return false; }
		std::coroutine_handle<> await_suspend(handle_type handle) const noexcept {
			return handle.promise().parent ? handle.promise().parent : std::noop_coroutine();
		}
		void await_resume() const noexcept {}
	};
	FinalAwaiter final_suspend() const noexcept { return {}; }
	void return_value(LuaSmallResults value) { results = std::move(value); }
	void unhandled_exception() noexcept { error = std::current_exception(); }
};

struct LuaTask::RootRegistrationAwaiter {
	const LuaSmallResults* roots[4];
	mutable promise_type* promise{};
	bool await_ready() const noexcept { return false; }
	handle_type await_suspend(handle_type handle) const noexcept {
		promise = &handle.promise();
		for (size_t index = 0; index < 4; ++index) {
			handle.promise().frame_roots[index] = roots[index];
		}
		return handle;
	}
	promise_type& await_resume() const noexcept { return *promise; }
};

class LuaFrameRootRegistration {
public:
	LuaFrameRootRegistration(LuaTask::promise_type& owner, const LuaValue& value) noexcept
		: owner_(&owner), value_(&value), next_(owner.frame_value_roots) {
		owner.frame_value_roots = this;
	}
	LuaFrameRootRegistration(const LuaFrameRootRegistration&) = delete;
	LuaFrameRootRegistration& operator=(const LuaFrameRootRegistration&) = delete;
	~LuaFrameRootRegistration() {
		if (!owner_) return;
		auto** link = &owner_->frame_value_roots;
		while (*link && *link != this) link = &(*link)->next_;
		if (*link == this) *link = next_;
	}

	const LuaValue& value() const noexcept { return *value_; }
	const LuaFrameRootRegistration* next() const noexcept { return next_; }

private:
	LuaTask::promise_type* owner_;
	const LuaValue* value_;
	LuaFrameRootRegistration* next_;
};

class LuaTaskAwaiter {
public:
	explicit LuaTaskAwaiter(LuaTask&& task) noexcept : task_(std::move(task)) {}
	bool await_ready() const noexcept { return !task_.yield_request_ && task_.done(); }
	std::coroutine_handle<> await_suspend(LuaTask::handle_type parent) noexcept;
	LuaSmallResults await_resume();

private:
	LuaTask task_;
	LuaTask::handle_type parent_{};
};

struct LuaRecursiveCallCell : LuaRefCounted {
	LuaRecursiveCallCell() { luax_gc_register(this); }
	LuaValue callable;
	LuaValue get() const { return callable; }
	bool gc_is_container() const noexcept override { return true; }
	void gc_trace(LuaGCVisitor visitor, void* context) const override {
		luax_gc_visit_value(callable, visitor, context);
	}
	void gc_clear() override { callable = LuaValue(); }
};

template <typename T>
class LuaIntrusivePtr {
public:
	LuaIntrusivePtr() = default;
	explicit LuaIntrusivePtr(T* value) : value_(value) { retain(); }
	LuaIntrusivePtr(const LuaIntrusivePtr& other) : value_(other.value_) { retain(); }
	LuaIntrusivePtr(LuaIntrusivePtr&& other) noexcept : value_(other.value_) { other.value_ = nullptr; }
	~LuaIntrusivePtr() { release(); }

	LuaIntrusivePtr& operator=(const LuaIntrusivePtr& other) {
		if (this != &other) {
			T* next = other.value_;
			if (next) next->retain();
			release();
			value_ = next;
		}
		return *this;
	}
	LuaIntrusivePtr& operator=(LuaIntrusivePtr&& other) noexcept {
		if (this != &other) {
			release();
			value_ = other.value_;
			other.value_ = nullptr;
		}
		return *this;
	}

	T* get() const noexcept { return value_; }
	T* operator->() const noexcept { return value_; }
	explicit operator bool() const noexcept { return value_ != nullptr; }
	void reset() noexcept {
		release();
		value_ = nullptr;
	}

private:
	void retain() { if (value_) value_->retain(); }
	void release() { if (value_) value_->release(); }
	T* value_{nullptr};
};

template <typename T, typename... Args>
LuaIntrusivePtr<T> make_lua_intrusive(Args&&... args) {
	return LuaIntrusivePtr<T>(new T(std::forward<Args>(args)...));
}

template <typename T>
struct LuaIntrusivePtrTraits {
	static constexpr bool is_intrusive = false;
};

template <typename T>
struct LuaIntrusivePtrTraits<LuaIntrusivePtr<T>> {
	static constexpr bool is_intrusive = true;
	using element_type = T;
};

class LuaClosureEnvironment : public LuaRefCounted {
public:
	using TraceVisitor = void (*)(const LuaValue&, void*);
	LuaClosureEnvironment() { luax_gc_register(this); }
	void* operator new(std::size_t size) {
		luax_gc_allocation_checkpoint(size);
		return LuaObjectPool::allocate(size);
	}
	void operator delete(void* ptr, std::size_t size) noexcept {
		LuaObjectPool::deallocate(ptr, size);
	}
	virtual void trace(TraceVisitor, void*) const {}
	bool gc_is_container() const noexcept override { return true; }
	~LuaClosureEnvironment() override = default;
};

template <typename... Values>
class LuaGeneratedClosureEnvironment final : public LuaClosureEnvironment {
public:
	explicit LuaGeneratedClosureEnvironment(Values... initial)
		: values(std::move(initial)...) {
		luax_alloc_stats::record_object_allocate(
			LuaAllocObjectType::ClosureEnvironment, sizeof(*this));
	}
	~LuaGeneratedClosureEnvironment() override {
		luax_alloc_stats::record_object_deallocate(LuaAllocObjectType::ClosureEnvironment);
	}
	void trace(TraceVisitor visitor, void* context) const override {
		std::apply([&](const auto&... value) {
			(trace_one(value, visitor, context), ...);
		}, values);
	}
	void gc_trace(LuaGCVisitor visitor, void* context) const override {
		std::apply([&](const auto&... value) {
			(gc_trace_one(value, visitor, context), ...);
		}, values);
	}
	void gc_clear() override {
		std::apply([](auto&... value) {
			(gc_clear_one(value), ...);
		}, values);
	}
	std::tuple<Values...> values;

private:
	template <typename T>
	static void trace_one(const T& value, TraceVisitor visitor, void* context) {
		using Value = std::remove_cvref_t<T>;
		if constexpr (std::is_same_v<Value, LuaValue>) {
			visitor(value, context);
		} else if constexpr (LuaIntrusivePtrTraits<Value>::is_intrusive) {
			using Element = typename LuaIntrusivePtrTraits<Value>::element_type;
			if constexpr (std::is_same_v<Element, LuaRecursiveCallCell>) {
				if (value) visitor(value->callable, context);
			} else if constexpr (std::is_base_of_v<LuaClosureEnvironment, Element>) {
				if (value) value->trace(visitor, context);
			}
		}
	}
	template <typename T>
	static void gc_trace_one(const T& value, LuaGCVisitor visitor, void* context) {
		using Value = std::remove_cvref_t<T>;
		if constexpr (std::is_same_v<Value, LuaValue>) {
			luax_gc_visit_value(value, visitor, context);
		} else if constexpr (LuaIntrusivePtrTraits<Value>::is_intrusive) {
			if (value) visitor(value.get(), context);
		}
	}
	template <typename T>
	static void gc_clear_one(T& value) {
		using Value = std::remove_cvref_t<T>;
		if constexpr (std::is_same_v<Value, LuaValue>) {
			value = LuaValue();
		} else if constexpr (LuaIntrusivePtrTraits<Value>::is_intrusive) {
			value.reset();
		}
	}
};

template <typename... Values>
auto make_lua_closure_environment(Values&&... values) {
	using Environment = LuaGeneratedClosureEnvironment<std::decay_t<Values>...>;
	return make_lua_intrusive<Environment>(std::forward<Values>(values)...);
}

template <typename F>
class LuaClosureEnvironmentImpl final : public LuaClosureEnvironment {
public:
	explicit LuaClosureEnvironmentImpl(F&& value) : function(std::forward<F>(value)) {
		luax_alloc_stats::record_object_allocate(
			LuaAllocObjectType::ClosureEnvironment, sizeof(*this));
	}
	~LuaClosureEnvironmentImpl() override {
		luax_alloc_stats::record_object_deallocate(LuaAllocObjectType::ClosureEnvironment);
	}
	void invoke(const LuaValue* args, size_t n_args, LuaValueVector& out) {
		function(args, n_args, out);
	}
	F function;
};

// Virtual Base Class for all callable entities (Functions, Closures, C++ built-ins)
struct LuaCallable : public LuaRefCounted {
	LuaCallable() { luax_gc_register(this); }
	virtual ~LuaCallable() = default;
	virtual void trace(LuaClosureEnvironment::TraceVisitor, void*) const {}
	bool gc_is_container() const noexcept override { return true; }
	void* operator new(std::size_t size) {
		luax_gc_allocation_checkpoint(size);
		void* result = LuaObjectPool::allocate(size);
		luax_alloc_stats::record_object_allocate(LuaAllocObjectType::Callable, size);
		return result;
	}
	void operator delete(void* ptr, std::size_t size) noexcept {
		luax_alloc_stats::record_object_deallocate(LuaAllocObjectType::Callable);
		LuaObjectPool::deallocate(ptr, size);
	}
	
	// Core signature for variadic/multi-return calls
	virtual void call(const LuaValue* args, size_t n_args, LuaValueVector& out_result) = 0;
	virtual LuaTask start(LuaCallContext& context, const LuaValue* args, size_t n_args);

	// Optimization: Direct overloads for single-return calls
	virtual LuaValue call0(LuaValueVector& out);
	virtual LuaValue call1(LuaValueVector& out, const LuaValue& a1);
	virtual LuaValue call2(LuaValueVector& out, const LuaValue& a1, const LuaValue& a2);
	virtual LuaValue call3(LuaValueVector& out, const LuaValue& a1, const LuaValue& a2, const LuaValue& a3);
	virtual LuaValue call0();
	virtual LuaValue call1(const LuaValue& a1);
	virtual LuaValue call2(const LuaValue& a1, const LuaValue& a2);
	virtual LuaValue call3(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3);
	virtual void call0_discard();
	virtual void call1_discard(const LuaValue& a1);
	virtual void call2_discard(const LuaValue& a1, const LuaValue& a2);
	virtual void call3_discard(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3);
};

struct LuaRootedCallable : LuaCallable {
	explicit LuaRootedCallable(LuaClosureEnvironment* environment = nullptr)
		: environment_(environment) {
		if (environment_) environment_->retain();
	}
	~LuaRootedCallable() override {
		if (environment_) environment_->release();
	}
	void trace(LuaClosureEnvironment::TraceVisitor visitor, void* context) const override {
		if (environment_) environment_->trace(visitor, context);
	}
	void gc_trace(LuaGCVisitor visitor, void* context) const override {
		if (environment_) visitor(environment_, context);
	}
	void gc_clear() override {
		auto* environment = environment_;
		environment_ = nullptr;
		if (environment) environment->release();
	}

protected:
	LuaClosureEnvironment* closure_environment() const noexcept { return environment_; }

private:
	LuaClosureEnvironment* environment_{nullptr};
};

LuaTask lua_call_async(
	LuaCallContext& context, const LuaValue& callable,
	const LuaValue* args = nullptr, size_t n_args = 0);

// Generic template to wrap ANY lambda/callable without std::function overhead
template <typename F>
struct LuaLambdaCallable final : public LuaRootedCallable {
	F func;
	LuaLambdaCallable(F&& f, LuaClosureEnvironment* roots = nullptr)
		: LuaRootedCallable(roots), func(std::forward<F>(f)) {}

	void call(const LuaValue* args, size_t n_args, LuaValueVector& out_result) override {
		func(args, n_args, out_result);
	}
};

// Resumable callables copy their arguments into the coroutine frame before the
// first suspension. The synchronous entry point remains available as a strict
// compatibility adapter and rejects an attempted yield.
template <typename F>
struct LuaAsyncCallable final : public LuaRootedCallable {
	F func;
	explicit LuaAsyncCallable(F value, LuaClosureEnvironment* roots = nullptr)
		: LuaRootedCallable(roots), func(std::move(value)) {}

	LuaTask start(LuaCallContext& context, const LuaValue* args, size_t n_args) override {
		LuaSmallResults owned_args;
		if (n_args != 0) owned_args.assign(args, args + n_args);
		return func(context, std::move(owned_args));
	}

	void call(const LuaValue* args, size_t n_args, LuaValueVector& out) override {
		LuaCallContext context;
		auto task = start(context, args, n_args);
		task.run_synchronously();
		out = task.take_results();
	}
};

template <typename F>
inline LuaCallable* make_lua_async_callable(F&& f) {
	return new LuaAsyncCallable<std::decay_t<F>>(std::forward<F>(f));
}

template <typename F, typename Environment>
inline LuaCallable* make_lua_async_callable(
	F&& f, const LuaIntrusivePtr<Environment>& environment) {
	return new LuaAsyncCallable<std::decay_t<F>>(
		std::forward<F>(f), environment.get());
}

template <typename AsyncF, typename SyncF>
struct LuaGeneratedAsyncCallable : LuaRootedCallable {
	AsyncF async_func;
	SyncF sync_func;

	LuaGeneratedAsyncCallable(
		AsyncF async_value, SyncF sync_value, LuaClosureEnvironment* roots = nullptr)
		: LuaRootedCallable(roots),
		  async_func(std::move(async_value)), sync_func(std::move(sync_value)) {}

	LuaTask start(LuaCallContext& context, const LuaValue* args, size_t n_args) override {
		LuaSmallResults owned_args;
		if (n_args != 0) owned_args.assign(args, args + n_args);
		return async_func(context, std::move(owned_args));
	}
	void call(const LuaValue* args, size_t n_args, LuaValueVector& out) override {
		sync_func(args, n_args, out);
	}
};

template <size_t Arity, typename AsyncF, typename SyncF, typename SpecF>
struct LuaGeneratedAsyncSpecializedCallable;

template <typename AsyncF, typename SyncF, typename SpecF>
struct LuaGeneratedAsyncSpecializedCallable<0, AsyncF, SyncF, SpecF> final
	: LuaGeneratedAsyncCallable<AsyncF, SyncF> {
	using Base = LuaGeneratedAsyncCallable<AsyncF, SyncF>;
	SpecF spec;
	LuaGeneratedAsyncSpecializedCallable(AsyncF a, SyncF s, SpecF p, LuaClosureEnvironment* roots)
		: Base(std::move(a), std::move(s), roots), spec(std::move(p)) {}
	LuaValue call0(LuaValueVector&) override { return spec(); }
	LuaValue call0() override { return spec(); }
	void call0_discard() override { (void)spec(); }
};

template <typename AsyncF, typename SyncF, typename SpecF>
struct LuaGeneratedAsyncSpecializedCallable<1, AsyncF, SyncF, SpecF> final
	: LuaGeneratedAsyncCallable<AsyncF, SyncF> {
	using Base = LuaGeneratedAsyncCallable<AsyncF, SyncF>;
	SpecF spec;
	LuaGeneratedAsyncSpecializedCallable(AsyncF a, SyncF s, SpecF p, LuaClosureEnvironment* roots)
		: Base(std::move(a), std::move(s), roots), spec(std::move(p)) {}
	LuaValue call1(LuaValueVector&, const LuaValue& a1) override { return spec(a1); }
	LuaValue call1(const LuaValue& a1) override { return spec(a1); }
	void call1_discard(const LuaValue& a1) override { (void)spec(a1); }
};

template <typename AsyncF, typename SyncF, typename SpecF>
struct LuaGeneratedAsyncSpecializedCallable<2, AsyncF, SyncF, SpecF> final
	: LuaGeneratedAsyncCallable<AsyncF, SyncF> {
	using Base = LuaGeneratedAsyncCallable<AsyncF, SyncF>;
	SpecF spec;
	LuaGeneratedAsyncSpecializedCallable(AsyncF a, SyncF s, SpecF p, LuaClosureEnvironment* roots)
		: Base(std::move(a), std::move(s), roots), spec(std::move(p)) {}
	LuaValue call2(LuaValueVector&, const LuaValue& a1, const LuaValue& a2) override { return spec(a1, a2); }
	LuaValue call2(const LuaValue& a1, const LuaValue& a2) override { return spec(a1, a2); }
	void call2_discard(const LuaValue& a1, const LuaValue& a2) override { (void)spec(a1, a2); }
};

template <typename AsyncF, typename SyncF, typename SpecF>
struct LuaGeneratedAsyncSpecializedCallable<3, AsyncF, SyncF, SpecF> final
	: LuaGeneratedAsyncCallable<AsyncF, SyncF> {
	using Base = LuaGeneratedAsyncCallable<AsyncF, SyncF>;
	SpecF spec;
	LuaGeneratedAsyncSpecializedCallable(AsyncF a, SyncF s, SpecF p, LuaClosureEnvironment* roots)
		: Base(std::move(a), std::move(s), roots), spec(std::move(p)) {}
	LuaValue call3(LuaValueVector&, const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) override {
		return spec(a1, a2, a3);
	}
	LuaValue call3(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) override {
		return spec(a1, a2, a3);
	}
	void call3_discard(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) override {
		(void)spec(a1, a2, a3);
	}
};

template <typename AsyncF, typename SyncF>
inline LuaCallable* make_lua_generated_async_callable(AsyncF&& async_func, SyncF&& sync_func) {
	return new LuaGeneratedAsyncCallable<std::decay_t<AsyncF>, std::decay_t<SyncF>>(
		std::forward<AsyncF>(async_func), std::forward<SyncF>(sync_func));
}

template <size_t Arity, typename AsyncF, typename SyncF, typename SpecF>
inline LuaCallable* make_lua_generated_async_callable(
	AsyncF&& async_func, SyncF&& sync_func, SpecF&& spec_func) {
	return new LuaGeneratedAsyncSpecializedCallable<Arity,
		std::decay_t<AsyncF>, std::decay_t<SyncF>, std::decay_t<SpecF>>(
		std::forward<AsyncF>(async_func), std::forward<SyncF>(sync_func),
		std::forward<SpecF>(spec_func), nullptr);
}

template <typename AsyncF, typename SyncF, typename Environment>
inline LuaCallable* make_lua_generated_async_callable(
	AsyncF&& async_func, SyncF&& sync_func,
	const LuaIntrusivePtr<Environment>& environment) {
	return new LuaGeneratedAsyncCallable<std::decay_t<AsyncF>, std::decay_t<SyncF>>(
		std::forward<AsyncF>(async_func), std::forward<SyncF>(sync_func), environment.get());
}

template <size_t Arity, typename AsyncF, typename SyncF, typename SpecF, typename Environment>
inline LuaCallable* make_lua_generated_async_callable(
	AsyncF&& async_func, SyncF&& sync_func, SpecF&& spec_func,
	const LuaIntrusivePtr<Environment>& environment) {
	return new LuaGeneratedAsyncSpecializedCallable<Arity,
		std::decay_t<AsyncF>, std::decay_t<SyncF>, std::decay_t<SpecF>>(
		std::forward<AsyncF>(async_func), std::forward<SyncF>(sync_func),
		std::forward<SpecF>(spec_func), environment.get());
}

template <size_t Arity, typename Environment>
struct LuaEnvironmentCallable final : public LuaRootedCallable {
	explicit LuaEnvironmentCallable(LuaIntrusivePtr<Environment> value)
		: LuaRootedCallable(value.get()) {}
	void call(const LuaValue* args, size_t n, LuaValueVector& out) override {
		static_cast<Environment*>(closure_environment())->invoke(args, n, out);
	}

	LuaValue invoke_one(const LuaValue* args, size_t n) {
		LuaSmallResults out;
		static_cast<Environment*>(closure_environment())->invoke(args, n, out);
		return out.empty() ? LuaValue() : std::move(out[0]);
	}
	LuaValue call0() override { return invoke_one(nullptr, 0); }
	LuaValue call1(const LuaValue& a1) override {
		const LuaValue args[] = {a1}; return invoke_one(args, 1);
	}
	LuaValue call2(const LuaValue& a1, const LuaValue& a2) override {
		const LuaValue args[] = {a1, a2}; return invoke_one(args, 2);
	}
	LuaValue call3(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) override {
		const LuaValue args[] = {a1, a2, a3}; return invoke_one(args, 3);
	}
	void call0_discard() override { (void)invoke_one(nullptr, 0); }
	void call1_discard(const LuaValue& a1) override { (void)call1(a1); }
	void call2_discard(const LuaValue& a1, const LuaValue& a2) override { (void)call2(a1, a2); }
	void call3_discard(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) override {
		(void)call3(a1, a2, a3);
	}
};

template <typename F>
inline LuaCallable* make_lua_callable(F&& f) {
	using Environment = LuaClosureEnvironmentImpl<F>;
	auto environment = make_lua_intrusive<Environment>(std::forward<F>(f));
	return new LuaEnvironmentCallable<static_cast<size_t>(-1), Environment>(std::move(environment));
}

template <typename F, typename Environment>
inline LuaCallable* make_lua_callable(
	F&& f, const LuaIntrusivePtr<Environment>& environment) {
	return new LuaLambdaCallable<std::decay_t<F>>(
		std::forward<F>(f), environment.get());
}

// Specialized templates for functions with known arity to provide direct overrides
template <size_t Arity, typename FVar, typename... FExt>
struct LuaSpecializedCallable;

template <typename FVar, typename F0>
struct LuaSpecializedCallable<0, FVar, F0> final : public LuaRootedCallable {
	FVar f_var; F0 f0;
	LuaSpecializedCallable(FVar&& v, F0&& s, LuaClosureEnvironment* roots = nullptr)
		: LuaRootedCallable(roots), f_var(std::forward<FVar>(v)), f0(std::forward<F0>(s)) {}
	void call(const LuaValue* args, size_t n, LuaValueVector& out) override { f_var(args, n, out); }
	LuaValue call0(LuaValueVector& /*out*/) override { return f0(); }
	LuaValue call0() override { return f0(); }
	void call0_discard() override { (void)f0(); }
};

template <typename FVar, typename F1>
struct LuaSpecializedCallable<1, FVar, F1> final : public LuaRootedCallable {
	FVar f_var; F1 f1;
	LuaSpecializedCallable(FVar&& v, F1&& s, LuaClosureEnvironment* roots = nullptr)
		: LuaRootedCallable(roots), f_var(std::forward<FVar>(v)), f1(std::forward<F1>(s)) {}
	void call(const LuaValue* args, size_t n, LuaValueVector& out) override { f_var(args, n, out); }
	LuaValue call1(LuaValueVector& /*out*/, const LuaValue& a1) override { return f1(a1); }
	LuaValue call1(const LuaValue& a1) override { return f1(a1); }
	void call1_discard(const LuaValue& a1) override { (void)f1(a1); }
};

template <typename FVar, typename F2>
struct LuaSpecializedCallable<2, FVar, F2> final : public LuaRootedCallable {
	FVar f_var; F2 f2;
	LuaSpecializedCallable(FVar&& v, F2&& s, LuaClosureEnvironment* roots = nullptr)
		: LuaRootedCallable(roots), f_var(std::forward<FVar>(v)), f2(std::forward<F2>(s)) {}
	void call(const LuaValue* args, size_t n, LuaValueVector& out) override { f_var(args, n, out); }
	LuaValue call2(LuaValueVector& /*out*/, const LuaValue& a1, const LuaValue& a2) override { return f2(a1, a2); }
	LuaValue call2(const LuaValue& a1, const LuaValue& a2) override { return f2(a1, a2); }
	void call2_discard(const LuaValue& a1, const LuaValue& a2) override { (void)f2(a1, a2); }
};

template <typename FVar, typename F3>
struct LuaSpecializedCallable<3, FVar, F3> final : public LuaRootedCallable {
	FVar f_var; F3 f3;
	LuaSpecializedCallable(FVar&& v, F3&& s, LuaClosureEnvironment* roots = nullptr)
		: LuaRootedCallable(roots), f_var(std::forward<FVar>(v)), f3(std::forward<F3>(s)) {}
	void call(const LuaValue* args, size_t n, LuaValueVector& out) override { f_var(args, n, out); }
	LuaValue call3(LuaValueVector& /*out*/, const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) override { return f3(a1, a2, a3); }
	LuaValue call3(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) override { return f3(a1, a2, a3); }
	void call3_discard(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) override { (void)f3(a1, a2, a3); }
};

template <size_t Arity, typename FVar, typename FSpec>
inline LuaCallable* make_specialized_callable(FVar&& v, FSpec&& s) {
    return new LuaSpecializedCallable<Arity, FVar, FSpec>(std::forward<FVar>(v), std::forward<FSpec>(s));
}

template <size_t Arity, typename FVar, typename FSpec, typename Environment>
inline LuaCallable* make_specialized_callable(
	FVar&& v, FSpec&& s, const LuaIntrusivePtr<Environment>& environment) {
	return new LuaSpecializedCallable<Arity, FVar, FSpec>(
		std::forward<FVar>(v), std::forward<FSpec>(s), environment.get());
}

template <size_t Arity, typename FVar>
inline LuaCallable* make_specialized_callable(FVar&& v) {
	using Environment = LuaClosureEnvironmentImpl<FVar>;
	auto environment = make_lua_intrusive<Environment>(std::forward<FVar>(v));
	return new LuaEnvironmentCallable<Arity, Environment>(std::move(environment));
}

// Small table literals can place their array slots immediately after the table
// header. On growth the array moves to the same pool used by other table arrays.
class LuaTableArray {
public:
	LuaTableArray() = default;
	LuaTableArray(const LuaTableArray&) = delete;
	LuaTableArray& operator=(const LuaTableArray&) = delete;
	~LuaTableArray();

	[[nodiscard]] size_t size() const noexcept { return size_; }
	[[nodiscard]] bool empty() const noexcept { return size_ == 0; }
	LuaValue* begin() noexcept { return data_; }
	LuaValue* end() noexcept { return data_ + size_; }
	const LuaValue* begin() const noexcept { return data_; }
	const LuaValue* end() const noexcept { return data_ + size_; }
	LuaValue& operator[](size_t index) noexcept { return data_[index]; }
	const LuaValue& operator[](size_t index) const noexcept { return data_[index]; }
	LuaValue& back() noexcept { return data_[size_ - 1]; }

	void reserve(size_t count);
	void resize(size_t count);
	void push_back(LuaValue value);
	void pop_back() noexcept { std::destroy_at(data_ + --size_); }
	void insert(size_t index, LuaValue value);
	void erase(size_t index);
	void clear() noexcept;

private:
	friend class LuaObject;
	static constexpr uint32_t INLINE_STORAGE = uint32_t{1} << 31;
	LuaValue* data_{nullptr};
	uint32_t size_{0};
	uint32_t capacity_{0};

	LuaTableArray(LuaValue* storage, uint32_t capacity) noexcept
		: data_(storage), capacity_(capacity ? capacity | INLINE_STORAGE : 0) {}
	[[nodiscard]] size_t capacity() const noexcept { return capacity_ & ~INLINE_STORAGE; }
	void release_storage() noexcept;
	void grow(size_t count);
	void initialize(std::initializer_list<LuaValue> values);
};

inline LuaSmallResults& LuaSmallResults::operator=(const LuaTableArray& values) {
	assign(values.begin(), values.end());
	return *this;
}

// LuaObject Definition
class LuaObject : public LuaRefCounted {
public:
	LuaObject();
    void* operator new(std::size_t size) {
		luax_gc_allocation_checkpoint(size);
		void* result = LuaObjectPool::allocate(size);
		luax_alloc_stats::record_object_allocate(LuaAllocObjectType::Table, size);
		return result;
    }
    void operator delete(void* ptr, std::size_t size) noexcept {
		luax_alloc_stats::record_object_deallocate(LuaAllocObjectType::Table);
        LuaObjectPool::deallocate(ptr, size);
    }

	enum class Metamethod : unsigned char {
		Index, NewIndex, Call, Len, Add, Sub, Mul, Div, IDiv, Mod, Pow,
		Unm, Eq, Lt, Le, Concat, Count
	};
	struct MetamethodCacheEntry {
		uint64_t layout_version{0};
		std::array<const LuaValue*, static_cast<size_t>(Metamethod::Count)> slots{};
	};
	struct MetamethodRef { const LuaValue* index; const LuaValue* newindex; };
	
	virtual ~LuaObject();
	virtual bool is_userdata() const noexcept { return false; }
	bool gc_is_container() const noexcept override { return true; }
	void gc_trace(LuaGCVisitor visitor, void* context) const override;
	void gc_clear() override;
	
	// Hybrid storage: one inline property, a small vector, or a hash map.
	struct PropPair {
		LuaValue first;
		LuaValue second;
	};
	using PropMap = LuaFlatMap;
	class SmallProperties {
		// The short list never exceeds SMALL_TABLE_THRESHOLD. Keep its
		// counters next to the pointer so it fits in the space of one pair.
		struct List {
			PropPair* data;
			uint8_t size{0};
			uint8_t capacity;

			explicit List(uint8_t count)
				: data(PoolAllocator<PropPair>{}.allocate(count)), capacity(count) {}
			List(const List&) = delete;
			List& operator=(const List&) = delete;
			List(List&& other) noexcept
				: data(std::exchange(other.data, nullptr)), size(other.size), capacity(other.capacity) {}
			~List() {
				if (!data) return;
				std::destroy_n(data, size);
				PoolAllocator<PropPair>{}.deallocate(data, capacity);
			}
		};
		using Map = std::unique_ptr<PropMap>;
		std::variant<std::monostate, PropPair, List, Map> storage_;

	public:
		PropMap* map() noexcept {
			auto* ptr = std::get_if<Map>(&storage_);
			return ptr ? ptr->get() : nullptr;
		}
		const PropMap* map() const noexcept {
			auto* ptr = std::get_if<Map>(&storage_);
			return ptr ? ptr->get() : nullptr;
		}
		PropMap& promote() {
			if (auto* existing = map()) return *existing;
			auto next = std::make_unique<PropMap>();
			for (const auto& pair : *this) (*next)[pair.first] = pair.second;
			return *storage_.emplace<Map>(std::move(next));
		}
		std::size_t size() const noexcept {
			if (auto* many = std::get_if<List>(&storage_)) return many->size;
			return std::holds_alternative<PropPair>(storage_) ? 1 : 0;
		}
		PropPair* data() noexcept {
			if (auto* many = std::get_if<List>(&storage_)) return many->data;
			return std::get_if<PropPair>(&storage_);
		}
		const PropPair* data() const noexcept {
			if (auto* many = std::get_if<List>(&storage_)) return many->data;
			return std::get_if<PropPair>(&storage_);
		}
		PropPair* begin() noexcept { return data(); }
		const PropPair* begin() const noexcept { return data(); }
		PropPair* end() noexcept { return data() + size(); }
		const PropPair* end() const noexcept { return data() + size(); }
		PropPair& operator[](std::size_t index) noexcept { return data()[index]; }
		const PropPair& operator[](std::size_t index) const noexcept { return data()[index]; }

		void reserve(std::size_t count) {
			if (count <= 1) return;
			if (auto* many = std::get_if<List>(&storage_); many && count <= many->capacity) return;
			if (count > SMALL_TABLE_THRESHOLD) throw std::length_error("too many small properties");
			List next(static_cast<uint8_t>(count));
			if (size()) std::uninitialized_move_n(data(), size(), next.data);
			next.size = static_cast<uint8_t>(size());
			storage_.emplace<List>(std::move(next));
		}
		void push_back(PropPair value) {
			if (std::holds_alternative<std::monostate>(storage_)) {
				storage_.emplace<PropPair>(std::move(value));
				return;
			}
			if (std::holds_alternative<PropPair>(storage_)) reserve(2);
			auto* list = &std::get<List>(storage_);
			if (list->size == list->capacity) {
				if (list->size == SMALL_TABLE_THRESHOLD) throw std::length_error("too many small properties");
				reserve(std::min<size_t>(2 * list->capacity, SMALL_TABLE_THRESHOLD));
				list = &std::get<List>(storage_);
			}
			std::construct_at(list->data + list->size, std::move(value));
			++list->size;
		}
		void erase(PropPair* position) {
			if (auto* many = std::get_if<List>(&storage_)) {
				std::move(position + 1, end(), position);
				std::destroy_at(many->data + --many->size);
			} else clear();
		}
		void clear() noexcept { storage_.emplace<std::monostate>(); }
	};
	SmallProperties small_props;
	LuaTableArray array_part;
	LuaObject* metatable = nullptr;
	// Zero means no slot cache holds this layout. Value overwrites preserve
	// cached slots, while structural changes invalidate them.
	uint64_t layout_version{0};
	
	static constexpr size_t SMALL_TABLE_THRESHOLD = 8;

	static LuaValue intern_key(const LuaValue& v) {
		const auto raw = v.raw_data();
		if ((raw & TAG_MASK) != TAG_STRING || (raw & 1ULL)) return v;
		auto* text = reinterpret_cast<LuaString*>(raw & PAYLOAD_MASK);
		if (!text->interned_key) text->interned_key = LuaValue(std::string_view(text->str)).raw_data();
		return LuaValue::from_raw(text->interned_key);
	}

	static LuaObject* create();
	static LuaObject* create_array(size_t capacity);
	static LuaObject* create(
		std::initializer_list<PropPair> props,
		std::initializer_list<LuaValue> arr = {},
		LuaObject* mt = nullptr
	);

	LuaValue get(std::string_view key);
	LuaValue get(const std::string& key) { return get(std::string_view(key)); }
	LuaValue get(const char* key) { return get(std::string_view(key)); }
	LuaValue get(const LuaValue& key) { return get_item(key); }

	void set(std::string_view key, const LuaValue& value);
	void set(const std::string& key, const LuaValue& value) { set(std::string_view(key), value); }
	void set(const char* key, const LuaValue& value) { set(std::string_view(key), value); }
	void set(const char* key, LuaCFunction value) { set(std::string_view(key), LuaValue(value)); }
	void set(const LuaValue& key, const LuaValue& value) { set_item(key, value); }
	inline LuaValue get_item(const LuaValue& key);
	inline LuaValue get_item(std::string_view key);
	inline LuaValue get_item(long long key);
	inline LuaValue get_item(const std::string& key) { return get_item(std::string_view(key)); }
	inline LuaValue get_item(const char* key) { return get_item(std::string_view(key)); }

	void set_item(const LuaValue& key, const LuaValue& value);
	void set_item(std::string_view key, const LuaValue& value);
	void set_item(long long key, const LuaValue& value);
	void set_item(const std::string& key, const LuaValue& value) { set_item(std::string_view(key), value); }
	void set_item(const char* key, const LuaValue& value) { set_item(std::string_view(key), value); }
	void set_item(const LuaValue& key, const LuaValueVector& value);

	// General high-performance helpers (Phase 2)
	void table_insert(const LuaValue& value);
	void table_insert(long long pos, const LuaValue& value);

	// Only a table used as a metatable needs a cache. Slots borrow that
	// table's own properties and add no ownership edges to the GC graph.
	std::unique_ptr<MetamethodCacheEntry> metamethod_cache;
	
	// Inside class LuaObject:
	inline MetamethodRef get_cached_metamethods() {
		return { &get_metamethod(Metamethod::Index), &get_metamethod(Metamethod::NewIndex) };
	}
	// Borrow until the next mutation. Own a copy across calls into Lua.
	const LuaValue& get_metamethod(Metamethod method);
	void invalidate_metamethods();
	[[nodiscard]] bool has_metamethod_sidecar() const noexcept {
		return metatable && metatable->metamethod_cache;
	}
	// Inherited field caches depend on the value of __index itself.
	// Ordinary tables keep their layout version on a value overwrite.
	void note_value_mutation() { if (metamethod_cache) layout_version = 0; }
	void note_structural_mutation();
	uint64_t cache_layout_version() noexcept;

	// Internal property accessors
	LuaValue* find_prop(const LuaValue& key);
	LuaValue* find_prop(std::string_view key);
	LuaValue* find_prop(const char* key) { return find_prop(std::string_view(key)); }

	LuaValue get_prop(const LuaValue& key);
	LuaValue get_prop(std::string_view key);
	LuaValue get_prop(const char* key) { return get_prop(std::string_view(key)); }

	void set_prop(const LuaValue& key, const LuaValue& value);
	void set_prop(std::string_view key, const LuaValue& value);
	void set_prop(const char* key, const LuaValue& value) { set_prop(std::string_view(key), value); }

	void set_metatable(LuaObject* mt);

	static std::string_view intern(std::string_view sv);
	static const LuaValue& get_single_char(unsigned char c);
private:
	struct InlineArray { uint32_t capacity; };
	LuaObject(InlineArray array);
	void* operator new(size_t size, InlineArray array) {
		return LuaObject::operator new(size + array.capacity * sizeof(LuaValue));
	}
	void operator delete(void* ptr, InlineArray) noexcept { LuaObject::operator delete(ptr, 0); }

	// Internal version that tracks depth to prevent Segfaults
	LuaValue get_item_internal(const LuaValue& key, int depth);
};

class LuaUserdata : public LuaObject {
public:
	enum class Kind : unsigned char { Full, Light, Thread };
	explicit LuaUserdata(std::size_t size = 0, std::size_t user_value_count = 1)
		: bytes(size), user_values(user_value_count) {}
	~LuaUserdata() override = default;

	void* operator new(std::size_t size) {
		luax_gc_allocation_checkpoint(size);
		void* result = LuaObjectPool::allocate(size);
		luax_alloc_stats::record_object_allocate(LuaAllocObjectType::Userdata, size);
		return result;
	}
	void operator delete(void* pointer, std::size_t size) noexcept {
		luax_alloc_stats::record_object_deallocate(LuaAllocObjectType::Userdata);
		LuaObjectPool::deallocate(pointer, size);
	}

	bool is_userdata() const noexcept override { return kind != Kind::Thread; }
	void* data() noexcept {
		return kind == Kind::Full ? static_cast<void*>(bytes.data()) : external_pointer;
	}
	const void* data() const noexcept {
		return kind == Kind::Full ? static_cast<const void*>(bytes.data()) : external_pointer;
	}
	std::size_t size() const noexcept { return bytes.size(); }
	void gc_trace(LuaGCVisitor visitor, void* context) const override {
		LuaObject::gc_trace(visitor, context);
		for (const auto& value : user_values) {
			luax_gc_visit_value(value, visitor, context);
		}
	}
	void gc_clear() override {
		user_values.clear();
		LuaObject::gc_clear();
	}

	Kind kind{Kind::Full};
	void* external_pointer{nullptr};
	std::vector<std::byte, PoolAllocator<std::byte>> bytes;
	std::vector<LuaValue, PoolAllocator<LuaValue>> user_values;
};

// Monomorphic cache used by generated literal member-access sites. The slow
// path retains Lua metatable semantics. Own slots, one-hop inherited slots and
// function-backed __index lookups are guarded by table and metatable versions.
inline LuaObject* get_object(const LuaValue& value);
LuaValue lua_get_member(const LuaValue& base, const LuaValue& key);
LuaTask lua_get_member_async(
	LuaCallContext& context, LuaValue base, LuaValue key, int depth = 0);
LuaTask lua_set_member_async(
	LuaCallContext& context, LuaValue base, LuaValue key, LuaValue value, int depth = 0);
enum class LuaAsyncBinaryOp : unsigned char {
	Add, Sub, Mul, Div, IDiv, Mod, Pow, Concat,
	Eq, Ne, Lt, Gt, Le, Ge,
};
enum class LuaAsyncUnaryOp : unsigned char { Neg, Len };
LuaTask lua_binary_operation_async(
	LuaCallContext& context, LuaAsyncBinaryOp operation, LuaValue left, LuaValue right);
LuaTask lua_unary_operation_async(
	LuaCallContext& context, LuaAsyncUnaryOp operation, LuaValue value);

struct LuaMemberCache {
	LuaValue key;
	LuaObject* object{nullptr};
	LuaValue* value{nullptr};
	uint64_t object_version{0};
	LuaObject* value_owner{nullptr};
	// Inherited slots need the owner's version. Own slots can reuse this
	// word for a checked field offset when the next receiver is different.
	uint64_t owner_version_or_offset{0};
	LuaObject* metatable{nullptr};
	uint64_t metatable_version{0};

	explicit LuaMemberCache(std::string_view name) : key(name) {}
	const LuaValue* own_slot_slow(LuaObject* base);
	LUAX_FORCE_INLINE const LuaValue* own_slot(LuaObject* base) {
		if (base && base == object && value_owner == base && value &&
			base->layout_version == object_version && !value->is_nil()) [[likely]]
			return value;
		return own_slot_slow(base);
	}
	LUAX_FORCE_INLINE const LuaValue* own_slot(const LuaValue& base) {
		const auto raw = base.raw_data();
		if ((raw & TAG_MASK) == TAG_OBJECT) [[likely]]
			return own_slot(reinterpret_cast<LuaObject*>(raw & PAYLOAD_MASK));
		return nullptr;
	}
	LuaValue get_slow(LuaObject* base);
	LuaValue get_non_table(const LuaValue& base);
	LUAX_FORCE_INLINE LuaValue get(const LuaValue& base) {
		const auto raw = base.raw_data();
		if ((raw & TAG_MASK) == TAG_OBJECT) [[likely]]
			return get(reinterpret_cast<LuaObject*>(raw & PAYLOAD_MASK));
		return get_non_table(base);
	}
	template<LuaObject::Metamethod Op, class Base>
	LUAX_FORCE_INLINE void update_integer(const Base& receiver, long long operand);
	void set_slow(LuaObject* base, const LuaValue& new_value);
	LUAX_FORCE_INLINE void set(LuaObject* base, const LuaValue& new_value) {
		if (base && base == object && value && value_owner == base && !new_value.is_nil() &&
			base->layout_version == object_version) [[likely]] {
			*value = new_value;
			base->note_value_mutation();
			return;
		}
		set_slow(base, new_value);
	}
	LUAX_FORCE_INLINE void set(const LuaValue& base, const LuaValue& new_value) {
		set(get_object(base), new_value);
	}
	LUAX_FORCE_INLINE LuaValue get(LuaObject* base) {
		if (base && base == object && value &&
			base->layout_version == object_version &&
			(value_owner == base ||
				(value_owner && base->metatable == metatable &&
				 metatable->layout_version == metatable_version &&
				 value_owner->layout_version == owner_version_or_offset))) [[likely]] {
			return *value;
		}
		return get_slow(base);
	}

private:
	void update_integer_slow(const LuaValue& receiver, long long operand, LuaObject::Metamethod op);
	// Across different instances only the offset is reusable. Validate the
	// interned key on the new table before using the slot.
	LuaValue* find_own(LuaObject* base);
	const LuaValue* cache_own_slot(LuaObject* base, LuaValue* slot);
};

// Monomorphic cache for generated t[k] sites. It caches only an existing own
// slot, so all metatable and missing-key cases retain the generic slow path.
struct LuaAccessCache {
	LuaValue key;
	LuaObject* object{nullptr};
	LuaValue* value{nullptr};
	uint64_t object_version{0};
	bool initialized{false};

	LuaValue get_slow(LuaObject* base, const LuaValue& lookup_key);
	template<class Base>
	LUAX_FORCE_INLINE LuaValue get_integer(const Base& base, long long index) {
		if (const auto* slot = present_integer(base, index)) [[likely]] return *slot;
		return integer_miss(base, index);
	}
	// Check a previously observed field offset against the current row's
	// key. An inherited field or a different layout needs an owning read.
	template<class Base>
	LUAX_FORCE_INLINE LuaValue get_row_field(const Base& base, long long row, LuaMemberCache& field) {
		if (const auto* item = present_integer(base, row)) {
			if ((item->raw_data() & TAG_MASK) == TAG_OBJECT) {
				auto& fields = reinterpret_cast<LuaObject*>(item->raw_data() & PAYLOAD_MASK)->small_props;
				const auto offset = field.owner_version_or_offset;
				if (offset < fields.size() && fields[offset].first.raw_data() == field.key.raw_data() &&
					!fields[offset].second.is_nil()) return fields[offset].second;
			}
			return field.get(LuaValue(*item));
		}
		return field.get(integer_miss(base, row));
	}
	template<class Base>
	LUAX_FORCE_INLINE LuaValue get_nested_integer(const Base& base, long long row,
			LuaAccessCache& inner, long long column) {
		if (const auto* item = present_integer(base, row)) [[likely]] {
			if (const auto* slot = present_integer(*item, column)) [[likely]] return *slot;
			// The inner __index can delete the row while it runs.
			return inner.integer_miss(LuaValue(*item), column);
		}
		return inner.get_integer(integer_miss(base, row), column);
	}
	// Look up a boxed row key once and borrow the row for a plain array
	// read. Keep it alive before an inner miss can invoke a metamethod.
	LUAX_FORCE_INLINE LuaValue get_nested_key(LuaObject* base, const LuaValue& row,
			LuaAccessCache& inner, long long column) {
		if (row.index() == INDEX_INTEGER) return get_nested_integer(base, row.get<long long>(), inner, column);
		if (!base || row.index() != INDEX_STRING) return inner.get_integer(get(base, row), column);
		const auto* item = base->find_prop(row);
		if (item && !item->is_nil()) {
			if (const auto* slot = present_integer(*item, column)) return *slot;
			return inner.integer_miss(LuaValue(*item), column);
		}
		return inner.get_integer(base->get_item(row), column);
	}
	LUAX_FORCE_INLINE LuaValue get_nested_key(const LuaValue& base, const LuaValue& row,
			LuaAccessCache& inner, long long column) {
		if ((base.raw_data() & TAG_MASK) == TAG_OBJECT) [[likely]]
			return get_nested_key(base.get<LuaObject*>(), row, inner, column);
		return inner.get_integer(lua_get_member(base, row), column);
	}
	template<class Base>
	LUAX_FORCE_INLINE bool truthy_integer(const Base& base, long long index);
	template<class Base>
	LUAX_FORCE_INLINE bool equals_integer_string(const Base& base, long long index, const LuaValue& literal);
	LUAX_FORCE_INLINE LuaValue get(LuaObject* base, const LuaValue& lookup_key) {
		if (matches(base) && key_matches(lookup_key)) [[likely]]
			return *value;
		if (const auto* slot = array_slot(base, lookup_key); slot && !slot->is_nil())
			return *slot;
		return get_slow(base, lookup_key);
	}
	LUAX_FORCE_INLINE LuaValue get(const LuaValue& base, const LuaValue& lookup_key) {
		const auto raw = base.raw_data();
		if ((raw & TAG_MASK) == TAG_OBJECT) [[likely]]
			return get(reinterpret_cast<LuaObject*>(raw & PAYLOAD_MASK), lookup_key);
		return lua_get_member(base, lookup_key);
	}
	void set_slow(LuaObject* base, const LuaValue& lookup_key, const LuaValue& new_value);
	void set(LuaObject* base, const LuaValue& lookup_key, const LuaValue& new_value) {
		if (!new_value.is_nil() && matches(base) && key_matches(lookup_key)) [[likely]] {
			*value = new_value;
			base->note_value_mutation();
			return;
		}
		if (auto* slot = array_slot(base, lookup_key); slot && !slot->is_nil() && !new_value.is_nil()) {
			*slot = new_value;
			base->note_value_mutation();
			return;
		}
		set_slow(base, lookup_key, new_value);
	}
	LUAX_FORCE_INLINE void set(const LuaValue& base, const LuaValue& lookup_key, const LuaValue& new_value) {
		set(get_object(base), lookup_key, new_value);
	}

private:
	template<class Base>
#if defined(__GNUC__) || defined(__clang__)
	[[gnu::noinline]]
#endif
	bool truthy_integer_miss(const Base& base, long long index);

	LuaValue integer_miss(LuaObject* base, long long index);
	LuaValue integer_miss(const LuaValue& base, long long index);

	// Borrow only until the next operation that can call Lua.
	static const LuaValue* present_integer(LuaObject* base, long long index) {
		const auto offset = static_cast<uint64_t>(index) - 1;
		if (base && offset < base->array_part.size()) {
			const auto& slot = base->array_part[offset];
			if (!slot.is_nil()) return &slot;
		}
		return nullptr;
	}
	static const LuaValue* present_integer(const LuaValue& base, long long index) {
		const auto raw = base.raw_data();
		if ((raw & TAG_MASK) != TAG_OBJECT) return nullptr;
		return present_integer(reinterpret_cast<LuaObject*>(raw & PAYLOAD_MASK), index);
	}

	// The slow paths publish initialized only after finding a non-null own
	// slot on a non-null table. Check its version before touching the slot.
	LUAX_FORCE_INLINE bool matches(LuaObject* base) const {
		return initialized && base == object && base->layout_version == object_version;
	}

	LUAX_FORCE_INLINE bool key_matches(const LuaValue& lookup_key) const {
		// A cached table key cannot be NaN. Distinct representations can
		// still compare equal (owned strings, integral floats, signed zero).
		return key.raw_data() == lookup_key.raw_data() || LuaValueEq{}(key, lookup_key);
	}

	static LuaValue* array_slot(LuaObject* base, const LuaValue& lookup_key) {
		if (!base || (lookup_key.raw_data() & TAG_MASK) != TAG_INTEGER) return nullptr;
		const auto index = lookup_key.get<long long>();
		if (index < 1 || static_cast<std::size_t>(index) > base->array_part.size()) return nullptr;
		// Resolve array addresses afresh because table library operations can move them.
		return &base->array_part[static_cast<std::size_t>(index - 1)];
	}
};

extern LuaObject* _G;

// Global helper functions
void print_value(const LuaValue& value);
void luax_cleanup();

// Lua uses an integer control variable when the initial value and step
// are integers. Round a floating limit toward the last reachable integer.
// Check the range before converting, since double(LLONG_MAX) is 2^63.
inline std::optional<long long> lua_integer_for_limit(double limit, long long step) {
	if (step == 0) throw std::runtime_error("'for' step is zero");
	if (step > 0) {
		if (!(limit >= -0x1p63)) return std::nullopt;
		if (limit >= 0x1p63) return LLONG_MAX;
		return static_cast<long long>(std::floor(limit));
	}
	if (!(limit < 0x1p63)) return std::nullopt;
	if (limit <= -0x1p63) return LLONG_MIN;
	return static_cast<long long>(std::ceil(limit));
}

template <typename T, typename U>
inline long long lua_floor_div(T a, U b) {
	if (b == 0) [[unlikely]] return 0;
	double res = std::floor(static_cast<double>(a) / static_cast<double>(b));
	return static_cast<long long>(res);
}

LUAX_FORCE_INLINE long long lua_floor_div(long long a, long long b) {
	if (b == 0) [[unlikely]] return 0;
	if (a == LLONG_MIN && b == -1) return LLONG_MIN;
	long long quotient = a / b;
	long long remainder = a % b;
	if (remainder != 0 && ((remainder < 0) != (b < 0))) --quotient;
	return quotient;
}

LUAX_FORCE_INLINE long long lua_int_add(long long a, long long b) {
	return static_cast<long long>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
}
LUAX_FORCE_INLINE long long lua_int_sub(long long a, long long b) {
	return static_cast<long long>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b));
}
LUAX_FORCE_INLINE long long lua_int_mul(long long a, long long b) {
	return static_cast<long long>(static_cast<uint64_t>(a) * static_cast<uint64_t>(b));
}
LUAX_FORCE_INLINE long long lua_int_neg(long long a) {
	return static_cast<long long>(uint64_t{0} - static_cast<uint64_t>(a));
}
inline long long lua_int_shl(long long a, long long b);
inline long long lua_int_shr(long long a, long long b);

template <typename T, typename U>
inline long long lua_mod(T a, U b) {
	if (b == 0) [[unlikely]] return 0;
	long long res = static_cast<long long>(a) % static_cast<long long>(b);
	if ((res ^ static_cast<long long>(b)) < 0 && res != 0) res += static_cast<long long>(b);
	return res;
}

LUAX_FORCE_INLINE long long lua_mod(long long a, long long b) {
	if (b == 0) [[unlikely]] return 0;
	if (a == LLONG_MIN && b == -1) return 0;
	long long remainder = a % b;
	if (remainder != 0 && ((remainder < 0) != (b < 0))) remainder += b;
	return remainder;
}

inline double lua_mod(double a, double b) {
	if (b == 0) [[unlikely]] return 0;
	double res = std::fmod(a, b);
	if (res != 0 && ((res < 0) != (b < 0))) res += b;
	return res;
}

inline double get_double(const LuaValue& value) {
	size_t idx = value.index();
	if (idx == INDEX_DOUBLE || idx == INDEX_INTEGER) return value.get<double>();
	if (idx == INDEX_STRING) {
		std::string_view sv = value.get<std::string_view>();
		if (!sv.empty()) {
			std::string s(sv);
			char* end;
			double result = std::strtod(s.c_str(), &end);
			if (end != s.c_str()) return result;
		}
	}
	throw std::runtime_error("Type error: expected number.");
}

inline long long get_integer(const LuaValue& value) {
	uint64_t raw = value.raw_data();
	if ((raw & TAG_MASK) == TAG_INTEGER) [[likely]] {
		return static_cast<long long>(raw & PAYLOAD_MASK);
	}
	size_t idx = value.index();
	if (idx == INDEX_INTEGER) return value.get<long long>();
	if (idx == INDEX_DOUBLE) return static_cast<long long>(value.get<double>());
	if (idx == INDEX_STRING) {
		std::string_view sv = value.get<std::string_view>();
		if (!sv.empty()) {
			std::string s(sv);
			char* end;
			long long result = std::strtoll(s.c_str(), &end, 10);
			if (end != s.c_str()) return result;
		}
	}
	throw std::runtime_error("Type error: expected number.");
}

inline std::string_view get_string_view(const LuaValue& value) {
	if (value.index() == INDEX_STRING) return value.get<std::string_view>();
	throw std::runtime_error("Type error: expected string.");
}

inline long long get_long_long(const LuaValue& value) {
	size_t idx = value.index();
	if (idx == INDEX_INTEGER || idx == INDEX_DOUBLE) return value.get<long long>();
	if (idx == INDEX_STRING) {
		try {
			return std::stoll(std::string(value.get<std::string_view>()));
		} catch (...) {}
	}
	throw std::runtime_error("Type error: expected integer.");
}

inline LuaObject* get_object(const LuaValue& value) {
	if ((value.raw_data() & TAG_MASK) == TAG_OBJECT) [[likely]] return value.get<LuaObject*>();
	throw std::runtime_error("Type error: expected table or userdata.");
}

inline LuaObject* get_object(LuaObject* obj) {
	return obj;
}

// Forward declarations for inline helpers
std::string get_lua_type_name(const LuaValue& val);

// Forward declaration — full definition below after is_lua_truthy
inline void call_lua_value(const LuaValue& callable, const LuaValue* args, size_t n_args, LuaValueVector& out_result);

// A lightweight shim to make a C function look like a LuaCallable
struct LuaCFunctionShim : public LuaCallable {
	LuaCFunctionPtr ptr;
	void call(const LuaValue* args, size_t n_args, LuaValueVector& out_result) override {
		((LuaCFunctionTyped)ptr)(args, n_args, out_result);
	}
};

inline LuaCallable* get_callable(const LuaValue& value) {
	const size_t idx = value.index();

	if (idx == INDEX_FUNCTION) [[likely]] return value.get<LuaCallable*>();

	if (idx == INDEX_CFUNCTION) [[likely]] {
		thread_local LuaCFunctionShim shim;
		shim.ptr = value.get<LuaCFunction>().ptr;
		return &shim;
	}

	if (idx == INDEX_OBJECT) [[unlikely]] {
		auto* obj = value.get<LuaObject*>();
		if (obj) {
			const LuaValue& call_handler = obj->get_metamethod(LuaObject::Metamethod::Call);
			if (call_handler.index() == INDEX_FUNCTION || call_handler.index() == INDEX_CFUNCTION) {
				return get_callable(call_handler);
			}
		}
	}

	[[unlikely]]
	throw std::runtime_error("attempt to call a " + get_lua_type_name(value) + " value");
}

inline LuaValue lua_call0(const LuaValue& callable, LuaValueVector& out) {
    if (callable.index() == INDEX_CFUNCTION) {
        auto cfunc = callable.get<LuaCFunction>();
        out.clear();
        ((LuaCFunctionTyped)cfunc.ptr)(nullptr, 0, out);
        return out.empty() ? LuaValue() : std::move(out[0]);
    }
    if (callable.index() == INDEX_FUNCTION) {
        return callable.get<LuaCallable*>()->call0(out);
    }
    call_lua_value(callable, nullptr, 0, out);
    return out.empty() ? LuaValue() : std::move(out[0]);
}

inline LuaValue lua_call1(const LuaValue& callable, LuaValueVector& out, const LuaValue& a1) {
	if (callable.index() == INDEX_CFUNCTION) {
		auto cfunc = callable.get<LuaCFunction>();
		const LuaValue args[] = {a1};
		out.clear();
		((LuaCFunctionTyped)cfunc.ptr)(args, 1, out);
		return out.empty() ? LuaValue() : std::move(out[0]);
	}
	if (callable.index() == INDEX_FUNCTION) {
		auto* func = callable.get<LuaCallable*>();
		return func->call1(out, a1);
	}
	const LuaValue args[] = {a1};
	call_lua_value(callable, args, 1, out);
	return out.empty() ? LuaValue() : std::move(out[0]);
}

inline LuaValue lua_call2(const LuaValue& callable, LuaValueVector& out, const LuaValue& a1, const LuaValue& a2) {
	if (callable.index() == INDEX_CFUNCTION) {
		auto cfunc = callable.get<LuaCFunction>();
		const LuaValue args[] = {a1, a2};
		out.clear();
		((LuaCFunctionTyped)cfunc.ptr)(args, 2, out);
		return out.empty() ? LuaValue() : std::move(out[0]);
	}
	if (callable.index() == INDEX_FUNCTION) {
		auto* func = callable.get<LuaCallable*>();
		return func->call2(out, a1, a2);
	}
	const LuaValue args[] = {a1, a2};
	call_lua_value(callable, args, 2, out);
	return out.empty() ? LuaValue() : std::move(out[0]);
}

inline LuaValue lua_call3(const LuaValue& callable, LuaValueVector& out, const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) {
	if (callable.index() == INDEX_CFUNCTION) {
		auto cfunc = callable.get<LuaCFunction>();
		const LuaValue args[] = {a1, a2, a3};
		out.clear();
		((LuaCFunctionTyped)cfunc.ptr)(args, 3, out);
		return out.empty() ? LuaValue() : std::move(out[0]);
	}
	if (callable.index() == INDEX_FUNCTION) {
		auto* func = callable.get<LuaCallable*>();
		return func->call3(out, a1, a2, a3);
	}
	const LuaValue args[] = {a1, a2, a3};
	call_lua_value(callable, args, 3, out);
	return out.empty() ? LuaValue() : std::move(out[0]);
}

inline LuaValue lua_call0(const LuaValue& callable) {
	if ((callable.raw_data() & TAG_MASK) == TAG_FUNCTION) [[likely]]
		return reinterpret_cast<LuaCallable*>(callable.raw_data() & PAYLOAD_MASK)->call0();
	LuaRetBufGuard guard;
	return lua_call0(callable, guard.buf);
}

void lua_builtin_type(const LuaValue* args, size_t n_args, LuaValueVector& out);
LuaValue lua_call1_slow(const LuaValue& callable, const LuaValue& a1);

LUAX_FORCE_INLINE LuaValue lua_call1(const LuaValue& callable, const LuaValue& a1) {
	if ((callable.raw_data() & TAG_MASK) == TAG_FUNCTION) [[likely]]
		return reinterpret_cast<LuaCallable*>(callable.raw_data() & PAYLOAD_MASK)->call1(a1);
	return lua_call1_slow(callable, a1);
}

LuaValue lua_call2_slow(const LuaValue& callable, const LuaValue& a1, const LuaValue& a2);

LUAX_FORCE_INLINE LuaValue lua_call2(const LuaValue& callable, const LuaValue& a1, const LuaValue& a2) {
	if ((callable.raw_data() & TAG_MASK) == TAG_FUNCTION) [[likely]]
		return reinterpret_cast<LuaCallable*>(callable.raw_data() & PAYLOAD_MASK)->call2(a1, a2);
	return lua_call2_slow(callable, a1, a2);
}

inline LuaValue lua_call3(const LuaValue& callable, const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) {
	if ((callable.raw_data() & TAG_MASK) == TAG_FUNCTION) [[likely]]
		return reinterpret_cast<LuaCallable*>(callable.raw_data() & PAYLOAD_MASK)->call3(a1, a2, a3);
	LuaRetBufGuard guard;
	return lua_call3(callable, guard.buf, a1, a2, a3);
}

inline void lua_call0_discard(const LuaValue& callable) {
	if ((callable.raw_data() & TAG_MASK) == TAG_FUNCTION) [[likely]] {
		reinterpret_cast<LuaCallable*>(callable.raw_data() & PAYLOAD_MASK)->call0_discard();
		return;
	}
	LuaRetBufGuard guard;
	(void)lua_call0(callable, guard.buf);
}

inline void lua_call1_discard(const LuaValue& callable, const LuaValue& a1) {
	if ((callable.raw_data() & TAG_MASK) == TAG_FUNCTION) [[likely]] {
		reinterpret_cast<LuaCallable*>(callable.raw_data() & PAYLOAD_MASK)->call1_discard(a1);
		return;
	}
	LuaRetBufGuard guard;
	(void)lua_call1(callable, guard.buf, a1);
}

inline void lua_call2_discard(const LuaValue& callable, const LuaValue& a1, const LuaValue& a2) {
	if ((callable.raw_data() & TAG_MASK) == TAG_FUNCTION) [[likely]] {
		reinterpret_cast<LuaCallable*>(callable.raw_data() & PAYLOAD_MASK)->call2_discard(a1, a2);
		return;
	}
	LuaRetBufGuard guard;
	(void)lua_call2(callable, guard.buf, a1, a2);
}

inline void lua_call3_discard(const LuaValue& callable, const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) {
	if ((callable.raw_data() & TAG_MASK) == TAG_FUNCTION) [[likely]] {
		reinterpret_cast<LuaCallable*>(callable.raw_data() & PAYLOAD_MASK)->call3_discard(a1, a2, a3);
		return;
	}
	LuaRetBufGuard guard;
	(void)lua_call3(callable, guard.buf, a1, a2, a3);
}

// Helpers
std::string to_cpp_string(const LuaValue& value);
std::string to_cpp_string(const LuaValueVector& value);
void append_to_string(const LuaValue& value, std::string& out);
std::string get_lua_type_name(const LuaValue& val);

// Declarations for global Lua functions (Updated Signatures)
void lua_assert(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_collectgarbage(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_dofile(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_ipairs(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_load(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_loadfile(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_next(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_pairs(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_rawequal(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_rawlen(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_rawget(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_rawset(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_select(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_warn(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_xpcall(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_print(const LuaValue* args, size_t n_args, LuaValueVector& out_result); // Added for completeness

// Iterators
void pairs_iterator(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void ipairs_iterator(const LuaValue* args, size_t n_args, LuaValueVector& out_result);
void lua_tonumber(const LuaValue* args, size_t n_args, LuaValueVector& out);

// Convenience overloads for call_lua_value
// Overloads for convenience
inline void call_lua_value(const LuaValue& callable, LuaValueVector& out_result,
						   const LuaValueVector& args) {
	call_lua_value(callable, args.data(), args.size(), out_result);
}

// Template for variadic arguments (creating vector on stack)
template <typename... Args>
inline void call_lua_value(const LuaValue& callable, LuaValueVector& out_result, Args&&... args) {
	if constexpr (sizeof...(args) == 0) {
		call_lua_value(callable, nullptr, 0, out_result);
	}
	else {
		const LuaValue stack_args[] = {LuaValue(std::forward<Args>(args))...};
		call_lua_value(callable, stack_args, sizeof...(args), out_result);
	}
}

LuaValue lua_get_member(const LuaValue& base, const LuaValue& key);
LuaValue lua_get_member(const LuaValue& base, std::string_view key);
LuaValue lua_get_member(const LuaObject*& base, std::string_view key);
LuaValue lua_get_member(LuaObject* base, std::string_view key);
LuaValue lua_get_member(const LuaValue& base, long long key);
LuaValue lua_get_member(const LuaObject*& base, long long key);
LuaValue lua_get_member(LuaObject* base, long long key);
inline LuaValue lua_get_member(LuaObject* base, int key) { return lua_get_member(base, static_cast<long long>(key)); }

inline LuaValue lua_get_member(const LuaValue& base, const std::string& key) { return lua_get_member(base, std::string_view(key)); }
inline LuaValue lua_get_member(const LuaValue& base, const char* key) { return lua_get_member(base, std::string_view(key)); }

inline LuaValue lua_get_member(const LuaObject*& base, const std::string& key) { return lua_get_member(base, std::string_view(key)); }
inline LuaValue lua_get_member(const LuaObject*& base, const char* key) { return lua_get_member(base, std::string_view(key)); }

inline LuaValue lua_get_member(LuaObject* base, const std::string& key) { return lua_get_member(base, std::string_view(key)); }
inline LuaValue lua_get_member(LuaObject* base, const char* key) { return lua_get_member(base, std::string_view(key)); }
LuaValue lua_get_length(const LuaValue& val); 

// General High-Performance Helpers (Phase 2)
// These are designed for broad usage, not just transpiler tailoring.
void lua_table_insert(const LuaValue& t, const LuaValue& v);
void lua_table_insert(const LuaValue& t, long long pos, const LuaValue& v);
void lua_string_byte(const LuaValue& str, long long i, long long j, LuaValueVector& out);
LuaValue lua_string_sub(const LuaValue& str, long long i, long long j);

inline bool is_lua_truthy(bool val) { return val; }
inline bool is_lua_truthy(long long val) { return val != -1; } // -1 is sentinel for nil in raw byte ops
inline bool is_lua_truthy(double val) { return true; } // Numbers are always truthy in Lua (except sentinel)
inline bool is_lua_truthy(const LuaValue& val) {
	return (val.raw_data() & 0xFFFEFFFFFFFFFFFFULL) != TAG_NIL;
}

// Core call dispatch — fully inline for cross-TU inlining of fast paths
inline void call_lua_value(const LuaValue& callable, const LuaValue* args, size_t n_args,
						   LuaValueVector& out_result) {
	out_result.clear();

	uint64_t raw = callable.raw_data();
	if (raw >= TAG_FUNCTION) [[likely]] {
		if ((raw & TAG_MASK) == TAG_FUNCTION) {
			auto* func_ptr = reinterpret_cast<LuaCallable*>(raw & PAYLOAD_MASK);
			if (func_ptr) [[likely]] {
				func_ptr->call(args, n_args, out_result);
			}
			return;
		}
		if ((raw & TAG_MASK) == TAG_CFUNC) {
			auto ptr = reinterpret_cast<LuaCFunctionPtr>(raw & PAYLOAD_MASK);
			((LuaCFunctionTyped)ptr)(args, n_args, out_result);
			return;
		}
	}

	size_t idx = callable.index();
	if (idx == INDEX_OBJECT) [[unlikely]] {
		const auto& obj = callable.get<LuaObject*>();
		if (obj) {
			const LuaValue call_handler = obj->get_metamethod(LuaObject::Metamethod::Call);
			if (is_lua_truthy(call_handler)) {
				if (n_args <= 7) [[likely]] {
					LuaValue stack_args[8];
					stack_args[0] = callable;
					for (size_t i = 0; i < n_args; ++i) stack_args[i + 1] = args[i];
					call_lua_value(call_handler, stack_args, n_args + 1, out_result);
				} else {
					LuaValueVector heap_args;
					heap_args.reserve(n_args + 1);
					heap_args.push_back(callable); 
					for (size_t i = 0; i < n_args; ++i) heap_args.push_back(args[i]);
					call_lua_value(call_handler, heap_args.data(), heap_args.size(), out_result);
				}
				return;
			}
		}
	}

	// If we reach here, the value isn't a function, a C function, or a table with __call.
	[[unlikely]]
	throw std::runtime_error("attempt to call a " + get_lua_type_name(callable) + " value");
}

// ==========================================
// Inline Character Predicates for Tokenizer Optimization
// These avoid call_lua_value overhead for character checks
// ==========================================

inline char lua_get_char(const LuaValue& v) {
	switch (v.index()) {
		case INDEX_INTEGER:
			return static_cast<char>(v.get<long long>());
		case INDEX_DOUBLE:
			return static_cast<char>(v.get<double>());
		case INDEX_STRING: {
			const auto& s = v.get<std::string_view>();
			return s.size() == 1 ? s[0] : '\0';
		}
		default:
			return '\0';
	}
}

// Character predicates (primitive overloads for performance)
inline bool lua_is_digit(unsigned char c) { return c >= '0' && c <= '9'; }
inline bool lua_is_alpha(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
inline bool lua_is_whitespace(unsigned char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
inline bool lua_is_hex_digit(unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
inline bool lua_is_alnum(unsigned char c) { return lua_is_digit(c) || lua_is_alpha(c); }

inline bool lua_is_digit(long long c) { return c != -1 && lua_is_digit(static_cast<unsigned char>(c)); }
inline bool lua_is_alpha(long long c) { return c != -1 && lua_is_alpha(static_cast<unsigned char>(c)); }
inline bool lua_is_whitespace(long long c) { return c != -1 && lua_is_whitespace(static_cast<unsigned char>(c)); }
inline bool lua_is_hex_digit(long long c) { return c != -1 && lua_is_hex_digit(static_cast<unsigned char>(c)); }
inline bool lua_is_alnum(long long c) { return c != -1 && lua_is_alnum(static_cast<unsigned char>(c)); }

inline bool lua_is_digit(const LuaValue& v) {
	char c = lua_get_char(v);
	return lua_is_digit(static_cast<unsigned char>(c));
}

inline bool lua_is_alpha(const LuaValue& v) {
	char c = lua_get_char(v);
	return lua_is_alpha(static_cast<unsigned char>(c));
}

inline bool lua_is_whitespace(const LuaValue& v) {
	char c = lua_get_char(v);
	return lua_is_whitespace(static_cast<unsigned char>(c));
}

inline bool lua_is_hex_digit(const LuaValue& v) {
	char c = lua_get_char(v);
	return lua_is_hex_digit(static_cast<unsigned char>(c));
}

inline bool lua_is_alnum(const LuaValue& v) {
	char c = lua_get_char(v);
	return lua_is_alnum(static_cast<unsigned char>(c));
}

bool operator<=(const LuaValue& lhs, const LuaValue& rhs);

// Arithmetic Overloads
LuaValue operator-(const LuaValue& a);
LuaValue operator+(const LuaValue& a, const LuaValue& b);
LuaValue operator-(const LuaValue& a, const LuaValue& b);
LuaValue operator*(const LuaValue& a, const LuaValue& b);
LuaValue operator/(const LuaValue& a, const LuaValue& b);
LuaValue operator%(const LuaValue& a, const LuaValue& b);

// Bitwise Overloads
LuaValue operator~(const LuaValue& a);
LuaValue operator&(const LuaValue& a, const LuaValue& b);
LuaValue operator|(const LuaValue& a, const LuaValue& b);
LuaValue operator^(const LuaValue& a, const LuaValue& b);
LuaValue operator<<(const LuaValue& a, const LuaValue& b);
LuaValue operator>>(const LuaValue& a, const LuaValue& b);

// Comparison Helpers
inline bool lua_equals(const LuaValue& a, const LuaValue& b);
inline bool lua_not_equals(const LuaValue& a, const LuaValue& b) { return !lua_equals(a, b); }
bool lua_less_than(const LuaValue& a, const LuaValue& b);
bool lua_greater_than(const LuaValue& a, const LuaValue& b);
bool lua_less_equals(const LuaValue& a, const LuaValue& b);
bool lua_greater_equals(const LuaValue& a, const LuaValue& b);

// Optimized Single-Character Access (replaces str:sub(i, i))
inline const LuaValue& lua_string_char_at(const LuaValue& str, long long i) {
	if (str.index() == INDEX_STRING) {
		std::string_view sv = str.get<std::string_view>();
		if (i >= 1 && i <= static_cast<long long>(sv.size())) {
			return LuaObject::get_single_char(static_cast<unsigned char>(sv[i - 1]));
		}
	}
	static const LuaValue empty_str{std::string("")};
	return empty_str;
}

inline const LuaValue& lua_string_char_at(const LuaValue& str, const LuaValue& pos) {
	long long i = 0;
	if (pos.index() == INDEX_INTEGER || pos.index() == INDEX_DOUBLE) i = pos.get<long long>();
	else { static const LuaValue empty_str{std::string("")}; return empty_str; }
	return lua_string_char_at(str, i);
}

// Optimized Byte Access (replaces str:byte(i))
inline long long lua_string_byte_at_raw(const LuaValue& str, long long i) {
	if (str.index() == INDEX_STRING) {
		std::string_view sv = str.get<std::string_view>();
		if (i >= 1 && i <= static_cast<long long>(sv.size())) {
			return static_cast<long long>(static_cast<unsigned char>(sv[i - 1]));
		}
	}
	return -1; // Indicate nil/out of bounds
}

inline long long lua_string_byte_at_raw(const LuaValue& str, const LuaValue& pos) {
	long long i = 0;
	if (pos.index() == INDEX_INTEGER || pos.index() == INDEX_DOUBLE) i = pos.get<long long>();
	else return -1;
	return lua_string_byte_at_raw(str, i);
}

inline LuaValue lua_string_byte_at(const LuaValue& str, long long i) {
	long long b = lua_string_byte_at_raw(str, i);
	if (b == -1) return LuaValue();
	return b;
}

inline LuaValue lua_string_byte_at(const LuaValue& str, const LuaValue& pos) {
	long long i = 0;
	if (pos.index() == INDEX_INTEGER || pos.index() == INDEX_DOUBLE) i = pos.get<long long>();
	else return LuaValue(); 
	return lua_string_byte_at(str, i);
}

// Keep the owned-string comparison out of generated callers. This leaves the
// hot loops around repeated literal tests small enough for native inlining.
#if defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
inline bool lua_equals_interned_string(const LuaValue& value, const LuaValue& literal) {
	const auto raw = value.raw_data();
	if ((raw & TAG_MASK) != TAG_STRING) return false;
	if (raw & 1ULL) return raw == literal.raw_data();
	return value.get<std::string_view>() == literal.get<std::string_view>();
}

template<class Base>
LUAX_FORCE_INLINE bool LuaAccessCache::truthy_integer(const Base& base, long long index) {
	if (auto* slot = present_integer(base, index)) return is_lua_truthy(*slot);
	return truthy_integer_miss(base, index);
}

template<class Base>
bool LuaAccessCache::truthy_integer_miss(const Base& base, long long index) {
	return is_lua_truthy(integer_miss(base, index));
}

template<class Base>
LUAX_FORCE_INLINE bool LuaAccessCache::equals_integer_string(
	const Base& base, long long index, const LuaValue& literal) {
	if (auto* slot = present_integer(base, index)) return lua_equals_interned_string(*slot, literal);
	return lua_equals_interned_string(integer_miss(base, index), literal);
}

// Optimized String View Overloads
inline bool lua_equals(const LuaValue& a, std::string_view b) {
	if (a.index() == INDEX_STRING) return a.get<std::string_view>() == b;
	return false;
}
inline bool lua_equals(std::string_view a, const LuaValue& b) { return lua_equals(b, a); }
inline bool lua_equals(const LuaValue& a, const std::string& b) { return lua_equals(a, std::string_view(b)); }
inline bool lua_equals(const std::string& a, const LuaValue& b) { return lua_equals(b, std::string_view(a)); }
inline bool lua_equals(const LuaValue& a, const char* b) { return b ? lua_equals(a, std::string_view(b)) : a.is_nil(); }
inline bool lua_equals(const char* a, const LuaValue& b) { return a ? lua_equals(b, std::string_view(a)) : b.is_nil(); }
template <typename Boolean,
	std::enable_if_t<std::is_same_v<std::remove_cvref_t<Boolean>, bool>, int> = 0>
inline bool lua_equals(const LuaValue& a, Boolean b) {
	return a.index() == INDEX_BOOLEAN && a.get<bool>() == b;
}
template <typename Boolean,
	std::enable_if_t<std::is_same_v<std::remove_cvref_t<Boolean>, bool>, int> = 0>
inline bool lua_equals(Boolean a, const LuaValue& b) { return lua_equals(b, a); }

// Numeric Overloads to avoid ambiguity with literal 0 and improve performance
inline bool lua_equals(const LuaValue& a, double b) {
	if (a.index() == INDEX_DOUBLE || a.index() == INDEX_INTEGER) return a.get<double>() == b;
	return false;
}
inline bool lua_equals(double a, const LuaValue& b) { return lua_equals(b, a); }
inline bool lua_equals(const LuaValue& a, long long b) {
	if (a.index() == INDEX_INTEGER) return a.get<long long>() == b;
	if (a.index() == INDEX_DOUBLE) return a.get<double>() == static_cast<double>(b);
	return false;
}
inline bool lua_equals(long long a, const LuaValue& b) { return lua_equals(b, a); }
inline bool lua_equals(const LuaValue& a, int b) { return lua_equals(a, static_cast<long long>(b)); }
inline bool lua_equals(int a, const LuaValue& b) { return lua_equals(b, static_cast<long long>(a)); }

// Primitive overloads to resolve ambiguity when both sides are already unwrapped
inline bool lua_equals(long long a, long long b) { return a == b; }
inline bool lua_equals(double a, double b) { return a == b; }
inline bool lua_equals(long long a, double b) { return static_cast<double>(a) == b; }
inline bool lua_equals(double a, long long b) { return a == static_cast<double>(b); }
inline bool lua_equals(int a, int b) { return a == b; }

inline bool lua_not_equals(const LuaValue& a, std::string_view b) { return !lua_equals(a, b); }
inline bool lua_not_equals(std::string_view a, const LuaValue& b) { return !lua_equals(b, a); }
inline bool lua_not_equals(const LuaValue& a, const std::string& b) { return !lua_equals(a, std::string_view(b)); }
inline bool lua_not_equals(const std::string& a, const LuaValue& b) { return !lua_equals(b, std::string_view(a)); }
inline bool lua_not_equals(const LuaValue& a, const char* b) { return !lua_equals(a, b); }
inline bool lua_not_equals(const char* a, const LuaValue& b) { return !lua_equals(b, a); }
template <typename Boolean,
	std::enable_if_t<std::is_same_v<std::remove_cvref_t<Boolean>, bool>, int> = 0>
inline bool lua_not_equals(const LuaValue& a, Boolean b) { return !lua_equals(a, b); }
template <typename Boolean,
	std::enable_if_t<std::is_same_v<std::remove_cvref_t<Boolean>, bool>, int> = 0>
inline bool lua_not_equals(Boolean a, const LuaValue& b) { return !lua_equals(b, a); }
inline bool lua_not_equals(const LuaValue& a, double b) { return !lua_equals(a, b); }
inline bool lua_not_equals(double a, const LuaValue& b) { return !lua_equals(b, a); }
inline bool lua_not_equals(const LuaValue& a, long long b) { return !lua_equals(a, b); }
inline bool lua_not_equals(long long a, const LuaValue& b) { return !lua_equals(b, a); }
inline bool lua_not_equals(const LuaValue& a, int b) { return !lua_equals(a, b); }
inline bool lua_not_equals(int a, const LuaValue& b) { return !lua_equals(b, a); }

inline bool lua_less_than(const LuaValue& a, std::string_view b) {
	if (a.index() == INDEX_STRING) return a.get<std::string_view>() < b;
	return lua_less_than(a, LuaValue(b));
}
inline bool lua_less_than(std::string_view a, const LuaValue& b) {
	if (b.index() == INDEX_STRING) return a < b.get<std::string_view>();
	return lua_less_than(LuaValue(a), b);
}
inline bool lua_less_than(const LuaValue& a, const std::string& b) { return lua_less_than(a, std::string_view(b)); }
inline bool lua_less_than(const std::string& a, const LuaValue& b) { return lua_less_than(std::string_view(a), b); }
inline bool lua_less_than(const LuaValue& a, const char* b) { return b ? lua_less_than(a, std::string_view(b)) : false; }
inline bool lua_less_than(const char* a, const LuaValue& b) { return a ? lua_less_than(std::string_view(a), b) : false; }

inline bool lua_less_than(const LuaValue& a, double b) {
	if (a.index() == INDEX_DOUBLE || a.index() == INDEX_INTEGER) return a.get<double>() < b;
	return false;
}
inline bool lua_less_than(double a, const LuaValue& b) {
	if (b.index() == INDEX_DOUBLE || b.index() == INDEX_INTEGER) return a < b.get<double>();
	return false;
}
inline bool lua_less_than(const LuaValue& a, long long b) {
	if (a.index() == INDEX_INTEGER) return a.get<long long>() < b;
	if (a.index() == INDEX_DOUBLE) return a.get<double>() < static_cast<double>(b);
	return false;
}
inline bool lua_less_than(long long a, const LuaValue& b) {
	if (b.index() == INDEX_INTEGER) return a < b.get<long long>();
	if (b.index() == INDEX_DOUBLE) return static_cast<double>(a) < b.get<double>();
	return false;
}
inline bool lua_less_than(const LuaValue& a, int b) { return lua_less_than(a, static_cast<long long>(b)); }
inline bool lua_less_than(int a, const LuaValue& b) { return lua_less_than(static_cast<long long>(a), b); }

inline bool lua_greater_than(const LuaValue& a, std::string_view b) { return lua_less_than(b, a); }
inline bool lua_greater_than(std::string_view a, const LuaValue& b) { return lua_less_than(b, a); }
inline bool lua_greater_than(const LuaValue& a, const std::string& b) { return lua_less_than(std::string_view(b), a); }
inline bool lua_greater_than(const std::string& a, const LuaValue& b) { return lua_less_than(b, std::string_view(a)); }
inline bool lua_greater_than(const LuaValue& a, const char* b) { return b ? lua_less_than(std::string_view(b), a) : false; }
inline bool lua_greater_than(const char* a, const LuaValue& b) { return a ? lua_less_than(b, std::string_view(a)) : false; }
inline bool lua_greater_than(const LuaValue& a, double b) { return lua_less_than(b, a); }
inline bool lua_greater_than(double a, const LuaValue& b) { return lua_less_than(b, a); }
inline bool lua_greater_than(const LuaValue& a, long long b) { return lua_less_than(b, a); }
inline bool lua_greater_than(long long a, const LuaValue& b) { return lua_less_than(b, a); }
inline bool lua_greater_than(const LuaValue& a, int b) { return lua_less_than(static_cast<long long>(b), a); }
inline bool lua_greater_than(int a, const LuaValue& b) { return lua_less_than(b, static_cast<long long>(a)); }

bool lua_less_equals(const LuaValue& a, const LuaValue& b);
inline bool lua_less_equals(const LuaValue& a, std::string_view b) {
	if (a.index() == INDEX_STRING) return a.get<std::string_view>() <= b;
	return lua_less_equals(a, LuaValue(b));
}
inline bool lua_less_equals(std::string_view a, const LuaValue& b) {
	if (b.index() == INDEX_STRING) return a <= b.get<std::string_view>();
	return lua_less_equals(LuaValue(a), b);
}
inline bool lua_less_equals(const LuaValue& a, const char* b) { return b ? lua_less_equals(a, std::string_view(b)) : false; }
inline bool lua_less_equals(const char* a, const LuaValue& b) { return a ? lua_less_equals(std::string_view(a), b) : false; }
inline bool lua_less_equals(const LuaValue& a, double b) {
	size_t idx = a.index();
	if (idx == INDEX_DOUBLE || idx == INDEX_INTEGER) return a.get<double>() <= b;
	return lua_less_equals(a, LuaValue(b));
}
inline bool lua_less_equals(double a, const LuaValue& b) {
	size_t idx = b.index();
	if (idx == INDEX_DOUBLE || idx == INDEX_INTEGER) return a <= b.get<double>();
	return lua_less_equals(LuaValue(a), b);
}
inline bool lua_less_equals(const LuaValue& a, long long b) {
	size_t idx = a.index();
	if (idx == INDEX_INTEGER) return a.get<long long>() <= b;
	if (idx == INDEX_DOUBLE) return a.get<double>() <= static_cast<double>(b);
	return lua_less_equals(a, LuaValue(b));
}
inline bool lua_less_equals(long long a, const LuaValue& b) {
	size_t idx = b.index();
	if (idx == INDEX_INTEGER) return a <= b.get<long long>();
	if (idx == INDEX_DOUBLE) return static_cast<double>(a) <= b.get<double>();
	return lua_less_equals(LuaValue(a), b);
}
inline bool lua_less_equals(const LuaValue& a, int b) { return lua_less_equals(a, static_cast<long long>(b)); }
inline bool lua_less_equals(int a, const LuaValue& b) { return lua_less_equals(static_cast<long long>(a), b); }

bool lua_greater_equals(const LuaValue& a, const LuaValue& b);
inline bool lua_greater_equals(const LuaValue& a, std::string_view b) { return !lua_less_than(a, b); }
inline bool lua_greater_equals(std::string_view a, const LuaValue& b) { return !lua_less_than(a, b); }
inline bool lua_greater_equals(const LuaValue& a, const char* b) { return b ? !lua_less_than(a, b) : false; }
inline bool lua_greater_equals(const char* a, const LuaValue& b) { return a ? !lua_less_than(b, a) : false; }
inline bool lua_greater_equals(const LuaValue& a, double b) { return !lua_less_than(a, b); }
inline bool lua_greater_equals(double a, const LuaValue& b) { return !lua_less_than(a, b); }
inline bool lua_greater_equals(const LuaValue& a, long long b) { return !lua_less_than(a, b); }
inline bool lua_greater_equals(long long a, const LuaValue& b) { return !lua_less_than(a, b); }
inline bool lua_greater_equals(const LuaValue& a, int b) { return !lua_less_than(a, static_cast<long long>(b)); }
inline bool lua_greater_equals(int a, const LuaValue& b) { return !lua_less_than(static_cast<long long>(a), b); }

LuaValue lua_concat(const LuaValue& a, const LuaValue& b);
LuaValue lua_concat(LuaValue&& a, const LuaValue& b);
LuaValue lua_concat(const LuaValue& a, LuaValue&& b); 
LuaValue lua_concat(LuaValue&& a, LuaValue&& b);

LuaValue lua_concat_multiple(const LuaValue* args, size_t n_args);

template <typename T1, typename T2, typename T3, typename... Ts>
LuaValue lua_concat(T1&& a, T2&& b, T3&& c, Ts&&... rest) {
	const LuaValue arr[] = { 
		LuaValue(std::forward<T1>(a)), 
		LuaValue(std::forward<T2>(b)), 
		LuaValue(std::forward<T3>(c)), 
		LuaValue(std::forward<Ts>(rest))... 
	};
	return lua_concat_multiple(arr, sizeof...(rest) + 3);
}

inline LuaValue as_view(const LuaValue& v) {
	if ((v.raw_data() & TAG_MASK) == TAG_STRING) {
		return LuaValue(std::string_view(v.get<std::string_view>()));
	}
	return v; 
}

extern LuaObject* _G;

inline double lua_string_to_double(const LuaValue& v) {
	char* end;
	std::string s(v.get<std::string_view>());
	double res = std::strtod(s.c_str(), &end);
	return end != s.c_str() ? res : 0.0;
}

LUAX_FORCE_INLINE double to_double(const LuaValue& v) {
	if (v.is_number()) [[likely]] return v.get<double>();
	if ((v.raw_data() & TAG_MASK) == TAG_STRING) return lua_string_to_double(v);
	return 0.0;
}

inline bool is_integer(const LuaValue& v) {
	return v.index() == INDEX_INTEGER;
}

inline bool lua_try_binary_metamethod(const LuaValue& a, const LuaValue& b,
		LuaObject::Metamethod method, LuaValue& result) {
	if (a.index() == INDEX_OBJECT) {
		const LuaValue& handler = a.get<LuaObject*>()->get_metamethod(method);
		if (!handler.is_nil()) { result = lua_call2(LuaValue(handler), a, b); return true; }
	}
	if (b.index() == INDEX_OBJECT) {
		const LuaValue& handler = b.get<LuaObject*>()->get_metamethod(method);
		if (!handler.is_nil()) { result = lua_call2(LuaValue(handler), a, b); return true; }
	}
	return false;
}

inline LuaValue lua_arith_error_or_metamethod(const LuaValue& a, const LuaValue& b,
		LuaObject::Metamethod method) {
	LuaValue result;
	if (lua_try_binary_metamethod(a, b, method, result)) return result;
	throw std::runtime_error("attempt to perform arithmetic on a " + get_lua_type_name(a) + " value");
}

inline LuaValue operator-(const LuaValue& a) {
	if (a.index() == INDEX_INTEGER) [[likely]] return -a.get<long long>();
	if (a.index() == INDEX_DOUBLE) [[likely]] return -a.get<double>();
	if (a.index() == INDEX_OBJECT) {
		const LuaValue& handler = a.get<LuaObject*>()->get_metamethod(LuaObject::Metamethod::Unm);
		if (!handler.is_nil()) return lua_call2(LuaValue(handler), a, a);
	}
	throw std::runtime_error("attempt to perform arithmetic on a " + get_lua_type_name(a) + " value");
}

// Keep the mixed-number and metamethod paths out of generated arithmetic chains.
// Addition is common in long accumulator expressions, so keep its integer
// case here as well. Subtraction and multiplication handle integer pairs inline.
template <LuaObject::Metamethod Method>
#if defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
inline LuaValue lua_binary_non_doubles(const LuaValue& a, const LuaValue& b) {
	using Op = LuaObject::Metamethod;
	static_assert(Method == Op::Add || Method == Op::Sub || Method == Op::Mul);
	if constexpr (Method == Op::Add) {
		if ((a.raw_data() & TAG_MASK) == TAG_INTEGER && (b.raw_data() & TAG_MASK) == TAG_INTEGER)
			return lua_int_add(a.get<long long>(), b.get<long long>());
	}
	if (!a.is_number() || !b.is_number()) return lua_arith_error_or_metamethod(a, b, Method);
	if constexpr (Method == Op::Add) return a.get<double>() + b.get<double>();
	if constexpr (Method == Op::Sub) return a.get<double>() - b.get<double>();
	return a.get<double>() * b.get<double>();
}

LUAX_FORCE_INLINE LuaValue operator+(const LuaValue& a, const LuaValue& b) {
	if (a.raw_data() < NAN_MASK && b.raw_data() < NAN_MASK) [[likely]]
		return a.get<double>() + b.get<double>();
	return lua_binary_non_doubles<LuaObject::Metamethod::Add>(a, b);
}

// Keep the operand order for non-commutative arithmetic and metamethods.
// A boxed table or userdata must never go through numeric coercion.
template<LuaObject::Metamethod Op, bool ScalarFirst, class Scalar>
LUAX_FORCE_INLINE LuaValue lua_scalar_arithmetic(const LuaValue& boxed, Scalar scalar) {
	using Method = LuaObject::Metamethod;
	static_assert(Op == Method::Add || Op == Method::Sub || Op == Method::Mul);
	if constexpr (std::is_same_v<Scalar, long long>) {
		if ((boxed.raw_data() & TAG_MASK) == TAG_INTEGER) {
			const auto integer = boxed.get<long long>();
			if constexpr (Op == Method::Add) return lua_int_add(integer, scalar);
			if constexpr (Op == Method::Mul) return lua_int_mul(integer, scalar);
			return ScalarFirst ? lua_int_sub(scalar, integer) : lua_int_sub(integer, scalar);
		}
	}
	if (!boxed.is_number() && (boxed.raw_data() & TAG_MASK) != TAG_STRING) [[unlikely]] {
		if constexpr (ScalarFirst) return lua_arith_error_or_metamethod(LuaValue(scalar), boxed, Op);
		return lua_arith_error_or_metamethod(boxed, LuaValue(scalar), Op);
	}
	const auto number = to_double(boxed);
	if constexpr (Op == Method::Add) return number + scalar;
	if constexpr (Op == Method::Mul) return number * scalar;
	return ScalarFirst ? scalar - number : number - scalar;
}

inline LuaValue operator+(const LuaValue& a, double b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Add, false>(a, b);
}
inline LuaValue operator+(double a, const LuaValue& b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Add, true>(b, a);
}
inline LuaValue operator+(const LuaValue& a, long long b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Add, false>(a, b);
}
inline LuaValue operator+(long long a, const LuaValue& b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Add, true>(b, a);
}
inline LuaValue operator+(const LuaValue& a, int b) { return a + static_cast<long long>(b); }
inline LuaValue operator+(int a, const LuaValue& b) { return static_cast<long long>(a) + b; }

LUAX_FORCE_INLINE LuaValue operator-(const LuaValue& a, const LuaValue& b) {
	if (a.raw_data() < NAN_MASK && b.raw_data() < NAN_MASK) [[likely]]
		return a.get<double>() - b.get<double>();
	if ((a.raw_data() & TAG_MASK) == TAG_INTEGER && (b.raw_data() & TAG_MASK) == TAG_INTEGER)
		return lua_int_sub(a.get<long long>(), b.get<long long>());
	return lua_binary_non_doubles<LuaObject::Metamethod::Sub>(a, b);
}

inline LuaValue operator-(const LuaValue& a, double b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Sub, false>(a, b);
}
inline LuaValue operator-(double a, const LuaValue& b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Sub, true>(b, a);
}
inline LuaValue operator-(const LuaValue& a, long long b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Sub, false>(a, b);
}
inline LuaValue operator-(long long a, const LuaValue& b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Sub, true>(b, a);
}

LUAX_FORCE_INLINE LuaValue operator*(const LuaValue& a, const LuaValue& b) {
	if (a.raw_data() < NAN_MASK && b.raw_data() < NAN_MASK) [[likely]]
		return a.get<double>() * b.get<double>();
	if ((a.raw_data() & TAG_MASK) == TAG_INTEGER && (b.raw_data() & TAG_MASK) == TAG_INTEGER)
		return lua_int_mul(a.get<long long>(), b.get<long long>());
	return lua_binary_non_doubles<LuaObject::Metamethod::Mul>(a, b);
}

inline LuaValue operator*(const LuaValue& a, double b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Mul, false>(a, b);
}
inline LuaValue operator*(double a, const LuaValue& b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Mul, true>(b, a);
}
inline LuaValue operator*(const LuaValue& a, long long b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Mul, false>(a, b);
}
inline LuaValue operator*(long long a, const LuaValue& b) {
	return lua_scalar_arithmetic<LuaObject::Metamethod::Mul, true>(b, a);
}

// A numeric own property cannot invoke Lua during the update. Validate the
// cached slot once for both operations. Never hold a slot across a callback.
template<LuaObject::Metamethod Op, class Base>
LUAX_FORCE_INLINE void LuaMemberCache::update_integer(const Base& receiver, long long operand) {
	auto* base = get_object(receiver);
	using Method = LuaObject::Metamethod;
	static_assert(Op == Method::Add || Op == Method::Sub || Op == Method::Mul);
	if (const auto* slot = own_slot(base); slot && slot->is_number()) [[likely]] {
		if constexpr (Op == Method::Add) *value = *slot + operand;
		if constexpr (Op == Method::Sub) *value = *slot - operand;
		if constexpr (Op == Method::Mul) *value = *slot * operand;
		base->note_value_mutation();
		return;
	}
	update_integer_slow(receiver, operand, Op);
}

inline LuaValue operator/(const LuaValue& a, const LuaValue& b) {
	if (a.index() == INDEX_OBJECT || b.index() == INDEX_OBJECT)
		return lua_arith_error_or_metamethod(a, b, LuaObject::Metamethod::Div);
	return to_double(a) / to_double(b);
}
inline LuaValue operator/(const LuaValue& a, double b) { return to_double(a) / b; }
inline LuaValue operator/(double a, const LuaValue& b) { return a / to_double(b); }

inline LuaValue operator%(const LuaValue& a, const LuaValue& b) {
	if (is_integer(a) && is_integer(b)) {
		long long av = a.get<long long>();
		long long bv = b.get<long long>();
		if (bv == 0) return 0.0;
		return av % bv;
	}
	if (a.index() == INDEX_OBJECT || b.index() == INDEX_OBJECT)
		return lua_arith_error_or_metamethod(a, b, LuaObject::Metamethod::Mod);
	return std::fmod(to_double(a), to_double(b));
}

inline LuaValue lua_floor_div(const LuaValue& a, const LuaValue& b) {
	if (a.index() == INDEX_OBJECT || b.index() == INDEX_OBJECT)
		return lua_arith_error_or_metamethod(a, b, LuaObject::Metamethod::IDiv);
	if (a.index() == INDEX_INTEGER && b.index() == INDEX_INTEGER)
		return lua_floor_div(a.get<long long>(), b.get<long long>());
	return std::floor(to_double(a) / to_double(b));
}

inline LuaValue lua_mod(const LuaValue& a, const LuaValue& b) { return a % b; }

inline LuaValue lua_power(const LuaValue& a, const LuaValue& b) {
	if (a.index() == INDEX_OBJECT || b.index() == INDEX_OBJECT)
		return lua_arith_error_or_metamethod(a, b, LuaObject::Metamethod::Pow);
	return std::pow(to_double(a), to_double(b));
}

inline LuaValue operator~(const LuaValue& a) {
	if (a.index() == INDEX_INTEGER) return ~(a.get<long long>());
	return ~(static_cast<long long>(to_double(a)));
}

inline LuaValue operator&(const LuaValue& a, const LuaValue& b) {
	return static_cast<long long>(to_double(a)) & static_cast<long long>(to_double(b));
}

inline LuaValue operator|(const LuaValue& a, const LuaValue& b) {
	return static_cast<long long>(to_double(a)) | static_cast<long long>(to_double(b));
}

inline LuaValue operator^(const LuaValue& a, const LuaValue& b) {
	return static_cast<long long>(to_double(a)) ^ static_cast<long long>(to_double(b));
}

inline LuaValue operator<<(const LuaValue& a, const LuaValue& b) {
	return static_cast<long long>(to_double(a)) << static_cast<long long>(to_double(b));
}

inline LuaValue operator>>(const LuaValue& a, const LuaValue& b) {
	return static_cast<long long>(to_double(a)) >> static_cast<long long>(to_double(b));
}

inline LuaValue lua_get_length(const LuaValue& val) {
	if (val.index() == INDEX_STRING) return static_cast<long long>(val.get<std::string_view>().length());
	if (val.index() == INDEX_OBJECT) {
		auto* obj = val.get<LuaObject*>();
		const LuaValue& len_meta = obj->get_metamethod(LuaObject::Metamethod::Len);
		if (!len_meta.is_nil()) {
			return lua_call1(LuaValue(len_meta), val);
		}
		return static_cast<long long>(obj->array_part.size());
	}
	throw std::runtime_error("attempt to get length of a " + get_lua_type_name(val) + " value");
}

inline long long lua_get_length_int(const LuaValue& val) {
	if (val.index() == INDEX_STRING) return static_cast<long long>(val.get<std::string_view>().length());
	if (val.index() == INDEX_OBJECT) {
		auto* obj = val.get<LuaObject*>();
		if (obj->metatable) return get_long_long(lua_get_length(val));
		return static_cast<long long>(obj->array_part.size());
	}
	throw std::runtime_error("attempt to get length of a " + get_lua_type_name(val) + " value");
}

inline LuaValue lua_get_member(const LuaValue& base, const LuaValue& key) {
	uint64_t raw = base.raw_data();
	if ((raw & TAG_MASK) == TAG_OBJECT) [[likely]] {
		return reinterpret_cast<LuaObject*>(raw & PAYLOAD_MASK)->get_item(key);
	}

	if ((raw & TAG_MASK) == TAG_STRING) [[unlikely]] {
		static LuaObject* string_lib_obj = _G->get_item("string").get<LuaObject*>();
		return string_lib_obj->get_item(key);
	}

	[[unlikely]]
	throw std::runtime_error("attempt to index a " + get_lua_type_name(base) + " value");
}

inline LuaValue lua_get_member(const LuaValue& base, std::string_view key) {
	uint64_t raw = base.raw_data();
	if ((raw & TAG_MASK) == TAG_OBJECT) [[likely]] {
		return reinterpret_cast<LuaObject*>(raw & PAYLOAD_MASK)->get_item(key);
	}

	if ((raw & TAG_MASK) == TAG_STRING) [[unlikely]] {
		static LuaObject* string_lib_obj = _G->get_item("string").get<LuaObject*>();
		return string_lib_obj->get_item(key);
	}

	[[unlikely]]
	throw std::runtime_error("attempt to index a " + get_lua_type_name(base) + " value");
}

inline LuaValue lua_get_member(LuaObject* base, std::string_view key) {
	if (base) [[likely]] {
		return base->get_item(key);
	}
	return LuaValue();
}

inline LuaValue lua_get_member(const LuaValue& base, long long key) {
	uint64_t raw = base.raw_data();
	if ((raw & TAG_MASK) == TAG_OBJECT) [[likely]] {
		return reinterpret_cast<LuaObject*>(raw & PAYLOAD_MASK)->get_item(key);
	}
	return LuaValue();
}

inline LuaValue get_return_value(LuaValueVector& results, size_t index) {
	if (index < results.size()) [[likely]] {
		return std::move(results[index]);
	} else {
		return LuaValue();
	}
}

template <std::size_t Count>
inline LuaValue get_return_value(std::array<LuaValue, Count>& results, std::size_t index) {
	return index < Count ? std::move(results[index]) : LuaValue();
}

inline LuaValue get_return_value(LuaValueVector&& results, size_t index) {
	if (index < results.size()) [[likely]] {
		return std::move(results[index]);
	} else {
		return LuaValue();
	}
}

// Logic operators
template <typename T, typename F>
LuaValue lua_logical_or(T&& left, F&& right_provider) {
	if (is_lua_truthy(left)) {
		return LuaValue(std::forward<T>(left));
	}
	return LuaValue(right_provider());
}

template <typename T, typename F>
LuaValue lua_logical_and(T&& left, F&& right_provider) {
	if (!is_lua_truthy(left)) {
		return LuaValue(std::forward<T>(left));
	}
	return LuaValue(right_provider());
}

void luax_flush_thread_pool();

template <> inline std::string_view LuaValue::get<std::string_view>() const {
    if ((data & TAG_MASK) == TAG_STRING) {
        uint64_t ptr_val = data & PAYLOAD_MASK;
        if (ptr_val & 1ULL) {
            return *reinterpret_cast<const std::string*>(ptr_val & ~1ULL);
        } else {
            return reinterpret_cast<LuaString*>(ptr_val)->str;
        }
    }
    return "";
}
template <> inline std::string LuaValue::get<std::string>() const {
    return std::string(get<std::string_view>());
}
template <> inline LuaObject* LuaValue::get<LuaObject*>() const {
    return reinterpret_cast<LuaObject*>(data & PAYLOAD_MASK);
}
template <> inline LuaCallable* LuaValue::get<LuaCallable*>() const {
    return reinterpret_cast<LuaCallable*>(data & PAYLOAD_MASK);
}
template <> inline LuaCoroutine* LuaValue::get<LuaCoroutine*>() const {
    return reinterpret_cast<LuaCoroutine*>(data & PAYLOAD_MASK);
}
template <> inline LuaCFunction LuaValue::get<LuaCFunction>() const {
    return LuaCFunction{reinterpret_cast<LuaCFunctionPtr>(data & PAYLOAD_MASK)};
}

inline bool lua_equals(const LuaValue& a, const LuaValue& b) {
	if (LuaValueEq{}(a, b)) return true;
	if ((a.raw_data() & TAG_MASK) == TAG_OBJECT && (b.raw_data() & TAG_MASK) == TAG_OBJECT) {
		const LuaValue& left_eq = a.get<LuaObject*>()->get_metamethod(LuaObject::Metamethod::Eq);
		if (!left_eq.is_nil()) return is_lua_truthy(lua_call2(LuaValue(left_eq), a, b));
		const LuaValue& right_eq = b.get<LuaObject*>()->get_metamethod(LuaObject::Metamethod::Eq);
		if (!right_eq.is_nil()) return is_lua_truthy(lua_call2(LuaValue(right_eq), a, b));
	}
	return false;
}

inline bool LuaValue::operator==(const LuaValue& other) const {
	return lua_equals(*this, other);
}

// Inline fast paths for get_item
inline LuaValue LuaObject::get_item(const LuaValue& key) {
	uint64_t raw = key.raw_data();
	uint64_t tag = raw & TAG_MASK;

	// Fast path: integer key -> array access
	if (tag == TAG_INTEGER) [[likely]] {
		return get_item(key.get<long long>());
	}
	// Fast path: interned string key (pooled bit set) -> direct raw comparison in small_props
	if (tag == TAG_STRING && (raw & 1ULL)) [[likely]] {
		if (auto* properties = small_props.map(); !properties) [[likely]] {
			for (auto& p : small_props) {
				if (p.first.raw_data() == raw) return p.second;
			}
			if (!metatable) return LuaValue();
		} else {
			auto it = properties->find(key);
			if (it != properties->end()) return it->second;
			if (!metatable) return LuaValue();
		}
	}
	return get_item_internal(key, 0);
}

inline LuaValue LuaObject::get_item(std::string_view key) {
	// Check Hash Part directly using find_prop
	LuaValue* val_ptr = find_prop(key);
	if (val_ptr && val_ptr->index() != INDEX_NIL) return *val_ptr;

	// If no metatable exists, we can stop immediately
	if (!metatable) return LuaValue();

	// Fall back to metatable check via get_item_internal (rare)
	return get_item_internal(LuaValue(key), 0);
}

inline LuaValue LuaObject::get_item(long long idx) {
	// Check Array Part directly
	if (idx >= 1 && idx <= (long long)array_part.size()) {
		const LuaValue& res = array_part[idx - 1];
		if (res.index() != INDEX_NIL) return res;
	}

	// Check Hash Part directly
	LuaValue key(idx);
	LuaValue* val_ptr = find_prop(key);
	if (val_ptr && val_ptr->index() != INDEX_NIL) return *val_ptr;

	// If no metatable exists, stop
	if (!metatable) return LuaValue();

	return get_item_internal(key, 0);
}

inline long long lua_int_shl(long long a, long long b) {
	if (b < 0) return b == LLONG_MIN ? 0 : lua_int_shr(a, -b);
	if (b >= 64) return 0;
	return static_cast<long long>(static_cast<uint64_t>(a) << static_cast<unsigned>(b));
}

inline long long lua_int_shr(long long a, long long b) {
	if (b < 0) return b == LLONG_MIN ? 0 : lua_int_shl(a, -b);
	if (b >= 64) return 0;
	return static_cast<long long>(static_cast<uint64_t>(a) >> static_cast<unsigned>(b));
}

#endif // LUA_OBJECT_HPP
