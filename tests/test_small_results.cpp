#define LUAX_ALLOC_STATS 1
#include "lua_value.hpp"

#include <cassert>

int main() {
	auto& size_classes = luax_alloc_stats::state().size_classes;
	auto allocation_count = [&]() {
		std::uint64_t total = 0;
		for (auto& counter : size_classes) {
			total += counter.allocations.load(std::memory_order_relaxed);
		}
		return total;
	};

	LuaSmallResults results;
	const auto empty_allocations = allocation_count();
	results.assign({LuaValue(1LL), LuaValue(2LL), LuaValue(3LL), LuaValue(4LL)});
	assert(results.size() == 4);
	assert(allocation_count() == empty_allocations);

	results.push_back(LuaValue(5LL));
	assert(results.size() == 5);
	assert(results[0].get<long long>() == 1);
	assert(results[4].get<long long>() == 5);
	assert(allocation_count() > empty_allocations);

	LuaSmallResults moved = std::move(results);
	assert(moved.size() == 5 && results.empty());
	moved.erase(moved.begin());
	assert(moved.size() == 4 && moved.front().get<long long>() == 2);
	moved.clear();
	moved.assign(3, LuaValue(9LL));
	assert(moved.size() == 3 && moved.back().get<long long>() == 9);
	moved.insert(moved.begin() + 1, 2, LuaValue(4LL));
	assert(moved.size() == 5 && moved[1].get<long long>() == 4);
	moved.erase(moved.begin() + 1, moved.begin() + 3);
	assert(moved.size() == 3);
	LuaSmallResults constructed(2, LuaValue(6LL));
	constructed.swap(moved);
	assert(constructed.size() == 3 && moved.size() == 2);
	const auto allocations_before_single = allocation_count();
	constructed.assign(1, constructed.back());
	assert(constructed.size() == 1 && constructed.front().get<long long>() == 9);
	assert(allocation_count() == allocations_before_single);
	return 0;
}
