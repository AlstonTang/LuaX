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
	static_assert(sizeof(LuaObject) <= 80, "LuaObject base layout exceeds 80 bytes");
	assert(lua_integer_for_limit(-1.2, 1) == -2);
	assert(lua_integer_for_limit(1.2, -1) == 2);
	assert(lua_integer_for_limit(0x1p63, 1) == LLONG_MAX);
	assert(!lua_integer_for_limit(0x1p63, -1));
	assert(lua_integer_for_limit(-0x1p64, -1) == LLONG_MIN);
	assert(!lua_integer_for_limit(-0x1p64, 1));
	{
		LuaTableArray array;
		try {
			array.reserve(size_t{1} << 31);
			assert(false && "capacity must not overlap inline storage flag");
		} catch (const std::length_error&) {}
	}

	(void)luax_gc_collect();
	const auto baseline = luax_gc_live_count();
	assert(lua_equals(LuaValue(false), false));
	assert(!lua_equals(LuaValue(false), 0LL));

	// Both entry points return the same interned name. Userdata and tables
	// share a tag, so checking the tag alone would give the wrong answer.
	{
		const LuaValue callable = LUA_C_FUNC(lua_builtin_type);
		const LuaValue userdata = new LuaUserdata();
		const LuaValue table = LuaObject::create();
		const LuaValue expected("userdata");
		LuaValueVector results;
		lua_builtin_type(&userdata, 1, results);
		assert(results.size() == 1 && results[0].raw_data() == expected.raw_data());
		assert(lua_call1(callable, userdata).raw_data() == expected.raw_data());
		assert(lua_call1(callable, table).raw_data() == LuaValue("table").raw_data());
	}
	assert_full_collection(baseline);

	// Replacing the only owner with a value from one of its own slots
	// must extract the value before destroying the table and its storage.
	{
		LuaValue owner = LuaObject::create();
		auto* table = owner.get<LuaObject*>();
		table->set("child", LuaValue(LuaObject::create()));
		auto* child = table->find_prop("child");
		auto* expected = child->get<LuaObject*>();
		owner = std::move(*child);
		assert(owner.get<LuaObject*>() == expected);
		assert(expected->get_ref_count() == 1);
	}
	assert_full_collection(baseline);

	// An owned string can acquire a pooled key, then change in place on
	// concatenation. Neither the old key nor a promoted map can alias it.
	{
		LuaValue owner = LuaObject::create();
		auto* table = owner.get<LuaObject*>();
		LuaValue key(std::string("key"));
		table->set_item(key, 1LL);
		assert(table->get_item(key).get<long long>() == 1);
		const LuaValue suffix("!");
		key = lua_concat(std::move(key), suffix);
		assert(table->get_item(key).is_nil());
		table->set_item(key, 2LL);
		for (long long i = 0; i < 12; ++i) table->set_item(LuaValue("field" + std::to_string(i)), i);
		assert(table->get_item(key).get<long long>() == 2);
		assert(table->get_item(LuaValue(std::string("key!"))).get<long long>() == 2);
		key = lua_concat(suffix, std::move(key));
		assert(table->get_item(key).is_nil());
		table->set_item(key, 3LL);
		key = lua_concat(std::move(key), LuaValue("!"));
		assert(table->get_item(key).is_nil());
		assert(table->get_item(LuaValue("key")).get<long long>() == 1);
		assert(table->get_item(LuaValue("!key!")).get<long long>() == 3);
	}
	assert_full_collection(baseline);

	// Slot caches get a unique identity only after observing a table layout.
	{
		LuaValue first = LuaObject::create();
		auto* first_object = first.get<LuaObject*>();
		first_object->set("key", LuaValue(1LL));
		assert(first_object->layout_version == 0);
		LuaMemberCache cache("key");
		assert(cache.get(first).get<long long>() == 1);
		const auto cached_version = first_object->layout_version;
		assert(cached_version != 0);
		first_object->set("structural-change", LuaValue(true));
		assert(first_object->layout_version == 0);
		assert(cache.get(first).get<long long>() == 1);
		assert(first_object->layout_version != cached_version);
		LuaValue second = LuaObject::create();
		second.get<LuaObject*>()->set("key", LuaValue(2LL));
		assert(cache.get(second).get<long long>() == 2);
		assert(first_object->layout_version != second.get<LuaObject*>()->layout_version);
	}
	assert_full_collection(baseline);

	// A field update can rebind its target during the read. Keep the original
	// table alive for __index, then resolve the write from the new binding.
	{
		LuaValue receiver = LuaObject::create();
		LuaValue replacement = LuaObject::create();
		LuaValue meta = LuaObject::create();
		meta.get<LuaObject*>()->set("__index", LuaValue(make_lua_callable(
			[&](const LuaValue* args, size_t count, LuaValueVector& out) {
				assert(count == 2);
				receiver = replacement;
				assert(args[0].get<LuaObject*>() != replacement.get<LuaObject*>());
				out.assign_one(7LL);
			})));
		receiver.get<LuaObject*>()->set_metatable(meta.get<LuaObject*>());
		LuaMemberCache cache("count");
		cache.update_integer<LuaObject::Metamethod::Add>(receiver, 2);
		assert(cache.get(replacement).get<long long>() == 9);
	}
	assert_full_collection(baseline);

	// Empty and two-element tables fit both array slots in the table block.
	// Moving from an inline property to overflow must not disturb the array.
	for (bool literal : {false, true}) {
		LuaValue table = literal ? LuaObject::create({}, {1LL, 2LL}) : LuaObject::create();
		auto* obj = table.get<LuaObject*>();
		auto* slots = obj->array_part.begin();
		assert(static_cast<void*>(slots) == static_cast<void*>(obj + 1));
		obj->set_item(1LL, LuaValue(10LL));
		obj->set_item(2LL, LuaValue(20LL));
		obj->set("first", LuaValue(1LL));
		LuaMemberCache first("first");
		assert(first.get(table).get<long long>() == 1);
		obj->set("second", LuaValue(2LL));
		assert(first.get(table).get<long long>() == 1);
		assert(obj->array_part.begin() == slots);
		obj->table_insert(2, table);
		assert(obj->array_part.begin() != slots);
		assert(obj->get_item(1LL).get<long long>() == 10);
		assert(obj->get_item(2LL).get<LuaObject*>() == obj);
		assert(obj->get_item(3LL).get<long long>() == 20);
	}
	assert_full_collection(baseline);

	// Small arrays keep their slots with the owning object until the array grows.
	{
		LuaValue table = LuaObject::create({}, {1LL, 2LL, 3LL, 4LL, 5LL});
		auto* object = table.get<LuaObject*>();
		auto* original = object->array_part.begin();
		assert(static_cast<const void*>(original) == static_cast<const void*>(object + 1));
		object->table_insert(2, table);
		assert(object->array_part.begin() == original);
		object->array_part.erase(1);
		assert(object->get_item(2LL).get<long long>() == 2);
		object->set_item(9LL, table);
		assert(object->array_part.begin() != original);
		assert(object->get_item(9LL).get<LuaObject*>() == object);
		assert(object->get_item(5LL).get<long long>() == 5);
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

	// The metatable owns the only lookup cache. Replace the sole owner
	// of a cached target and reuse the same lookup site across receivers.
	{
		LuaValue first = LuaObject::create();
		LuaValue second = LuaObject::create();
		LuaValue meta = LuaObject::create();
		auto* mt = meta.get<LuaObject*>();
		first.get<LuaObject*>()->set_metatable(mt);
		second.get<LuaObject*>()->set_metatable(mt);
		LuaMemberCache cache("weight");
		assert(cache.get(first).is_nil() && cache.get(second).is_nil());
		assert(mt->metamethod_cache && !first.get<LuaObject*>()->metamethod_cache);
		assert(!second.get<LuaObject*>()->metamethod_cache);
		mt->set("__index", LuaValue(LuaObject::create({{"weight", 1LL}})));
		assert(cache.get(first).get<long long>() == 1);
		assert(cache.get(second).get<long long>() == 1);
		mt->set("__index", LuaValue(LuaObject::create({{"weight", 2LL}})));
		(void)luax_gc_collect();
		assert(luax_gc_live_count() == baseline + 4);
		assert(cache.get(second).get<long long>() == 2);
		first.get<LuaObject*>()->set("weight", LuaValue(3LL));
		assert(cache.get(first).get<long long>() == 3);
		assert(cache.get(second).get<long long>() == 2);
		mt->set("__index", LuaValue());
		assert(cache.get(second).is_nil());
	}
	assert_full_collection(baseline);

	// Remove both buffered and unbuffered entries between bounded steps.
	{
		std::vector<LuaValue> tables(30);
		for (auto& table : tables) table = LuaObject::create();
		for (size_t i = 0; i < tables.size(); i += 2) {
			tables[i].get<LuaObject*>()->set("self", tables[i]);
			const LuaValue temporary = tables[i];
		}
		for (size_t i = 0; i < tables.size(); i += 3) tables[i] = LuaValue();
		for (int i = 0; i < 10; ++i) (void)luax_gc_step(3);
		assert(luax_gc_live_count() == baseline + 20);
		tables.clear();
		for (int i = 0; i < 10; ++i) (void)luax_gc_step(3);
		assert(luax_gc_live_count() == baseline);
	}

	// Self-referential table.
	{
		LuaValue table = LuaObject::create();
		table.get<LuaObject*>()->set("self", table);
		table = LuaValue();
	}
	assert(luax_gc_live_count() > baseline);
	assert_full_collection(baseline);

	// Releasing an earlier object moves the last registry entry. A full
	// collection must still recognize duplicate edges and an external root.
	{
		LuaValue hole = LuaObject::create();
		LuaValue left = LuaObject::create();
		LuaValue right = LuaObject::create();
		left.get<LuaObject*>()->set("a", right);
		left.get<LuaObject*>()->set("b", right);
		right.get<LuaObject*>()->set("back", left);
		hole = LuaValue();
		right = LuaValue();
		assert(luax_gc_collect() == 0);
		assert(luax_gc_live_count() == baseline + 2);
		left = LuaValue();
		// Only left is buffered. Discover right through both edges.
		assert(luax_gc_step(3) == 2);
	}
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
