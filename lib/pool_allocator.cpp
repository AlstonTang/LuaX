#include "pool_allocator.hpp"

#include "alloc_stats.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#if defined(__linux__)
#include <sys/mman.h>
#endif

namespace {

#if defined(__GNUC__) || defined(__clang__)
#define LUA_POOL_LIKELY(x) __builtin_expect(!!(x), 1)
#define LUA_POOL_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define LUA_POOL_LIKELY(x) (x)
#define LUA_POOL_UNLIKELY(x) (x)
#endif

// All slab payloads are aligned to ALIGNMENT but offset by ALIGNMENT
// from a double-aligned address. Fallback allocations are double-aligned.
// The distinction survives an unsized delete, including on a remote thread.
constexpr size_t FALLBACK_ALIGNMENT = 2 * LuaObjectPool::ALIGNMENT;
constexpr size_t PAGE_BYTES = LuaObjectPool::PAGE_BYTES;
static_assert((PAGE_BYTES & (PAGE_BYTES - 1)) == 0);
static_assert([] {
	for (auto size : LuaObjectPool::BUCKET_SIZES)
		if (size % FALLBACK_ALIGNMENT != 0) return false;
	return true;
}());

bool is_fallback(const void* pointer) noexcept {
	return reinterpret_cast<std::uintptr_t>(pointer) % FALLBACK_ALIGNMENT == 0;
}

struct FreeNode {
	FreeNode* next;
};

struct Page {
	Page* next_available{nullptr};
	Page* previous_available{nullptr};
	unsigned char* next_block{nullptr};
	FreeNode* free{nullptr};
	std::size_t live{0};
	std::size_t capacity{0};
	std::size_t stride{0};
	std::uint16_t bucket_index{0};
};

struct Bucket {
	Page* available{nullptr};
	std::size_t pages{0};
	std::size_t empty_pages{0};
};

struct Manager {
	std::array<Bucket, LuaObjectPool::BUCKET_COUNT> buckets;
#if defined(__linux__)
	std::array<std::uintptr_t, 32> retired_pages;
	std::size_t retired_count{0};
#endif
	std::atomic_flag owner_claimed{};
	std::mutex remote_mutex;
	std::vector<void*> remote_frees;
	std::atomic<bool> has_remote{false};
	std::atomic<bool> shutdown{false};
};

thread_local bool pool_owner = false;

Manager& manager() {
	// Process-lifetime storage lets late global destructors safely return
	// allocations after luax_cleanup has switched new work to fallback.
	static Manager* state = new Manager();
	return *state;
}

bool owns_pool(Manager& state) noexcept {
	if (LUA_POOL_LIKELY(pool_owner)) return true;
	if (!state.owner_claimed.test(std::memory_order_relaxed))
		pool_owner = !state.owner_claimed.test_and_set(std::memory_order_relaxed);
	return pool_owner;
}

std::size_t bucket_index(std::size_t size) noexcept {
	if (size <= 128) {
		if (size <= 64) return size <= 32 ? 0 : 1;
		return size <= 96 ? 2 : 3;
	}
	if (size <= 256) return size <= 192 ? 4 : 5;
	return size <= 512 ? 6 : 7;
}

Page* page_of(void* pointer) noexcept {
	const auto address = reinterpret_cast<std::uintptr_t>(pointer);
	return reinterpret_cast<Page*>(address & ~(PAGE_BYTES - 1));
}

void* allocate_fallback(std::size_t size, std::size_t alignment) {
	alignment = std::max(alignment, FALLBACK_ALIGNMENT);
	if (size > SIZE_MAX - alignment) throw std::bad_alloc();
	auto* base = static_cast<unsigned char*>(
		::operator new(alignment + size, std::align_val_t(alignment)));
	auto* payload = base + alignment;
	new (payload - sizeof(size_t)) size_t(alignment);
	return payload;
}

void* allocate_page_memory([[maybe_unused]] Manager& state) {
#if defined(__linux__)
	if (state.retired_count != 0) {
		return reinterpret_cast<void*>(state.retired_pages[--state.retired_count]);
	}
	// Map a small batch and trim the ends to a slab boundary. Unused
	// pages share the same bounded reserve as reclaimed slabs.
	constexpr size_t batch = 8;
	constexpr size_t bytes = (batch + 1) * PAGE_BYTES;
	void* memory = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (memory == MAP_FAILED) throw std::bad_alloc();
	const auto raw = reinterpret_cast<std::uintptr_t>(memory);
	const auto start = (raw + PAGE_BYTES - 1) & ~(PAGE_BYTES - 1);
	const auto end = start + batch * PAGE_BYTES;
	if (start != raw) (void)munmap(memory, start - raw);
	(void)munmap(reinterpret_cast<void*>(end), raw + bytes - end);
	for (size_t i = batch - 1; i > 0; --i)
		state.retired_pages[state.retired_count++] = start + i * PAGE_BYTES;
	return reinterpret_cast<void*>(start);
#else
	return ::operator new(PAGE_BYTES, std::align_val_t(PAGE_BYTES));
#endif
}

void flush_retired_pages([[maybe_unused]] Manager& state) noexcept {
#if defined(__linux__)
	auto* page = state.retired_pages.data();
	auto* end = page + state.retired_count;
	std::sort(page, end);
	while (page != end) {
		const auto start = *page++;
		auto limit = start + LuaObjectPool::PAGE_BYTES;
		while (page != end && *page == limit) {
			++page;
			limit += LuaObjectPool::PAGE_BYTES;
		}
		(void)munmap(reinterpret_cast<void*>(start), limit - start);
	}
	state.retired_count = 0;
#endif
}

void release_page_memory([[maybe_unused]] Manager& state, void* memory) noexcept {
#if defined(__linux__)
	// A bounded set of empty mappings can be reused by any size class. Return
	// adjacent ranges to the OS together when the batch fills or on cleanup.
	if (!state.shutdown.load(std::memory_order_relaxed)) {
		state.retired_pages[state.retired_count++] = reinterpret_cast<std::uintptr_t>(memory);
		if (state.retired_count == state.retired_pages.size()) flush_retired_pages(state);
		return;
	}
	(void)munmap(memory, LuaObjectPool::PAGE_BYTES);
#else
	::operator delete(
		memory, std::align_val_t(PAGE_BYTES));
#endif
}

void add_available(Bucket& bucket, Page* page) noexcept {
	page->previous_available = nullptr;
	page->next_available = bucket.available;
	if (bucket.available) bucket.available->previous_available = page;
	bucket.available = page;
}

void remove_available(Bucket& bucket, Page* page) noexcept {
	if (page->previous_available) page->previous_available->next_available = page->next_available;
	else bucket.available = page->next_available;
	if (page->next_available) page->next_available->previous_available = page->previous_available;
}

Page* refill(Manager& state, Bucket& bucket, std::size_t index) {
	constexpr size_t first = ((sizeof(Page) + FALLBACK_ALIGNMENT - 1) /
		FALLBACK_ALIGNMENT) * FALLBACK_ALIGNMENT + LuaObjectPool::ALIGNMENT;
	auto* page = new (allocate_page_memory(state)) Page();
	page->bucket_index = static_cast<std::uint16_t>(index);
	page->stride = LuaObjectPool::BUCKET_SIZES[index];
	page->capacity = (PAGE_BYTES - first) / page->stride;
	page->next_block = reinterpret_cast<unsigned char*>(page) + first;
	luax_alloc_stats::record_page_allocate(LuaObjectPool::PAGE_BYTES);
	add_available(bucket, page);
	++bucket.pages;
	++bucket.empty_pages;
	return page;
}

// Free blocks belong to their page, so reclaiming an empty page takes one
// unlink even when other pages in the bucket are heavily fragmented.
void reclaim_page(Manager& state, Bucket& bucket, Page* page) noexcept {
	remove_available(bucket, page);
	--bucket.pages;
	--bucket.empty_pages;
	page->~Page();
	release_page_memory(state, page);
	luax_alloc_stats::record_page_deallocate();
}

void release_slab(Manager& state, void* pointer) noexcept {
	Page* page = page_of(pointer);
	if (!page || page->live == 0) return;
	auto& bucket = state.buckets[page->bucket_index];
	if (page->live == page->capacity) add_available(bucket, page);
	auto* node = static_cast<FreeNode*>(pointer);
	node->next = page->free;
	page->free = node;
	if (--page->live == 0) {
		++bucket.empty_pages;
		if (bucket.empty_pages >
			LuaObjectPool::MAX_RETAINED_EMPTY_PAGES)
			reclaim_page(state, bucket, page);
	}
}

void drain_remote_frees(Manager& state) noexcept {
	if (!state.has_remote.load(std::memory_order_acquire)) return;
	std::vector<void*> pending;
	try {
		std::lock_guard<std::mutex> lock(state.remote_mutex);
		pending.swap(state.remote_frees);
		state.has_remote.store(false, std::memory_order_release);
	} catch (...) {
		return;
	}
	for (void* pointer : pending) release_slab(state, pointer);
}

} // namespace

void* LuaObjectPool::allocate(
	std::size_t size, std::size_t alignment) {
	if (size == 0) size = 1;
	auto& state = manager();
	const bool foreign = !owns_pool(state);
	if (LUA_POOL_UNLIKELY(
		state.shutdown.load(std::memory_order_acquire) ||
		foreign || alignment > ALIGNMENT ||
		size > BUCKET_SIZES[BUCKET_COUNT - 1])) {
		luax_alloc_stats::record_size_allocate(BUCKET_COUNT, size);
		return allocate_fallback(size, alignment);
	}

	drain_remote_frees(state);
	const std::size_t index = bucket_index(size);
	auto& bucket = state.buckets[index];
	auto* page = bucket.available;
	if (!page) page = refill(state, bucket, index);

	void* payload;
	if (auto* node = page->free) {
		page->free = node->next;
		payload = node;
	} else {
		payload = page->next_block;
		page->next_block += page->stride;
	}
	if (page->live++ == 0) --bucket.empty_pages;
	if (page->live == page->capacity) remove_available(bucket, page);
	luax_alloc_stats::record_size_allocate(index, size);
	return payload;
}

void LuaObjectPool::deallocate(
	void* pointer, std::size_t, std::size_t) noexcept {
	if (!pointer) return;
	if (LUA_POOL_UNLIKELY(is_fallback(pointer))) {
		luax_alloc_stats::record_size_deallocate(BUCKET_COUNT);
		auto* payload = static_cast<unsigned char*>(pointer);
		const auto stored_alignment = *reinterpret_cast<const size_t*>(payload - sizeof(size_t));
		::operator delete(payload - stored_alignment, std::align_val_t(stored_alignment));
		return;
	}
	luax_alloc_stats::record_size_deallocate(page_of(pointer)->bucket_index);
	auto& state = manager();
	if (LUA_POOL_UNLIKELY(!pool_owner)) {
		try {
			std::lock_guard<std::mutex> lock(state.remote_mutex);
			state.remote_frees.push_back(pointer);
			state.has_remote.store(true, std::memory_order_release);
		} catch (...) {
			// The page remains valid and can be reclaimed at process exit.
		}
		return;
	}
	release_slab(state, pointer);
}

void LuaObjectPool::cleanup() noexcept {
	if (!pool_owner) return;
	auto& state = manager();
	drain_remote_frees(state);
	for (auto& bucket : state.buckets) {
		Page* page = bucket.available;
		while (page) {
			Page* next = page->next_available;
			if (page->live == 0) reclaim_page(state, bucket, page);
			page = next;
		}
	}
	flush_retired_pages(state);
}

void LuaObjectPool::shutdown() noexcept {
	auto& state = manager();
	if (pool_owner) cleanup();
	state.shutdown.store(true, std::memory_order_release);
}

bool LuaObjectPool::is_fallback_allocation(
	const void* pointer) noexcept {
	return pointer && is_fallback(pointer);
}

std::size_t LuaObjectPool::page_count() noexcept {
	auto& state = manager();
	std::size_t count = 0;
	for (const auto& bucket : state.buckets)
		count += bucket.pages;
	return count;
}

std::size_t LuaObjectPool::empty_page_count() noexcept {
	auto& state = manager();
	std::size_t count = 0;
	for (const auto& bucket : state.buckets)
		count += bucket.empty_pages;
	return count;
}

std::size_t LuaObjectPool::reserved_bytes() noexcept {
	std::size_t pages = page_count();
#if defined(__linux__)
	pages += manager().retired_count;
#endif
	return pages * PAGE_BYTES;
}
