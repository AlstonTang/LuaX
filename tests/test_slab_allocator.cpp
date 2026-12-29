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
	blocks.reserve(2500);
	for (std::size_t index = 0; index < 2500; ++index) {
		void* block = LuaObjectPool::allocate(900);
		*static_cast<std::size_t*>(block) = index;
		blocks.push_back(block);
	}
	assert(LuaObjectPool::page_count() >= pages_before + 32);
	// Make every page available, then reclaim pages out of list order.
	for (std::size_t index = 0; index < blocks.size(); index += 2)
		LuaObjectPool::deallocate(blocks[index], 900);
	LuaObjectPool::cleanup();
	for (std::size_t index = 1; index < blocks.size(); index += 2) {
		assert(*static_cast<std::size_t*>(blocks[index]) == index);
		LuaObjectPool::deallocate(blocks[index], 900);
	}
	assert(LuaObjectPool::page_count() <= pages_before + 2);

	// Fill more than one page per class and use the entire payload.
	// Unsized frees must still identify the owning page and bucket.
	for (auto size : LuaObjectPool::BUCKET_SIZES) {
		blocks.clear();
		for (std::size_t i = 0; i <= LuaObjectPool::PAGE_BYTES / size; ++i) {
			auto* data = static_cast<unsigned char*>(LuaObjectPool::allocate(size));
			assert(reinterpret_cast<std::uintptr_t>(data) % LuaObjectPool::ALIGNMENT == 0);
			assert(!LuaObjectPool::is_fallback_allocation(data));
			data[size - 1] = static_cast<unsigned char>(i);
			blocks.push_back(data);
		}
		for (std::size_t i = 0; i < blocks.size(); ++i) {
			assert(static_cast<unsigned char*>(blocks[i])[size - 1] == static_cast<unsigned char>(i));
			LuaObjectPool::deallocate(blocks[i]);
		}
	}

	void* oversized = LuaObjectPool::allocate(4096);
	assert(LuaObjectPool::is_fallback_allocation(oversized));
	LuaObjectPool::deallocate(oversized, 4096);

	void* over_aligned = LuaObjectPool::allocate(64, 128);
	assert(LuaObjectPool::is_fallback_allocation(over_aligned));
	assert(reinterpret_cast<std::uintptr_t>(over_aligned) % 128 == 0);
	// Deallocation must recover the alignment even for an unsized free.
	static_cast<unsigned char*>(over_aligned)[63] = 1;
	LuaObjectPool::deallocate(over_aligned);

	bool rejected_overflow = false;
	try {
		(void)LuaObjectPool::allocate(SIZE_MAX, 128);
	} catch (const std::bad_alloc&) {
		rejected_overflow = true;
	}
	assert(rejected_overflow);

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
	assert(LuaObjectPool::reserved_bytes() == LuaObjectPool::page_count() * LuaObjectPool::PAGE_BYTES);
	LuaObjectPool::shutdown();
	void* shutdown_fallback = LuaObjectPool::allocate(32);
	assert(LuaObjectPool::is_fallback_allocation(shutdown_fallback));
	LuaObjectPool::deallocate(shutdown_fallback, 32);
}
