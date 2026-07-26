#pragma once

#include <cstddef>

enum class LuaAllocObjectType : unsigned char {
	Table,
	String,
	Callable,
	ClosureEnvironment,
	Coroutine,
	Userdata,
	Count
};

#if defined(LUAX_ALLOC_STATS)

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace luax_alloc_stats {

constexpr std::size_t SIZE_CLASS_COUNT = 9;

struct Counter {
	std::atomic<std::uint64_t> allocations{0};
	std::atomic<std::uint64_t> deallocations{0};
	std::atomic<std::uint64_t> live{0};
	std::atomic<std::uint64_t> peak{0};
	std::atomic<std::uint64_t> requested_bytes{0};
};

struct State {
	std::array<Counter, static_cast<std::size_t>(LuaAllocObjectType::Count)> objects;
	std::array<Counter, SIZE_CLASS_COUNT> size_classes;
	Counter pages;
};

inline State& state() {
	// Deliberately process-lifetime storage: the exit reporter may run after other
	// runtime globals and thread-local pools have been destroyed.
	static State* value = new State();
	return *value;
}

inline void update_peak(std::atomic<std::uint64_t>& peak, std::uint64_t value) {
	auto previous = peak.load(std::memory_order_relaxed);
	while (previous < value &&
	       !peak.compare_exchange_weak(previous, value, std::memory_order_relaxed)) {}
}

inline void record_allocate(Counter& counter, std::size_t bytes) {
	counter.allocations.fetch_add(1, std::memory_order_relaxed);
	counter.requested_bytes.fetch_add(bytes, std::memory_order_relaxed);
	auto live = counter.live.fetch_add(1, std::memory_order_relaxed) + 1;
	update_peak(counter.peak, live);
}

inline void record_deallocate(Counter& counter) {
	counter.deallocations.fetch_add(1, std::memory_order_relaxed);
	counter.live.fetch_sub(1, std::memory_order_relaxed);
}

inline const char* object_name(std::size_t index) {
	static constexpr const char* names[] = {
		"table", "string", "callable", "closure_environment", "coroutine", "userdata"
	};
	return names[index];
}

inline void dump(std::FILE* output = stderr) {
	auto& stats = state();
	for (std::size_t i = 0; i < stats.objects.size(); ++i) {
		auto& value = stats.objects[i];
		std::fprintf(output,
			"LUAX_ALLOC_STATS object=%s allocations=%llu deallocations=%llu live=%llu peak=%llu requested_bytes=%llu\n",
			object_name(i),
			static_cast<unsigned long long>(value.allocations.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(value.deallocations.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(value.live.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(value.peak.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(value.requested_bytes.load(std::memory_order_relaxed)));
	}

	static constexpr std::size_t class_bytes[SIZE_CLASS_COUNT] = {
		32, 64, 96, 128, 192, 256, 512, 1024, 0
	};
	for (std::size_t i = 0; i < stats.size_classes.size(); ++i) {
		auto& value = stats.size_classes[i];
		const char* kind = i + 1 == SIZE_CLASS_COUNT ? "fallback" : "bucket";
		std::fprintf(output,
			"LUAX_ALLOC_STATS size_class=%s class_bytes=%zu allocations=%llu deallocations=%llu live=%llu peak=%llu requested_bytes=%llu\n",
			kind, class_bytes[i],
			static_cast<unsigned long long>(value.allocations.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(value.deallocations.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(value.live.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(value.peak.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(value.requested_bytes.load(std::memory_order_relaxed)));
	}
	auto& pages = stats.pages;
	std::fprintf(output,
		"LUAX_ALLOC_STATS pages page_bytes=65536 allocations=%llu deallocations=%llu live=%llu peak=%llu requested_bytes=%llu\n",
		static_cast<unsigned long long>(pages.allocations.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(pages.deallocations.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(pages.live.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(pages.peak.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(pages.requested_bytes.load(std::memory_order_relaxed)));
}

struct ExitReporter {
	~ExitReporter() { dump(); }
};

inline void ensure_exit_reporter() {
	static ExitReporter reporter;
	(void)reporter;
}

inline void record_size_allocate(std::size_t size_class, std::size_t requested_bytes) {
	ensure_exit_reporter();
	record_allocate(state().size_classes[size_class], requested_bytes);
}

inline void record_size_deallocate(std::size_t size_class) {
	record_deallocate(state().size_classes[size_class]);
}

inline void record_object_allocate(LuaAllocObjectType type, std::size_t requested_bytes) {
	ensure_exit_reporter();
	record_allocate(state().objects[static_cast<std::size_t>(type)], requested_bytes);
}

inline void record_object_deallocate(LuaAllocObjectType type) {
	record_deallocate(state().objects[static_cast<std::size_t>(type)]);
}

inline void record_page_allocate(std::size_t bytes) {
	ensure_exit_reporter();
	record_allocate(state().pages, bytes);
}

inline void record_page_deallocate() {
	record_deallocate(state().pages);
}

} // namespace luax_alloc_stats

#else

namespace luax_alloc_stats {

inline void record_size_allocate(std::size_t, std::size_t) {}
inline void record_size_deallocate(std::size_t) {}
inline void record_object_allocate(LuaAllocObjectType, std::size_t) {}
inline void record_object_deallocate(LuaAllocObjectType) {}
inline void record_page_allocate(std::size_t) {}
inline void record_page_deallocate() {}

} // namespace luax_alloc_stats

#endif
