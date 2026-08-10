#define LUAX_ALLOC_STATS 1
#include "coroutine.hpp"
#include "lua_object.hpp"

#include <cassert>

namespace {

LuaTask suspended_table_task(LuaCallContext&, LuaSmallResults args) {
	LuaSmallResults results;
	LuaSmallResults scratch;
	LuaSmallResults transients;
	auto& promise = co_await LuaTask::register_roots(args, results, scratch, transients);
	(void)promise;
	LuaSmallResults yielded{LuaValue("suspended")};
	auto resumed = co_await LuaTask::make_yield(std::move(yielded));
	co_return resumed;
}

void assert_full_collection(std::size_t baseline) {
	(void)luax_gc_collect();
	assert(luax_gc_live_count() == baseline);
}

} // namespace

int main() {
	static_assert(sizeof(LuaObject) <= 128, "LuaObject base layout exceeds 128 bytes");

	(void)luax_gc_collect();
	const auto baseline = luax_gc_live_count();
	assert(lua_equals(LuaValue(false), false));
	assert(!lua_equals(LuaValue(false), 0LL));

	// Cache layout identities must not collide when a mutated table is followed
	// by a new allocation. Access caches retain raw slot addresses and rely on
	// this identity to reject a recycled object address.
	{
		LuaValue first = LuaObject::create();
		auto* first_object = first.get<LuaObject*>();
		first_object->set("structural-change", LuaValue(true));
		const auto mutated_version = first_object->layout_version;
		LuaValue second = LuaObject::create();
		assert(mutated_version != second.get<LuaObject*>()->layout_version);
	}
	assert_full_collection(baseline);

	{
		LuaValue table = LuaObject::create();
		auto* object = table.get<LuaObject*>();
		assert(!object->has_metamethod_sidecar());
		assert(object->get_metamethod(LuaObject::Metamethod::Index).is_nil());
		assert(!object->has_metamethod_sidecar());

		LuaValue metatable = LuaObject::create({{LuaValue("__index"), LuaValue(7LL)}});
		object->set_metatable(metatable.get<LuaObject*>());
		assert(object->get_metamethod(LuaObject::Metamethod::Index).get<long long>() == 7);
		assert(object->has_metamethod_sidecar());
		metatable.get<LuaObject*>()->set("__index", LuaValue(9LL));
		assert(object->get_metamethod(LuaObject::Metamethod::Index).get<long long>() == 9);

		LuaMemberCache cache("key");
		for (long long index = 0; index < 80; ++index) {
			object->set_item(LuaValue("key-" + std::to_string(index)), LuaValue(index));
		}
		object->set("key", LuaValue(11LL));
		assert(cache.get(table).get<long long>() == 11);
		object->set("key", LuaValue(12LL));
		assert(cache.get(table).get<long long>() == 12);
		object->set("key", LuaValue());
		assert(cache.get(table).is_nil());
		for (long long index = 0; index < 80; index += 2) {
			object->set_item(LuaValue("key-" + std::to_string(index)), LuaValue());
		}
		for (long long index = 1; index < 80; index += 2) {
			assert(object->get_item(LuaValue("key-" + std::to_string(index))).get<long long>() == index);
		}
	}
	assert_full_collection(baseline);

	// Self-referential table.
	{
		LuaValue table = LuaObject::create();
		table.get<LuaObject*>()->set("self", table);
		table = LuaValue();
	}
	assert(luax_gc_live_count() > baseline);
	assert_full_collection(baseline);

	// Mutually recursive metatables.
	{
		LuaValue first = LuaObject::create();
		LuaValue second = LuaObject::create();
		first.get<LuaObject*>()->set_metatable(second.get<LuaObject*>());
		second.get<LuaObject*>()->set_metatable(first.get<LuaObject*>());
		first = LuaValue();
		second = LuaValue();
	}
	assert_full_collection(baseline);

	// Userdata user values and table edges participate in the same collector.
	{
		LuaValue table = LuaObject::create();
		LuaValue userdata(static_cast<LuaObject*>(new LuaUserdata(32, 1)));
		static_cast<LuaUserdata*>(userdata.get<LuaObject*>())->user_values[0] = table;
		table.get<LuaObject*>()->set("userdata", userdata);
		table = LuaValue();
		userdata = LuaValue();
	}
	assert_full_collection(baseline);

	// Recursive closure: callable -> environment -> recursive cell -> callable.
	{
		auto recursive = make_lua_intrusive<LuaRecursiveCallCell>();
		auto environment = make_lua_closure_environment(recursive);
		LuaValue callable(make_lua_async_callable(
			[](LuaCallContext&, LuaSmallResults) -> LuaTask {
				co_return LuaSmallResults{};
			}, environment));
		recursive->callable = callable;
		callable = LuaValue();
		environment.reset();
		recursive.reset();
	}
	assert_full_collection(baseline);

	// Suspended task: table -> coroutine -> frame argument -> table.
	{
		LuaValue table = LuaObject::create();
		LuaValue callable(make_lua_async_callable(suspended_table_task));
		LuaValue coroutine(new LuaCoroutine(callable.get<LuaCallable*>()));
		table.get<LuaObject*>()->set("thread", coroutine);
		LuaSmallResults resumed;
		coroutine.get<LuaCoroutine*>()->resume(&table, 1, resumed);
		assert(resumed.size() == 2 && resumed[0].get<bool>());
		table = LuaValue();
		callable = LuaValue();
		coroutine = LuaValue();
	}
	assert_full_collection(baseline);

	// Allocation checkpoints perform bounded candidate work without requiring
	// an explicit full collection.
	{
		LuaValue table = LuaObject::create();
		table.get<LuaObject*>()->set("self", table);
		table = LuaValue();
		for (int index = 0; index < 12000; ++index) {
			LuaValue temporary = LuaObject::create();
		}
	}
	assert(luax_gc_live_count() == baseline);

	LuaSmallResults collect_result;
	lua_collectgarbage(nullptr, 0, collect_result);
	assert(collect_result.size() == 1 && collect_result[0].get<long long>() == 0);
	return 0;
}
