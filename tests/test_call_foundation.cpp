#define LUAX_ALLOC_STATS 1
#include "lua_object.hpp"
#include "coroutine.hpp"

#include <cassert>
#include <filesystem>
#include <stdexcept>

namespace {

struct EchoCallable final : LuaCallable {
	void call(const LuaValue* args, size_t count, LuaValueVector& out) override {
		out.assign(args, args + count);
	}
};

struct ThrowingCallable final : LuaCallable {
	void call(const LuaValue*, size_t, LuaValueVector&) override {
		throw std::runtime_error("expected failure");
	}
};

struct CountingMetatable final : LuaObject {
	static inline int destroyed = 0;
	~CountingMetatable() override { ++destroyed; }
};

void count_trace(const LuaValue&, void* context) {
	++*static_cast<int*>(context);
}

LuaObject* traced_local_target = nullptr;

void count_traced_local(const LuaValue& value, void* context) {
	if (value.index() == INDEX_OBJECT && value.get<LuaObject*>() == traced_local_target) {
		++*static_cast<int*>(context);
	}
}

void native_callback(const LuaValue*, size_t, LuaValueVector& out) {
	out.assign({LuaValue(11LL), LuaValue(12LL)});
}

LuaTask yielding_task() {
	LuaSmallResults yielded{LuaValue("pause"), LuaValue(41LL)};
	auto resumed = co_await LuaTask::make_yield(std::move(yielded));
	LuaSmallResults results;
	results.push_back(resumed.empty() ? LuaValue() : std::move(resumed[0]));
	co_return results;
}

LuaTask child_task() {
	LuaSmallResults yielded;
	yielded.push_back(LuaValue("child"));
	auto resumed = co_await LuaTask::make_yield(std::move(yielded));
	co_return resumed;
}

LuaTask parent_task() {
	auto child_results = co_await child_task();
	child_results.push_back(LuaValue("parent"));
	co_return child_results;
}

LuaTask traced_local_task() {
	LuaSmallResults owned_args;
	LuaSmallResults results;
	LuaSmallResults scratch;
	LuaSmallResults transient_roots;
	auto& promise = co_await LuaTask::register_roots(
		owned_args, results, scratch, transient_roots);
	LuaValue local = LuaObject::create();
	traced_local_target = local.get<LuaObject*>();
	LuaFrameRootRegistration registration(promise, local);
	LuaSmallResults yielded{LuaValue("trace-local")};
	auto resumed = co_await LuaTask::make_yield(std::move(yielded));
	co_return resumed;
}

LuaTask async_yielder(LuaCallContext& context, LuaSmallResults args) {
	LuaValue yield_function(LUA_C_FUNC(coroutine_yield));
	auto resumed = co_await lua_call_async(
		context, yield_function, args.data(), args.size());
	co_return resumed;
}

struct LegacyYieldCallable final : LuaCallable {
	void call(const LuaValue* args, size_t count, LuaValueVector& out) override {
		coroutine_yield(args, count, out);
	}
};

std::size_t thread_count() {
	std::size_t count = 0;
	for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
		(void)entry;
		++count;
	}
	return count;
}

void verify_nested_return_buffers(long long depth) {
	LuaRetBufGuard guard;
	assert(guard.buf.empty());
	guard.buf.assign(depth % 2 == 0 ? 1 : 5, LuaValue(depth));
	if (depth != 0) verify_nested_return_buffers(depth - 1);
	assert(guard.buf.front().get<long long>() == depth);
}

} // namespace

int main() {
	verify_nested_return_buffers(24);
	verify_nested_return_buffers(24);

	auto allocation_count = [] {
		std::uint64_t total = 0;
		for (auto& counter : luax_alloc_stats::state().size_classes) {
			total += counter.allocations.load(std::memory_order_relaxed);
		}
		return total;
	};

	LuaCallContext context;
	LuaValue callable(new EchoCallable());
	const LuaValue args[] = {LuaValue(7LL), LuaValue("ok")};
	const auto allocations_before_call = allocation_count();
	LuaTask task = lua_call_async(context, callable, args, 2);
	assert(task.status() == LuaTask::Status::Completed);
	assert(allocation_count() == allocations_before_call);
	auto results = task.take_results();
	assert(results.size() == 2);
	assert(results[0].get<long long>() == 7);
	assert(results[1].get<std::string_view>() == "ok");
	LuaTask native_task = lua_call_async(context, LuaValue(LUA_C_FUNC(native_callback)));
	auto native_results = native_task.take_results();
	assert(native_results.size() == 2 && native_results[1].get<long long>() == 12);

	LuaValue throwing(new ThrowingCallable());
	LuaTask failed = lua_call_async(context, throwing);
	assert(failed.status() == LuaTask::Status::Failed);
	bool rethrown = false;
	try {
		failed.rethrow_if_failed();
	} catch (const std::runtime_error&) {
		rethrown = true;
	}
	assert(rethrown);

	LuaTask yielding = yielding_task();
	assert(!yielding.done() && !yielding.yielded());
	yielding.resume();
	assert(yielding.yielded());
	assert(yielding.yielded_results().size() == 2);
	assert(yielding.yielded_results()[0].get<std::string_view>() == "pause");
	const LuaValue resume_arg[] = {LuaValue(42LL)};
	yielding.resume(resume_arg, 1);
	assert(yielding.done());
	auto yielding_results = yielding.take_results();
	assert(yielding_results.size() == 1 && yielding_results[0].get<long long>() == 42);

	LuaTask nested = parent_task();
	nested.resume();
	assert(nested.yielded());
	assert(nested.yielded_results().front().get<std::string_view>() == "child");
	nested.resume(resume_arg, 1);
	assert(nested.done());
	auto nested_results = nested.take_results();
	assert(nested_results.size() == 2);
	assert(nested_results[0].get<long long>() == 42);
	assert(nested_results[1].get<std::string_view>() == "parent");

	LuaTask traced_task = traced_local_task();
	traced_task.resume();
	assert(traced_task.yielded());
	int traced_local_count = 0;
	traced_task.trace(count_traced_local, &traced_local_count);
	assert(traced_local_count == 1);
	traced_task.resume();
	assert(traced_task.done());
	traced_local_target = nullptr;

	auto* async_callable = make_lua_async_callable(async_yielder);
	LuaValue coroutine_value(new LuaCoroutine(async_callable));
	auto* coroutine = coroutine_value.get<LuaCoroutine*>();
	LuaSmallResults coroutine_out;
	const LuaValue first_args[] = {LuaValue("yielded")};
	coroutine->resume(first_args, 1, coroutine_out);
	assert(coroutine_out.size() == 2 && coroutine_out[0].get<bool>());
	assert(coroutine_out[1].get<std::string_view>() == "yielded");
	int suspended_roots = 0;
	coroutine->trace(count_trace, &suspended_roots);
	assert(suspended_roots >= 2);
	const LuaValue second_args[] = {LuaValue("resumed")};
	coroutine->resume(second_args, 1, coroutine_out);
	assert(coroutine_out.size() == 2 && coroutine_out[0].get<bool>());
	assert(coroutine_out[1].get<std::string_view>() == "resumed");
	assert(coroutine->status == LuaCoroutine::Status::DEAD);

	LuaValue legacy_coroutine_value(new LuaCoroutine(new LegacyYieldCallable()));
	auto* legacy_coroutine = legacy_coroutine_value.get<LuaCoroutine*>();
	legacy_coroutine->resume(first_args, 1, coroutine_out);
	assert(coroutine_out.size() == 2 && !coroutine_out[0].get<bool>());
	assert(to_cpp_string(coroutine_out[1]).find("C-call boundary") != std::string::npos);
	assert(coroutine->get_ref_count() == 1);
	assert(legacy_coroutine->get_ref_count() == 1);
	coroutine_value = LuaValue();
	legacy_coroutine_value = LuaValue();

	const auto threads_before = thread_count();
	LuaValue suspended_function(make_lua_async_callable(async_yielder));
	LuaSmallResults suspended_coroutines;
	suspended_coroutines.reserve(500);
	for (int index = 0; index < 500; ++index) {
		suspended_coroutines.push_back(LuaValue(
			new LuaCoroutine(suspended_function.get<LuaCallable*>())));
	}
	assert(thread_count() == threads_before);
	suspended_coroutines.clear();

	auto recursive_cell = make_lua_intrusive<LuaRecursiveCallCell>();
	recursive_cell->callable = callable;
	auto environment = make_lua_closure_environment(LuaValue(1LL), recursive_cell);
	int traced = 0;
	environment->trace(count_trace, &traced);
	assert(traced == 2);

	CountingMetatable::destroyed = 0;
	LuaValue metatable(new CountingMetatable());
	auto* metatable_ptr = metatable.get<LuaObject*>();
	LuaValue table = LuaObject::create({}, {}, metatable_ptr);
	assert(metatable_ptr->get_ref_count() == 2);
	metatable = LuaValue();
	assert(metatable_ptr->get_ref_count() == 1);
	table = LuaValue();
	assert(CountingMetatable::destroyed == 1);
	return 0;
}
