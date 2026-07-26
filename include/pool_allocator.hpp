#pragma once

#include <cstddef>
#include <new>
#include <type_traits>

#include "alloc_stats.hpp"

// The managed allocator lives in libluax_runtime rather than this header.
// Keeping one process-wide manager is essential when generated code exchanges
// objects with the Lua 5.4 compatibility shim.
class LuaObjectPool {
public:
	static constexpr std::size_t ALIGNMENT = alignof(std::max_align_t);
	static constexpr std::size_t BUCKET_COUNT = 8;
	static constexpr std::size_t BUCKET_SIZES[BUCKET_COUNT] = {
		32, 64, 96, 128, 192, 256, 512, 1024
	};
	static constexpr std::size_t PAGE_BYTES = 64 * 1024;
	static constexpr std::size_t MAX_RETAINED_EMPTY_PAGES = 2;

	[[nodiscard]] static void* allocate(
		std::size_t size, std::size_t alignment = ALIGNMENT);
	static void deallocate(
		void* pointer, std::size_t size = 0,
		std::size_t alignment = ALIGNMENT) noexcept;
	static void cleanup() noexcept;
	static void shutdown() noexcept;

	[[nodiscard]] static bool is_fallback_allocation(
		const void* pointer) noexcept;
	[[nodiscard]] static std::size_t page_count() noexcept;
	[[nodiscard]] static std::size_t empty_page_count() noexcept;
	[[nodiscard]] static std::size_t reserved_bytes() noexcept;
};

template <typename T>
struct PoolAllocator {
	using value_type = T;
	using is_always_equal = std::true_type;

	PoolAllocator() noexcept = default;
	template <typename U>
	PoolAllocator(const PoolAllocator<U>&) noexcept {}

	[[nodiscard]] T* allocate(std::size_t count) {
		if (count > static_cast<std::size_t>(-1) / sizeof(T))
			throw std::bad_alloc();
		return static_cast<T*>(
			LuaObjectPool::allocate(count * sizeof(T), alignof(T)));
	}

	void deallocate(T* pointer, std::size_t count) noexcept {
		LuaObjectPool::deallocate(
			pointer, count * sizeof(T), alignof(T));
	}
};

template <typename T, typename U>
inline bool operator==(
	const PoolAllocator<T>&, const PoolAllocator<U>&) noexcept {
	return true;
}
template <typename T, typename U>
inline bool operator!=(
	const PoolAllocator<T>&, const PoolAllocator<U>&) noexcept {
	return false;
}
