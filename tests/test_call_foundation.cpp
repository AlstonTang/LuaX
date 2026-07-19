#define LUAX_ALLOC_STATS 1
#include "lua_object.hpp"

#include <cassert>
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

void native_callback(const LuaValue*, size_t, LuaValueVector& out) {
	out.assign({LuaValue(11LL), LuaValue(12LL)});
}

} // namespace

int main() {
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
