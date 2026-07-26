#include "pool_allocator.hpp"

#include <cassert>
#include <cstdint>
#include <thread>
#include <vector>

int main() {
	void* first = LuaObjectPool::allocate(48);
	assert(reinterpret_cast<std::uintptr_t>(first) %
		alignof(std::max_align_t) == 0);
	assert(!LuaObjectPool::is_fallback_allocation(first));
	LuaObjectPool::deallocate(first, 48);

	void* reused = LuaObjectPool::allocate(48);
	assert(reused == first);
	LuaObjectPool::deallocate(reused, 48);

	const auto pages_before = LuaObjectPool::page_count();
	std::vector<void*> blocks;
	blocks.reserve(360);
	for (int index = 0; index < 360; ++index)
		blocks.push_back(LuaObjectPool::allocate(900));
	assert(LuaObjectPool::page_count() >= pages_before + 4);
	for (void* block : blocks) LuaObjectPool::deallocate(block, 900);
	assert(LuaObjectPool::page_count() <= pages_before + 2);

	void* oversized = LuaObjectPool::allocate(4096);
	assert(LuaObjectPool::is_fallback_allocation(oversized));
	LuaObjectPool::deallocate(oversized, 4096);

	void* over_aligned = LuaObjectPool::allocate(64, 128);
	assert(LuaObjectPool::is_fallback_allocation(over_aligned));
	assert(reinterpret_cast<std::uintptr_t>(over_aligned) % 128 == 0);
	LuaObjectPool::deallocate(over_aligned, 64, 128);

	bool foreign_fallback = false;
	std::thread foreign([&] {
		void* pointer = LuaObjectPool::allocate(64);
		foreign_fallback = LuaObjectPool::is_fallback_allocation(pointer);
		LuaObjectPool::deallocate(pointer, 64);
	});
	foreign.join();
	assert(foreign_fallback);

	void* remotely_freed = LuaObjectPool::allocate(80);
	std::thread remote_free([&] {
		LuaObjectPool::deallocate(remotely_freed, 80);
	});
	remote_free.join();
	void* after_remote = LuaObjectPool::allocate(80);
	assert(after_remote == remotely_freed);
	LuaObjectPool::deallocate(after_remote, 80);

	LuaObjectPool::cleanup();
	assert(LuaObjectPool::empty_page_count() == 0);
	LuaObjectPool::shutdown();
	void* shutdown_fallback = LuaObjectPool::allocate(32);
	assert(LuaObjectPool::is_fallback_allocation(shutdown_fallback));
	LuaObjectPool::deallocate(shutdown_fallback, 32);
}
