#include "pool_allocator.hpp"

#include "alloc_stats.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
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

constexpr std::uint64_t ALLOCATION_MAGIC = 0x4C756158536C6162ULL;
constexpr std::uint8_t FLAG_SLAB = 1;
constexpr std::uint8_t FLAG_FALLBACK = 2;

struct Page;

struct alignas(std::max_align_t) AllocationHeader {
	std::uint64_t magic{ALLOCATION_MAGIC};
	Page* page{nullptr};
	void* allocation_base{nullptr};
	std::size_t requested_size{0};
	std::size_t allocation_alignment{LuaObjectPool::ALIGNMENT};
	std::uint16_t stats_index{0};
	std::uint8_t flags{0};
	std::uint8_t reserved{0};
};

constexpr std::size_t HEADER_BYTES =
	(sizeof(AllocationHeader) + LuaObjectPool::ALIGNMENT - 1) &
	~(LuaObjectPool::ALIGNMENT - 1);

struct FreeNode {
	FreeNode* next;
};

struct Page {
	Page* next{nullptr};
	void* memory{nullptr};
	std::size_t live{0};
	std::size_t capacity{0};
	std::uint16_t bucket_index{0};
};

struct Bucket {
	FreeNode* free{nullptr};
	Page* pages{nullptr};
	std::size_t empty_pages{0};
};

struct Manager {
	std::array<Bucket, LuaObjectPool::BUCKET_COUNT> buckets;
	std::thread::id owner_thread;
	std::mutex owner_mutex;
	std::mutex remote_mutex;
	std::vector<void*> remote_frees;
	std::atomic<bool> has_remote{false};
	std::atomic<bool> shutdown{false};
};

Manager& manager() {
	// Process-lifetime storage lets late global destructors safely return
	// allocations after luax_cleanup has switched new work to fallback.
	static Manager* state = new Manager();
	return *state;
}

void claim_owner(Manager& state) {
	if (LUA_POOL_LIKELY(state.owner_thread != std::thread::id{})) return;
	std::lock_guard<std::mutex> lock(state.owner_mutex);
	if (state.owner_thread == std::thread::id{})
		state.owner_thread = std::this_thread::get_id();
}

std::size_t bucket_index(std::size_t size) noexcept {
	if (size <= 128) {
		if (size <= 64) return size <= 32 ? 0 : 1;
		return size <= 96 ? 2 : 3;
	}
	if (size <= 256) return size <= 192 ? 4 : 5;
	return size <= 512 ? 6 : 7;
}

AllocationHeader* header_from_payload(void* pointer) noexcept {
	return reinterpret_cast<AllocationHeader*>(
		static_cast<unsigned char*>(pointer) - HEADER_BYTES);
}

const AllocationHeader* header_from_payload(const void* pointer) noexcept {
	return reinterpret_cast<const AllocationHeader*>(
		static_cast<const unsigned char*>(pointer) - HEADER_BYTES);
}

std::size_t align_up(std::size_t value, std::size_t alignment) noexcept {
	return (value + alignment - 1) & ~(alignment - 1);
}

void* allocate_fallback(
	std::size_t size, std::size_t alignment, std::size_t stats_index) {
	const std::size_t effective_alignment =
		std::max(alignment, LuaObjectPool::ALIGNMENT);
	const std::size_t total =
		HEADER_BYTES + size + effective_alignment - 1;
	void* base = ::operator new(
		total, std::align_val_t(effective_alignment));
	const auto start =
		reinterpret_cast<std::uintptr_t>(base) + HEADER_BYTES;
	const auto address = align_up(start, effective_alignment);
	void* payload = reinterpret_cast<void*>(address);
	auto* header = header_from_payload(payload);
	*header = AllocationHeader{};
	header->allocation_base = base;
	header->requested_size = size;
	header->allocation_alignment = effective_alignment;
	header->stats_index = static_cast<std::uint16_t>(stats_index);
	header->flags = FLAG_FALLBACK;
	return payload;
}

void* allocate_page_memory() {
#if defined(__linux__)
	void* memory = mmap(
		nullptr, LuaObjectPool::PAGE_BYTES, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (memory == MAP_FAILED) throw std::bad_alloc();
	return memory;
#else
	return ::operator new(
		LuaObjectPool::PAGE_BYTES,
		std::align_val_t(LuaObjectPool::ALIGNMENT));
#endif
}

void free_page_memory(void* memory) noexcept {
#if defined(__linux__)
	if (memory) (void)munmap(memory, LuaObjectPool::PAGE_BYTES);
#else
	::operator delete(
		memory, std::align_val_t(LuaObjectPool::ALIGNMENT));
#endif
}

void refill(Manager& state, std::size_t index) {
	auto* page = new Page();
	try {
		page->memory = allocate_page_memory();
	} catch (...) {
		delete page;
		throw;
	}
	page->bucket_index = static_cast<std::uint16_t>(index);
	luax_alloc_stats::record_page_allocate(LuaObjectPool::PAGE_BYTES);
	const std::size_t stride = align_up(
		HEADER_BYTES + LuaObjectPool::BUCKET_SIZES[index],
		LuaObjectPool::ALIGNMENT);
	page->capacity = LuaObjectPool::PAGE_BYTES / stride;
	auto& bucket = state.buckets[index];
	page->next = bucket.pages;
	bucket.pages = page;
	++bucket.empty_pages;

	auto* cursor = static_cast<unsigned char*>(page->memory);
	for (std::size_t block = 0; block < page->capacity; ++block) {
		auto* header = reinterpret_cast<AllocationHeader*>(cursor);
		*header = AllocationHeader{};
		header->page = page;
		header->stats_index = static_cast<std::uint16_t>(index);
		header->flags = FLAG_SLAB;
		auto* node = reinterpret_cast<FreeNode*>(cursor + HEADER_BYTES);
		node->next = bucket.free;
		bucket.free = node;
		cursor += stride;
	}
}

void reclaim_page(
	Manager& state, std::size_t index, Page* target) noexcept {
	auto& bucket = state.buckets[index];
	if (!target || target->live != 0) return;

	FreeNode** free_link = &bucket.free;
	while (*free_link) {
		if (header_from_payload(*free_link)->page == target)
			*free_link = (*free_link)->next;
		else
			free_link = &(*free_link)->next;
	}
	Page** page_link = &bucket.pages;
	while (*page_link && *page_link != target)
		page_link = &(*page_link)->next;
	if (*page_link == target) *page_link = target->next;
	if (bucket.empty_pages != 0) --bucket.empty_pages;
	free_page_memory(target->memory);
	luax_alloc_stats::record_page_deallocate();
	delete target;
}

void release_slab(Manager& state, void* pointer) noexcept {
	auto* header = header_from_payload(pointer);
	Page* page = header->page;
	if (!page || page->live == 0) return;
	auto& bucket = state.buckets[page->bucket_index];
	auto* node = static_cast<FreeNode*>(pointer);
	node->next = bucket.free;
	bucket.free = node;
	if (--page->live == 0) {
		++bucket.empty_pages;
		if (bucket.empty_pages >
			LuaObjectPool::MAX_RETAINED_EMPTY_PAGES)
			reclaim_page(state, page->bucket_index, page);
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
	claim_owner(state);

	const bool foreign =
		std::this_thread::get_id() != state.owner_thread;
	if (LUA_POOL_UNLIKELY(
		state.shutdown.load(std::memory_order_acquire) ||
		foreign || alignment > ALIGNMENT ||
		size > BUCKET_SIZES[BUCKET_COUNT - 1])) {
		const auto stats_index =
			size > BUCKET_SIZES[BUCKET_COUNT - 1] ||
			alignment > ALIGNMENT || foreign || state.shutdown.load()
			? BUCKET_COUNT : bucket_index(size);
		luax_alloc_stats::record_size_allocate(stats_index, size);
		return allocate_fallback(size, alignment, stats_index);
	}

	drain_remote_frees(state);
	const std::size_t index = bucket_index(size);
	auto& bucket = state.buckets[index];
	if (!bucket.free) refill(state, index);

	FreeNode* node = bucket.free;
	bucket.free = node->next;
	auto* header = header_from_payload(node);
	header->requested_size = size;
	header->flags = FLAG_SLAB;
	if (header->page->live++ == 0) --bucket.empty_pages;
	luax_alloc_stats::record_size_allocate(index, size);
	return node;
}

void LuaObjectPool::deallocate(
	void* pointer, std::size_t size, std::size_t alignment) noexcept {
	if (!pointer) return;
	auto* header = header_from_payload(pointer);
	if (LUA_POOL_UNLIKELY(header->magic != ALLOCATION_MAGIC)) {
		// Foreign memory should never normally reach the managed allocator,
		// but sized global fallback keeps teardown defensive.
		if (alignment > ALIGNMENT)
			::operator delete(pointer, std::align_val_t(alignment));
		else
			::operator delete(pointer);
		return;
	}

	(void)size;
	luax_alloc_stats::record_size_deallocate(header->stats_index);
	if (header->flags == FLAG_FALLBACK) {
		const auto stored_alignment = header->allocation_alignment;
		void* base = header->allocation_base;
		header->magic = 0;
		::operator delete(base, std::align_val_t(stored_alignment));
		return;
	}

	auto& state = manager();
	if (LUA_POOL_UNLIKELY(
		std::this_thread::get_id() != state.owner_thread)) {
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
	auto& state = manager();
	if (state.owner_thread != std::this_thread::get_id()) return;
	drain_remote_frees(state);
	for (std::size_t index = 0; index < BUCKET_COUNT; ++index) {
		auto& bucket = state.buckets[index];
		Page* page = bucket.pages;
		while (page) {
			Page* next = page->next;
			if (page->live == 0)
				reclaim_page(state, index, page);
			page = next;
		}
	}
}

void LuaObjectPool::shutdown() noexcept {
	auto& state = manager();
	if (state.owner_thread == std::this_thread::get_id()) cleanup();
	state.shutdown.store(true, std::memory_order_release);
}

bool LuaObjectPool::is_fallback_allocation(
	const void* pointer) noexcept {
	if (!pointer) return false;
	const auto* header = header_from_payload(pointer);
	return header->magic == ALLOCATION_MAGIC &&
		header->flags == FLAG_FALLBACK;
}

std::size_t LuaObjectPool::page_count() noexcept {
	auto& state = manager();
	std::size_t count = 0;
	for (const auto& bucket : state.buckets)
		for (auto* page = bucket.pages; page; page = page->next)
			++count;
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
	return page_count() * PAGE_BYTES;
}
