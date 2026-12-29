#include "lua_object.hpp"
#include <iostream>
#include <cmath>
#include <sstream>
#include <variant>
#include <algorithm>
#include <iomanip>
#include <limits>
#include <charconv>
#include <deque>
#include <memory_resource>
#include "coroutine.hpp" // Ensure full definition of LuaCoroutine is available
#include <mutex>
#include <unordered_map>
#include <unordered_set>

void luax_capi_shutdown() noexcept;

static constexpr uint64_t LAYOUT_VERSION_BLOCK_SIZE = 4096;
static std::atomic<uint64_t> next_layout_version_block{LAYOUT_VERSION_BLOCK_SIZE};

static uint64_t next_layout_version() noexcept {
	thread_local uint64_t next = 0;
	if ((next & (LAYOUT_VERSION_BLOCK_SIZE - 1)) == 0) [[unlikely]]
		next = next_layout_version_block.fetch_add(LAYOUT_VERSION_BLOCK_SIZE, std::memory_order_relaxed);
	return next++;
}

void LuaRefCounted::release_slow(std::uint32_t remaining) const {
	if ((remaining & REF_COUNT_MASK) == 0) {
		delete this;
	} else {
		luax_gc_buffer(const_cast<LuaRefCounted*>(this));
	}
}

struct LuaGCState {
	struct Entry {
		LuaRefCounted* object;
		std::uint32_t candidate_index{LuaRefCounted::GC_UNREGISTERED};
	};

	std::mutex mutex;
	// Each object stores its index so removal can swap in the last entry.
	std::vector<Entry> objects;
	std::vector<LuaRefCounted*> candidates;
	std::size_t allocated_bytes{0};
	bool running{true};
	bool collecting{false};

	static std::size_t registry_index(const LuaRefCounted* object) noexcept {
		return object->gc_registry_index_;
	}

	void buffer(LuaRefCounted* object) {
		if (object->gc_is_buffered()) return;
		const auto index = candidates.size();
		candidates.push_back(object);
		objects[object->gc_registry_index_].candidate_index = static_cast<std::uint32_t>(index);
		object->gc_set_buffered(true);
	}

	void unbuffer(LuaRefCounted* object) noexcept {
		auto& entry = objects[object->gc_registry_index_];
		const auto index = entry.candidate_index;
		if (index == LuaRefCounted::GC_UNREGISTERED) return;
		auto* last = candidates.back();
		candidates[index] = last;
		objects[last->gc_registry_index_].candidate_index = index;
		candidates.pop_back();
		entry.candidate_index = LuaRefCounted::GC_UNREGISTERED;
		object->gc_set_buffered(false);
	}

	void clear_candidates() noexcept {
		for (auto* object : candidates) {
			objects[object->gc_registry_index_].candidate_index = LuaRefCounted::GC_UNREGISTERED;
			object->gc_set_buffered(false);
		}
		candidates.clear();
	}
};

namespace {

LuaGCState& gc_state() {
	static LuaGCState state;
	return state;
}

template <typename Lookup>
std::size_t collect_nodes(const std::vector<LuaRefCounted*>& nodes, Lookup index_of) {
	if (nodes.empty()) return 0;

	struct NodeInfo {
		std::size_t edge_end{0};
		int incoming{0};
		bool reachable{false};
	};
	std::vector<NodeInfo> info(nodes.size());
	std::vector<std::size_t> edges;
	edges.reserve(nodes.size());
	struct TraceContext {
		const Lookup& index_of;
		std::vector<std::size_t>& edges;
		std::vector<NodeInfo>& info;
	} context{index_of, edges, info};
	for (std::size_t source = 0; source < nodes.size(); ++source) {
		nodes[source]->gc_trace([](LuaRefCounted* target, void* opaque) {
			if (!target) return;
			auto& context = *static_cast<TraceContext*>(opaque);
			const auto index = context.index_of(target);
			if (index >= context.info.size()) return;
			context.edges.push_back(index);
			++context.info[index].incoming;
		}, &context);
		info[source].edge_end = edges.size();
	}

	std::vector<std::size_t> work;
	for (std::size_t index = 0; index < nodes.size(); ++index) {
		const int references = nodes[index]->get_ref_count();
		// A zero-count registered object is owned through a raw construction or
		// embedding pointer. It is not a candidate until it has participated in
		// retained container edges and later received a nonzero decrement.
		if (references == 0 || references > info[index].incoming) {
			info[index].reachable = true;
			work.push_back(index);
		}
	}
	while (!work.empty()) {
		const auto source = work.back();
		work.pop_back();
		const auto begin = source == 0 ? 0 : info[source - 1].edge_end;
		for (auto edge = begin; edge < info[source].edge_end; ++edge) {
			const auto target = edges[edge];
			if (info[target].reachable) continue;
			info[target].reachable = true;
			work.push_back(target);
		}
	}

	std::vector<LuaRefCounted*> white;
	for (std::size_t index = 0; index < nodes.size(); ++index) {
		if (!info[index].reachable) white.push_back(nodes[index]);
	}
	if (white.empty()) return 0;

	// Collector holds prevent an early edge clear from deleting another white
	// object before every member of the trial-deletion set has been detached.
	for (auto* object : white) object->retain();
	for (auto* object : white) object->gc_clear();
	for (auto* object : white) object->release();
	return white.size();
}

} // namespace

void luax_gc_register(LuaRefCounted* object) {
	if (!object) return;
	auto& state = gc_state();
	std::lock_guard<std::mutex> lock(state.mutex);
	if (object->gc_is_registered()) return;
	const auto index = state.objects.size();
	if (index >= LuaRefCounted::GC_UNREGISTERED) throw std::length_error("LuaX object registry is full");
	state.objects.push_back({object});
	object->gc_registry_index_ = static_cast<std::uint32_t>(index);
	object->gc_set_buffered(false);
}

void luax_gc_unregister(LuaRefCounted* object) noexcept {
	if (!object || !object->gc_is_registered()) return;
	try {
		auto& state = gc_state();
		std::lock_guard<std::mutex> lock(state.mutex);
		if (object->gc_is_buffered()) state.unbuffer(object);
		const auto last = state.objects.back();
		state.objects[object->gc_registry_index_] = last;
		last.object->gc_registry_index_ = object->gc_registry_index_;
		state.objects.pop_back();
		object->gc_registry_index_ = LuaRefCounted::GC_UNREGISTERED;
		object->gc_set_buffered(true);
	} catch (...) {
		// Destructors must not throw. A process that cannot lock the collector
		// during teardown is already unable to perform useful collection work.
	}
}

void luax_gc_buffer(LuaRefCounted* object) noexcept {
	if (!object) return;
	try {
		auto& state = gc_state();
		std::lock_guard<std::mutex> lock(state.mutex);
		if (!state.collecting && state.running && object->gc_is_registered()) {
			state.buffer(object);
		}
	} catch (...) {
		// Candidate buffering is opportunistic; immediate reference-counted
		// reclamation remains correct if allocation of the buffer fails.
	}
}

void luax_gc_allocation_checkpoint(std::size_t bytes) {
	constexpr std::size_t ALLOCATION_THRESHOLD = 1024 * 1024;
	constexpr std::size_t ALLOCATION_BATCH = 16 * 1024;
	thread_local std::size_t pending_bytes = 0;
	// Charge small allocations together to keep the collector mutex off the
	// allocation fast path. Each allocating thread can defer under one batch.
	if (bytes < ALLOCATION_BATCH - pending_bytes) {
		pending_bytes += bytes;
		return;
	}
	bool run_step = false;
	{
		auto& state = gc_state();
		std::lock_guard<std::mutex> lock(state.mutex);
		state.allocated_bytes += bytes + pending_bytes;
		pending_bytes = 0;
		if (state.running && !state.collecting &&
			state.allocated_bytes >= ALLOCATION_THRESHOLD) {
			state.allocated_bytes = 0;
			run_step = true;
		}
	}
	if (run_step) (void)luax_gc_step(64);
}

std::size_t luax_gc_collect() {
	auto& state = gc_state();
	std::vector<LuaRefCounted*> nodes;
	{
		std::lock_guard<std::mutex> lock(state.mutex);
		if (state.collecting) return 0;
		nodes.reserve(state.objects.size());
		for (const auto& entry : state.objects) nodes.push_back(entry.object);
		state.collecting = true;
		state.clear_candidates();
	}

	std::size_t collected = 0;
	try {
		// Full snapshots retain registry order. Validate identity before
		// following an edge, including edges to unregistered objects.
		collected = collect_nodes(nodes, [&nodes](LuaRefCounted* target) {
			const auto index = LuaGCState::registry_index(target);
			return index < nodes.size() && nodes[index] == target ? index : nodes.size();
		});
	} catch (...) {
		std::lock_guard<std::mutex> lock(state.mutex);
		state.collecting = false;
		throw;
	}
	{
		std::lock_guard<std::mutex> lock(state.mutex);
		state.collecting = false;
	}
	return collected;
}

std::size_t luax_gc_step(std::size_t budget) {
	if (budget == 0) return 0;
	auto& state = gc_state();
	std::vector<LuaRefCounted*> nodes;
	{
		std::lock_guard<std::mutex> lock(state.mutex);
		if (!state.running || state.collecting || state.candidates.empty()) return 0;
		const auto count = std::min(budget, state.candidates.size());
		nodes.assign(state.candidates.begin(), state.candidates.begin() + count);
		state.collecting = true;
		for (auto* seed : nodes) state.unbuffer(seed);
	}

	std::size_t collected = 0;
	try {
		// Reuse the discovery map for trial deletion. Give small collections
		// a stack buffer and allow larger maps to spill to the heap.
		alignas(std::max_align_t) std::byte storage[4096];
		std::pmr::monotonic_buffer_resource memory(storage, sizeof(storage));
		std::pmr::unordered_map<LuaRefCounted*, std::size_t> indices(&memory);
		indices.reserve(nodes.size());
		for (std::size_t i = 0; i < nodes.size(); ++i) indices.emplace(nodes[i], i);
		struct StepContext {
			decltype(indices)& seen;
			std::vector<LuaRefCounted*>& nodes;
			std::size_t budget;
		} context{indices, nodes, budget};
		for (std::size_t cursor = 0; cursor < nodes.size() && nodes.size() < budget; ++cursor) {
			nodes[cursor]->gc_trace([](LuaRefCounted* target, void* opaque) {
				auto& ctx = *static_cast<StepContext*>(opaque);
				if (!target || ctx.nodes.size() >= ctx.budget || !target->gc_is_registered()) return;
				if (ctx.seen.try_emplace(target, ctx.nodes.size()).second) ctx.nodes.push_back(target);
			}, &context);
		}
		collected = collect_nodes(nodes, [&](LuaRefCounted* target) {
			const auto found = indices.find(target);
			return found == indices.end() ? nodes.size() : found->second;
		});
	} catch (...) {
		std::lock_guard<std::mutex> lock(state.mutex);
		state.collecting = false;
		throw;
	}
	{
		std::lock_guard<std::mutex> lock(state.mutex);
		state.collecting = false;
	}
	return collected;
}

std::size_t luax_gc_live_count() noexcept {
	try {
		auto& state = gc_state();
		std::lock_guard<std::mutex> lock(state.mutex);
		return state.objects.size();
	} catch (...) {
		return 0;
	}
}

bool luax_gc_is_running() noexcept {
	try {
		auto& state = gc_state();
		std::lock_guard<std::mutex> lock(state.mutex);
		return state.running;
	} catch (...) {
		return false;
	}
}

void luax_gc_set_running(bool enabled) noexcept {
	try {
		auto& state = gc_state();
		std::lock_guard<std::mutex> lock(state.mutex);
		state.running = enabled;
	} catch (...) {
	}
}

void luax_gc_visit_value(
	const LuaValue& value, LuaGCVisitor visitor, void* context) {
	if (!visitor) return;
	switch (value.index()) {
		case INDEX_OBJECT:
			visitor(value.get<LuaObject*>(), context);
			break;
		case INDEX_FUNCTION:
			visitor(value.get<LuaCallable*>(), context);
			break;
		case INDEX_COROUTINE:
			visitor(value.get<LuaCoroutine*>(), context);
			break;
		default:
			break;
	}
}

LuaObject::LuaObject() : LuaObject(InlineArray{0}) {}

LuaObject::LuaObject(InlineArray array)
	: array_part(array.capacity ? reinterpret_cast<LuaValue*>(this + 1) : nullptr, array.capacity) {
	luax_gc_register(this);
}

void LuaObject::note_structural_mutation() {
	layout_version = 0;
	++semantic_version;
}

uint64_t LuaObject::cache_layout_version() noexcept {
	if (!layout_version) layout_version = next_layout_version();
	return layout_version;
}

LuaObject::~LuaObject() {
	if (metatable) metatable->release();
}

void LuaObject::gc_trace(LuaGCVisitor visitor, void* context) const {
	for (const auto& property : small_props) {
		luax_gc_visit_value(property.first, visitor, context);
		luax_gc_visit_value(property.second, visitor, context);
	}
	if (properties) {
		for (const auto& property : *properties) {
			luax_gc_visit_value(property.first, visitor, context);
			luax_gc_visit_value(property.second, visitor, context);
		}
	}
	for (const auto& value : array_part) {
		luax_gc_visit_value(value, visitor, context);
	}
	if (metamethod_cache) {
		for (std::size_t index = 0;
			index < static_cast<std::size_t>(Metamethod::Count); ++index) {
			if (metamethod_cache->valid_mask & (uint32_t{1} << index)) {
				luax_gc_visit_value(metamethod_cache->values[index], visitor, context);
			}
		}
	}
	if (metatable) visitor(metatable, context);
}

void LuaObject::gc_clear() {
	small_props.clear();
	if (properties) properties->clear();
	array_part.clear();
	metamethod_cache.reset();
	auto* previous = metatable;
	metatable = nullptr;
	if (previous) previous->release();
}

namespace {

// LuaValue stores a pointer to the std::string base of an interned string.
// Keep the content hash alongside it for repeated table lookups and rehashes.
struct InternedString : std::string {
	InternedString(std::string_view text, std::size_t content_hash)
		: std::string(text), hash(content_hash) {}
	std::size_t hash;
};

struct StringLookup {
	StringLookup(std::string_view value, std::size_t content_hash) : text(value), hash(content_hash) {}
	StringLookup(const InternedString& value) : text(value), hash(value.hash) {}
	std::string_view text;
	std::size_t hash;
};

} // namespace

const std::string* intern_string_ptr(std::string_view sv);

// ==========================================
// LuaValue Implementations
// ==========================================

LuaValue::LuaValue(LuaObject* obj) : data(TAG_OBJECT | (reinterpret_cast<uint64_t>(obj) & PAYLOAD_MASK)) { retain(); }
LuaValue::LuaValue(LuaCallable* func) : data(TAG_FUNCTION | (reinterpret_cast<uint64_t>(func) & PAYLOAD_MASK)) { retain(); }
LuaValue::LuaValue(LuaCoroutine* coro) : data(TAG_CORO | (reinterpret_cast<uint64_t>(coro) & PAYLOAD_MASK)) { retain(); }

LuaValue::LuaValue(const std::string& s) : LuaValue(std::string(s)) {}

LuaValue::LuaValue(std::string&& s) {
    auto* ls = new LuaString(std::in_place, std::move(s));
    data = TAG_STRING | (reinterpret_cast<uint64_t>(ls) & PAYLOAD_MASK);
    ls->retain();
}

LuaValue::LuaValue(std::string_view sv) {
    const std::string* pooled = intern_string_ptr(sv);
    data = TAG_STRING | (reinterpret_cast<uint64_t>(pooled) | 1ULL);
}

size_t LuaValueHash::operator()(const LuaValue& v) const {
    size_t idx = v.index();
    switch (idx) {
        case INDEX_NIL: return 0;
        case INDEX_BOOLEAN: return std::hash<bool>{}(v.get<bool>());
        case INDEX_DOUBLE: 
        case INDEX_INTEGER: return std::hash<double>{}(v.get<double>());
        case INDEX_STRING: {
            const auto raw = v.raw_data();
            if (raw & 1ULL) {
                const auto* text = reinterpret_cast<const std::string*>(raw & (PAYLOAD_MASK & ~1ULL));
                return static_cast<const InternedString*>(text)->hash;
            }
            return (*this)(v.get<std::string_view>());
        }
        case INDEX_OBJECT: return std::hash<void*>{}(v.get<LuaObject*>());
        case INDEX_FUNCTION: return std::hash<void*>{}(v.get<LuaCallable*>());
        case INDEX_COROUTINE: return std::hash<void*>{}(v.get<LuaCoroutine*>());
        case INDEX_CFUNCTION: return std::hash<void*>{}(reinterpret_cast<void*>(v.raw_data() & PAYLOAD_MASK));
        default: return 0;
    }
}

bool LuaValueEq::operator()(const LuaValue& lhs, std::string_view rhs) const {
    if (lhs.index() == INDEX_STRING) {
        return lhs.get<std::string_view>() == rhs;
    }
    return false;
}

// ==========================================
// String Intern Pool
// ==========================================

struct TransparentStringHash {
	using is_transparent = void;
	size_t operator()(StringLookup key) const noexcept { return key.hash; }
};

struct TransparentStringEq {
	using is_transparent = void;
	bool operator()(StringLookup lhs, StringLookup rhs) const noexcept { return lhs.text == rhs.text; }
};

static auto& get_string_pool() {
	static std::unordered_set<InternedString, TransparentStringHash, TransparentStringEq> pool;
	return pool;
}

static std::mutex& get_string_pool_mutex() {
	static std::mutex mtx;
	return mtx;
}

const std::string* intern_string_ptr(std::string_view sv) {
	if (sv.empty()) {
		static const InternedString empty({}, std::hash<std::string_view>{}({}));
		return &empty;
	}
	
	constexpr size_t CACHE_SIZE = 64; 
	struct CacheEntry { std::string_view key; const std::string* val; };
	thread_local CacheEntry cache[CACHE_SIZE] = {};
	
	size_t h = std::hash<std::string_view>{}(sv);
	size_t idx = h % CACHE_SIZE;
	
	if (cache[idx].key.data() == sv.data() && cache[idx].key.size() == sv.size()) [[likely]] 
		return cache[idx].val;
	if (cache[idx].key == sv) [[likely]] return cache[idx].val;

	const std::string* pooled_ptr = nullptr;
	{
		std::lock_guard<std::mutex> lock(get_string_pool_mutex());
		auto& pool = get_string_pool();
		auto it = pool.find(StringLookup(sv, h));
		if (it != pool.end()) {
			pooled_ptr = &(*it);
		} else {
			auto [inserted_it, success] = pool.emplace(sv, h);
			pooled_ptr = &(*inserted_it);
		}
	}
	
	cache[idx] = {std::string_view(*pooled_ptr), pooled_ptr};
	return pooled_ptr;
}

// Updated function in lua_object.cpp
std::string_view LuaObject::intern(std::string_view sv) {
	const std::string* ptr = intern_string_ptr(sv);
	return std::string_view(*ptr);
}

// ==========================================
// Internal Helper Functions
// ==========================================

bool is_integer_key(double d, long long& out) {
	// The upper bound is exclusive because 2^63 cannot fit in a long long.
	if (!(d >= -0x1p63 && d < 0x1p63)) return false;
	long long l = static_cast<long long>(d);
	if (d == static_cast<double>(l)) {
		out = l;
		return true;
	}
	return false;
}

namespace {

const LuaValue* find_array_slot(const LuaObject& table, const LuaValue& key) {
	long long index;
	if ((key.raw_data() & TAG_MASK) == TAG_INTEGER) {
		index = key.get<long long>();
	} else if (key.index() != INDEX_DOUBLE || !is_integer_key(key.get<double>(), index)) {
		return nullptr;
	}
	const auto offset = static_cast<uint64_t>(index) - 1;
	return offset < table.array_part.size() ? &table.array_part[offset] : nullptr;
}

} // namespace

std::string value_to_key_string(const LuaValue& key) {
	switch (key.index()) {
		case INDEX_STRING:
			return std::string(key.get<std::string_view>());
		default:
			return to_cpp_string(key);
	}
}

// ==========================================
// LuaObject Class Implementation
// ==========================================

LuaTableArray::~LuaTableArray() {
	clear();
	release_storage();
}

void LuaTableArray::release_storage() noexcept {
	if (capacity_ && !(capacity_ & INLINE_STORAGE)) {
		PoolAllocator<LuaValue>{}.deallocate(data_, capacity_);
	}
}

void LuaTableArray::reserve(size_t count) {
	if (count <= capacity()) return;
	using Allocator = PoolAllocator<LuaValue>;
	Allocator allocator;
	if (count > std::allocator_traits<Allocator>::max_size(allocator)) {
		throw std::length_error("table array is too large");
	}
	auto* storage = allocator.allocate(count);
	std::uninitialized_move_n(data_, size_, storage);
	std::destroy_n(data_, size_);
	release_storage();
	data_ = storage;
	capacity_ = count;
}

void LuaTableArray::grow(size_t count) {
	// The smallest pool bucket already pays for four values.
	constexpr size_t minimum = LuaObjectPool::BUCKET_SIZES[0] / sizeof(LuaValue);
	if (count > capacity()) reserve(std::max({count, size_ * 2, minimum}));
}

void LuaTableArray::initialize(std::initializer_list<LuaValue> values) {
	std::uninitialized_copy_n(values.begin(), values.size(), data_);
	size_ = values.size();
}

void LuaTableArray::resize(size_t count) {
	if (count < size_) {
		std::destroy_n(data_ + count, size_ - count);
	} else if (count > size_) {
		grow(count);
		std::uninitialized_default_construct_n(data_ + size_, count - size_);
	}
	size_ = count;
}

void LuaTableArray::push_back(LuaValue value) {
	grow(size_ + 1);
	std::construct_at(data_ + size_, std::move(value));
	++size_;
}

void LuaTableArray::insert(size_t index, LuaValue value) {
	if (index == size_) {
		push_back(std::move(value));
		return;
	}
	grow(size_ + 1);
	std::construct_at(end(), std::move(back()));
	std::move_backward(data_ + index, end() - 1, end());
	data_[index] = std::move(value);
	++size_;
}

void LuaTableArray::erase(size_t index) {
	std::move(data_ + index + 1, end(), data_ + index);
	pop_back();
}

void LuaTableArray::clear() noexcept {
	std::destroy_n(data_, size_);
	size_ = 0;
}

const LuaValue& LuaObject::get_single_char(unsigned char c) {
	struct CharCache {
		char chars[256];
		LuaValue values[256];

		CharCache() {
			for (int i = 0; i < 256; ++i) {
				chars[i] = static_cast<char>(i);
				values[i] = LuaValue(std::string_view(&chars[i], 1));
			}
		}
	};
	static const CharCache cache;

	return cache.values[c];
}

LuaObject* LuaObject::create() {
	// Reserve the tail explicitly so fallback allocations also have space.
	constexpr InlineArray small{2};
	return new (small) LuaObject(small);
}

LuaObject* LuaObject::create_array(size_t capacity) {
	if (capacity <= 2) return create();
	constexpr InlineArray inline_array{8};
	if (capacity <= inline_array.capacity) return new (inline_array) LuaObject(inline_array);
	std::unique_ptr<LuaObject> table(new LuaObject());
	table->array_part.reserve(capacity);
	return table.release();
}

LuaObject* LuaObject::create(
	std::initializer_list<PropPair> props,
	std::initializer_list<LuaValue> arr,
	LuaObject* mt) {
	if (arr.size() == 0 && props.size() == 0 && !mt) return create();
	std::unique_ptr<LuaObject> obj(create_array(arr.size()));
	if (props.size() == 1) {
		const auto& p = *props.begin();
		obj->small_props.push_back({intern_key(p.first), p.second});
	} else if (props.size() > SMALL_TABLE_THRESHOLD) {
		obj->properties = std::make_unique<PropMap>();
		for (const auto& p : props) (*obj->properties)[intern_key(p.first)] = p.second;
	} else if (props.size() != 0) {
		obj->small_props.reserve(props.size());
		for (const auto& p : props) obj->small_props.push_back({intern_key(p.first), p.second});
	}
	if (arr.size() != 0) obj->array_part.initialize(arr);
	if (mt) obj->set_metatable(mt);
	return obj.release();
}

LuaValue LuaObject::get(std::string_view key) {
	return get_item(key);
}

void LuaObject::set(std::string_view key, const LuaValue& value) {
	set_item(key, value);
}

void LuaObject::set_metatable(LuaObject* mt) {
	if (mt == metatable) return;
	if (mt) mt->retain();
	LuaObject* previous = metatable;
	metatable = mt;
	note_structural_mutation();
	invalidate_metamethods();
	if (previous) previous->release();
}

const LuaValue& LuaObject::get_metamethod(Metamethod method) {
	static constexpr std::string_view names[] = {
		"__index", "__newindex", "__call", "__len", "__add", "__sub", "__mul", "__div",
		"__idiv", "__mod", "__pow", "__unm", "__eq", "__lt", "__le", "__concat"
	};
	if (!metatable) {
		static const LuaValue nil;
		return nil;
	}
	if (!metamethod_cache) metamethod_cache = std::make_unique<MetamethodCacheEntry>();
	auto& cache = *metamethod_cache;
	if (cache.source != metatable || cache.version != metatable->semantic_version) [[unlikely]] {
		cache.source = metatable;
		cache.version = metatable->semantic_version;
		cache.valid_mask = 0;
	}
	const auto index = static_cast<size_t>(method);
	const auto bit = uint32_t{1} << index;
	if ((cache.valid_mask & bit) == 0) {
		cache.values[index] = metatable->get_prop(names[index]);
		cache.valid_mask |= bit;
	}
	return cache.values[index];
}

void LuaObject::invalidate_metamethods() {
	metamethod_cache.reset();
}

const LuaValue* LuaMemberCache::cache_own_slot(LuaObject* base, LuaValue* slot) {
	if (!slot || slot->is_nil()) return nullptr;
	object = base;
	value = slot;
	value_owner = base;
	object_version = base->cache_layout_version();
	return slot;
}

LuaValue* LuaMemberCache::find_own(LuaObject* base) {
	if (base->properties) return base->find_prop(key);
	auto& fields = base->small_props;
	auto& field_offset = owner_version_or_offset;
	const auto count = fields.size();
	auto* data = fields.data();
	if (field_offset < count && data[field_offset].first.raw_data() == key.raw_data())
		return &data[field_offset].second;
	for (std::size_t i = 0; i < count; ++i) {
		if (data[i].first.raw_data() == key.raw_data()) {
			if (!data[i].second.is_nil()) field_offset = i;
			return &data[i].second;
		}
	}
	return nullptr;
}

const LuaValue* LuaMemberCache::own_slot_slow(LuaObject* base) {
	return base ? cache_own_slot(base, find_own(base)) : nullptr;
}

LuaValue LuaMemberCache::get_slow(LuaObject* base) {
	// A cached __index function uses the metatable's own property slot.
	// Validate the slot before invoking it and retain the handler during the call.
	if (base && base == object && value && !value_owner &&
		base->layout_version == object_version && base->metatable == metatable &&
		metatable->semantic_version == metatable_version) {
		const LuaValue handler = *value;
		return lua_call2(handler, LuaValue(base), key);
	}
	object = nullptr;
	value = nullptr;
	value_owner = nullptr;
	if (!base) return LuaValue();

	LuaValue* own = find_own(base);
	if (const auto* slot = cache_own_slot(base, own)) return *slot;
	if (own || !base->metatable) return LuaValue();
	const LuaValue index = base->get_metamethod(LuaObject::Metamethod::Index);
	if (index.index() == INDEX_FUNCTION || index.index() == INDEX_CFUNCTION) {
		if (auto* slot = base->metatable->find_prop("__index")) {
			object = base;
			value = slot;
			object_version = base->cache_layout_version();
			metatable = base->metatable;
			metatable_version = metatable->semantic_version;
		}
		return lua_call2(index, LuaValue(base), key);
	}
	if (index.index() != INDEX_OBJECT) return LuaValue();

	auto* target = index.get<LuaObject*>();
	LuaValue* inherited = target->find_prop(key);
	if (!inherited || inherited->is_nil()) return base->get_item(key);
	object = base;
	value = inherited;
	value_owner = target;
	owner_version_or_offset = target->cache_layout_version();
	object_version = base->cache_layout_version();
	metatable = base->metatable;
	metatable_version = metatable->semantic_version;
	return *inherited;
}

LuaValue LuaMemberCache::get_non_table(const LuaValue& base) {
	return lua_get_member(base, key);
}

void LuaMemberCache::set_slow(LuaObject* base, const LuaValue& new_value) {
	object = nullptr;
	value = nullptr;
	value_owner = nullptr;
	if (!base) return;
	base->set_item(key, new_value);
	(void)cache_own_slot(base, find_own(base));
}

void LuaMemberCache::update_integer_slow(const LuaValue& receiver, long long operand, LuaObject::Metamethod op) {
	// Keep the original receiver alive for the read. Resolve the write from
	// the local again after __index or arithmetic callbacks can rebind it.
	const LuaValue owner = receiver;
	const LuaValue current = get(owner);
	if (op == LuaObject::Metamethod::Add) {
		set(receiver, current + operand);
	} else if (op == LuaObject::Metamethod::Sub) {
		set(receiver, current - operand);
	} else {
		set(receiver, current * operand);
	}
}

LuaValue LuaAccessCache::integer_miss(LuaObject* base, long long index) {
	const LuaValue lookup_key(index);
	if (matches(base) && key.raw_data() == lookup_key.raw_data()) return *value;
	return get_slow(base, lookup_key);
}

LuaValue LuaAccessCache::integer_miss(const LuaValue& base, long long index) {
	if ((base.raw_data() & TAG_MASK) == TAG_OBJECT)
		return integer_miss(base.get<LuaObject*>(), index);
	return lua_get_member(base, LuaValue(index));
}

LuaValue LuaAccessCache::get_slow(LuaObject* base, const LuaValue& lookup_key) {
	initialized = false;
	object = nullptr;
	value = nullptr;
	if (!base) return LuaValue();
	if (const auto* slot = find_array_slot(*base, lookup_key); slot && !slot->is_nil()) return *slot;
	LuaValue* own = base->find_prop(lookup_key);
	if (own && !own->is_nil()) {
		key = lookup_key;
		object = base;
		value = own;
		object_version = base->cache_layout_version();
		initialized = true;
		return *own;
	}
	if (!base->metatable) return LuaValue();
	return base->get_item(lookup_key);
}

void LuaAccessCache::set_slow(LuaObject* base, const LuaValue& lookup_key, const LuaValue& new_value) {
	initialized = false;
	object = nullptr;
	value = nullptr;
	if (!base) return;
	base->set_item(lookup_key, new_value);
	// Array slots move during growth and are always addressed by index.
	// Avoid looking up a hash entry after appending to the array.
	if (find_array_slot(*base, lookup_key)) return;
	LuaValue* own = base->find_prop(lookup_key);
	if (own && !own->is_nil()) {
		key = lookup_key;
		object = base;
		value = own;
		object_version = base->cache_layout_version();
		initialized = true;
	}
}

LuaValue LuaObject::get_item_internal(const LuaValue& key, int depth) {
	if (depth > 100) [[unlikely]] return LuaValue();

	// a. Check Array Part
	if (const auto* slot = find_array_slot(*this, key); slot && !slot->is_nil()) return *slot;

	// b. Check Hash Part
	LuaValue* val_ptr = find_prop(key);
	if (val_ptr && val_ptr->index() != INDEX_NIL) return *val_ptr;

	// c. Optimized Metatable Check
	// If no metatable exists, we can stop immediately without checking atomics
	if (!metatable) return LuaValue();

	const auto& index = get_metamethod(Metamethod::Index);

	switch (index.index()) {
		case INDEX_OBJECT: {
			auto* next_obj = index.get<LuaObject*>();
			return next_obj->get_item_internal(key, depth + 1);
		}
		case INDEX_FUNCTION:
		case INDEX_CFUNCTION: {
			return lua_call2(index, LuaValue(this), key);
		}
		default:
			break;
	}

	return LuaValue();
}

namespace {

// Ordinary reads and operators can complete without creating a coroutine frame.
LuaTask completed_value(LuaValue value) {
	LuaSmallResults result;
	result.push_back(std::move(value));
	return LuaTask(std::move(result));
}

enum class MetamethodResult { Value, Truthy, Falsy };

LuaTask call_value_metamethod(
	LuaCallContext& context, LuaValue handler, LuaSmallResults args,
	MetamethodResult conversion = MetamethodResult::Value) {
	auto values = co_await lua_call_async(context, handler, args.data(), args.size());
	LuaValue value = values.empty() ? LuaValue() : std::move(values[0]);
	if (conversion != MetamethodResult::Value) {
		value = LuaValue(is_lua_truthy(value) == (conversion == MetamethodResult::Truthy));
	}
	LuaSmallResults result;
	result.push_back(std::move(value));
	co_return result;
}

} // namespace

LuaTask lua_get_member_async(
	LuaCallContext& context, LuaValue base, LuaValue key, int depth) {
	try {
		for (; depth <= 100; ++depth) {
			if (base.index() == INDEX_STRING) return completed_value(lua_get_member(base, key));
			if (base.index() != INDEX_OBJECT) {
				throw std::runtime_error(
					"attempt to index a " + get_lua_type_name(base) + " value");
			}

			auto* object = base.get<LuaObject*>();
			if (const auto* slot = find_array_slot(*object, key); slot && !slot->is_nil())
				return completed_value(*slot);
			if (auto* own = object->find_prop(key); own && !own->is_nil())
				return completed_value(*own);

			LuaValue index = object->get_metamethod(LuaObject::Metamethod::Index);
			if (index.index() == INDEX_FUNCTION || index.index() == INDEX_CFUNCTION) {
				return call_value_metamethod(context, std::move(index), {base, key});
			}
			if (index.index() != INDEX_OBJECT) break;
			base = std::move(index);
		}
		return completed_value(LuaValue());
	} catch (...) {
		return LuaTask(std::current_exception());
	}
}

LuaTask lua_set_member_async(
	LuaCallContext& context, LuaValue base, LuaValue key, LuaValue value, int depth) {
	if (depth > 100) throw std::runtime_error("metatable chain too long");
	if (base.index() != INDEX_OBJECT) {
		throw std::runtime_error(
			"attempt to index a " + get_lua_type_name(base) + " value");
	}
	auto* object = base.get<LuaObject*>();
	const auto* slot = find_array_slot(*object, key);
	bool has_own_value = slot && !slot->is_nil();
	if (!has_own_value) {
		if (auto* own = object->find_prop(key); own && !own->is_nil()) has_own_value = true;
	}
	if (has_own_value) {
		object->set_item(key, value);
		co_return LuaSmallResults{};
	}

	LuaValue handler = object->get_metamethod(LuaObject::Metamethod::NewIndex);
	if (handler.index() == INDEX_OBJECT) {
		co_return co_await lua_set_member_async(
			context, std::move(handler), std::move(key), std::move(value), depth + 1);
	}
	if (handler.index() == INDEX_FUNCTION || handler.index() == INDEX_CFUNCTION) {
		const LuaValue args[] = {base, key, value};
		(void)co_await lua_call_async(context, handler, args, 3);
		co_return LuaSmallResults{};
	}
	object->set_item(key, value);
	co_return LuaSmallResults{};
}

namespace {
LuaValue async_metamethod(const LuaValue& value, LuaObject::Metamethod method) {
	if (value.index() != INDEX_OBJECT) return LuaValue();
	return value.get<LuaObject*>()->get_metamethod(method);
}

}

LuaTask lua_binary_operation_async(
	LuaCallContext& context, LuaAsyncBinaryOp operation, LuaValue left, LuaValue right) try {
	LuaObject::Metamethod method = LuaObject::Metamethod::Add;
	bool reverse = false;
	bool comparison = false;
	bool invert = false;
	switch (operation) {
		case LuaAsyncBinaryOp::Add: method = LuaObject::Metamethod::Add; break;
		case LuaAsyncBinaryOp::Sub: method = LuaObject::Metamethod::Sub; break;
		case LuaAsyncBinaryOp::Mul: method = LuaObject::Metamethod::Mul; break;
		case LuaAsyncBinaryOp::Div: method = LuaObject::Metamethod::Div; break;
		case LuaAsyncBinaryOp::IDiv: method = LuaObject::Metamethod::IDiv; break;
		case LuaAsyncBinaryOp::Mod: method = LuaObject::Metamethod::Mod; break;
		case LuaAsyncBinaryOp::Pow: method = LuaObject::Metamethod::Pow; break;
		case LuaAsyncBinaryOp::Concat: method = LuaObject::Metamethod::Concat; break;
		case LuaAsyncBinaryOp::Eq:
		case LuaAsyncBinaryOp::Ne: method = LuaObject::Metamethod::Eq; comparison = true; break;
		case LuaAsyncBinaryOp::Lt: method = LuaObject::Metamethod::Lt; comparison = true; break;
		case LuaAsyncBinaryOp::Gt: method = LuaObject::Metamethod::Lt; comparison = true; reverse = true; break;
		case LuaAsyncBinaryOp::Le: method = LuaObject::Metamethod::Le; comparison = true; break;
		case LuaAsyncBinaryOp::Ge: method = LuaObject::Metamethod::Le; comparison = true; reverse = true; break;
	}
	if (operation == LuaAsyncBinaryOp::Ne) invert = true;

	LuaValue handler = async_metamethod(left, method);
	if (handler.is_nil()) handler = async_metamethod(right, method);
	if ((operation == LuaAsyncBinaryOp::Eq || operation == LuaAsyncBinaryOp::Ne) &&
		left.index() == INDEX_OBJECT && right.index() == INDEX_OBJECT) {
		const LuaValue other = async_metamethod(right, method);
		if (handler.is_nil() || other.is_nil() || handler != other) handler = LuaValue();
	}
	if (handler.index() == INDEX_FUNCTION || handler.index() == INDEX_CFUNCTION) {
		auto conversion = MetamethodResult::Value;
		if (comparison) conversion = invert ? MetamethodResult::Falsy : MetamethodResult::Truthy;
		return call_value_metamethod(
			context, std::move(handler), {reverse ? right : left, reverse ? left : right}, conversion);
	}

	switch (operation) {
		case LuaAsyncBinaryOp::Add: return completed_value(left + right);
		case LuaAsyncBinaryOp::Sub: return completed_value(left - right);
		case LuaAsyncBinaryOp::Mul: return completed_value(left * right);
		case LuaAsyncBinaryOp::Div: return completed_value(left / right);
		case LuaAsyncBinaryOp::IDiv: return completed_value(lua_floor_div(left, right));
		case LuaAsyncBinaryOp::Mod: return completed_value(lua_mod(left, right));
		case LuaAsyncBinaryOp::Pow: return completed_value(lua_power(left, right));
		case LuaAsyncBinaryOp::Concat: return completed_value(lua_concat(left, right));
		case LuaAsyncBinaryOp::Eq: return completed_value(LuaValue(lua_equals(left, right)));
		case LuaAsyncBinaryOp::Ne: return completed_value(LuaValue(!lua_equals(left, right)));
		case LuaAsyncBinaryOp::Lt: return completed_value(LuaValue(lua_less_than(left, right)));
		case LuaAsyncBinaryOp::Gt: return completed_value(LuaValue(lua_greater_than(left, right)));
		case LuaAsyncBinaryOp::Le: return completed_value(LuaValue(lua_less_equals(left, right)));
		case LuaAsyncBinaryOp::Ge: return completed_value(LuaValue(lua_greater_equals(left, right)));
	}
	return completed_value(LuaValue());
} catch (...) {
	return LuaTask(std::current_exception());
}

LuaTask lua_unary_operation_async(
	LuaCallContext& context, LuaAsyncUnaryOp operation, LuaValue value) try {
	const auto method = operation == LuaAsyncUnaryOp::Neg ?
		LuaObject::Metamethod::Unm : LuaObject::Metamethod::Len;
	LuaValue handler = async_metamethod(value, method);
	if (handler.index() == INDEX_FUNCTION || handler.index() == INDEX_CFUNCTION) {
		return call_value_metamethod(context, std::move(handler), {value});
	}
	if (operation == LuaAsyncUnaryOp::Neg) return completed_value(-value);
	return completed_value(lua_get_length(value));
} catch (...) {
	return LuaTask(std::current_exception());
}

void LuaObject::set_item(const LuaValue& key, const LuaValue& value) {
	long long idx = -1;
	bool is_int = false;

	switch (key.index()) {
		case INDEX_INTEGER:
			idx = key.get<long long>();
			is_int = true;
			break;
		case INDEX_DOUBLE:
			is_int = is_integer_key(key.get<double>(), idx);
			break;
		default:
			break;
	}

	// 1. Array Part
	if (is_int && idx >= 1) {
		if (idx <= (long long)array_part.size()) {
			const size_t old_size = array_part.size();
			array_part[idx - 1] = value;
			if (idx == (long long)array_part.size() && value.index() == INDEX_NIL) {
				while (!array_part.empty() && array_part.back().index() == INDEX_NIL)
					array_part.pop_back();
			}
			if (array_part.size() == old_size) note_value_mutation(); else note_structural_mutation();
			return;
		}
		else if (value.index() != INDEX_NIL && idx < (long long)array_part.size() + 100) {
			array_part.resize(idx);
			array_part[idx - 1] = value;
			note_structural_mutation();
			return;
		}
	}

	// A table without a metatable can write directly to its hash part.
	if (metatable && !find_prop(key)) {
		auto [_, next_meta] = get_cached_metamethods();
		if (next_meta->index() != INDEX_NIL) {
		switch (next_meta->index()) {
			case INDEX_OBJECT: {
				auto* next_obj = next_meta->get<LuaObject*>();
				next_obj->set_item(key, value);
				return;
			}
			case INDEX_FUNCTION: {
				lua_call3_discard(*next_meta, LuaValue(this), key, value);
				return;
			}
			case INDEX_CFUNCTION: {
				lua_call3_discard(*next_meta, LuaValue(this), key, value);
				return;
			}
			default:
				break;
		}
		}
	}

	set_prop(key, value);
}

void LuaObject::set_item(std::string_view key, const LuaValue& value) {
	set_item(LuaValue(key), value);
}

void LuaObject::set_item(long long idx, const LuaValue& value) {
	// Simplified set_item
	if (idx >= 1) {
		if (idx <= (long long)array_part.size()) {
			const size_t old_size = array_part.size();
			array_part[idx - 1] = value;
			if (idx == (long long)array_part.size() && value.index() == INDEX_NIL) {
				while (!array_part.empty() && array_part.back().index() == INDEX_NIL)
					array_part.pop_back();
			}
			if (array_part.size() == old_size) note_value_mutation(); else note_structural_mutation();
			return;
		} else if (value.index() != INDEX_NIL && idx < (long long)array_part.size() + 100) {
			array_part.resize((size_t)idx);
			array_part[idx - 1] = value;
			note_structural_mutation();
			return;
		}
	}

	LuaValue key = idx;
	bool found = false;
	if (properties) {
		found = properties->find(key) != properties->end();
	} else {
		for (auto& p : small_props) {
			if (p.first.index() == INDEX_INTEGER && p.first.get<long long>() == idx) {
				found = true; break;
			}
		}
	}

	if (!found && metatable) {
		const LuaValue& ni_meta = get_metamethod(Metamethod::NewIndex);
		switch (ni_meta.index()) {
			case INDEX_OBJECT: {
				auto* obj = ni_meta.get<LuaObject*>();
				obj->set_item(key, value);
				return;
			}
			case INDEX_FUNCTION: {
				lua_call3_discard(ni_meta, LuaValue(this), key, value);
				return;
			}
			case INDEX_CFUNCTION: {
				lua_call3_discard(ni_meta, LuaValue(this), key, value);
				return;
			}
			default:
				break;
		}
	}

	if (properties) {
		if (value.index() == INDEX_NIL) {
			if (properties->erase(key)) note_structural_mutation();
		} else {
			auto it = properties->find(key);
			if (it != properties->end()) { it->second = value; note_value_mutation(); }
			else { properties->emplace(key, value); note_structural_mutation(); }
		}
	} else {
		for (auto it = small_props.begin(); it != small_props.end(); ++it) {
			if (it->first.index() == INDEX_INTEGER && it->first.get<long long>() == idx) {
				if (value.index() == INDEX_NIL) {
					small_props.erase(it);
					note_structural_mutation();
				} else {
					it->second = value;
					note_value_mutation();
				}
				return;
			}
		}
		if (value.index() != INDEX_NIL) {
			if (small_props.size() >= SMALL_TABLE_THRESHOLD) {
				properties = std::make_unique<LuaObject::PropMap>();
				for (auto& p : small_props) (*properties)[p.first] = p.second;
				small_props.clear();
				(*properties)[key] = value;
			} else {
				small_props.push_back({key, value});
			}
			note_structural_mutation();
		}
	}
}

LuaValue LuaObject::get_prop(const LuaValue& key) {
	if (const auto* slot = find_prop(key)) return *slot;
	return {};
}

LuaValue LuaObject::get_prop(std::string_view key) {
	if (const auto* slot = find_prop(key)) return *slot;
	return {};
}

LuaValue* LuaObject::find_prop(const LuaValue& key) {
	if (properties) {
		auto it = properties->find(key);
		if (it != properties->end()) return &it->second;
		return nullptr;
	}
	
	size_t key_idx = key.index();
	if (key_idx == INDEX_STRING) {
		uint64_t target_raw = key.raw_data();
		if ((target_raw & 1ULL) == 0) {
			const std::string* pooled_ptr = intern_string_ptr(key.get<std::string_view>());
			target_raw = TAG_STRING | (reinterpret_cast<uint64_t>(pooled_ptr) | 1ULL);
		}
		for (auto& p : small_props) {
			if (p.first.raw_data() == target_raw) return &p.second;
		}
		return nullptr;
	}

	for (auto& p : small_props) {
		if (LuaValueEq{}(p.first, key)) return &p.second;
	}
	return nullptr;
}

LuaValue* LuaObject::find_prop(std::string_view key) {
	if (properties) {
		auto it = properties->find(key);
		return it != properties->end() ? &it->second : nullptr;
	}
	if (!small_props.size()) return nullptr;
	const std::string* pooled_ptr = intern_string_ptr(key);
	uint64_t target_raw = TAG_STRING | (reinterpret_cast<uint64_t>(pooled_ptr) | 1ULL);

	for (auto& p : small_props) {
		if (p.first.raw_data() == target_raw) return &p.second;
	}

	return nullptr;
}

void LuaObject::set_prop(const LuaValue& key, const LuaValue& value) {
	LuaValue interned_key = key;
	size_t key_idx = key.index();
	if (key_idx == INDEX_DOUBLE && std::isnan(key.get<double>())) [[unlikely]]
		throw std::runtime_error("table index is NaN");
	uint64_t target_raw = key.raw_data();
	if (key_idx == INDEX_STRING) {
		if ((target_raw & 1ULL) == 0) {
			const std::string* pooled_ptr = intern_string_ptr(key.get<std::string_view>());
			target_raw = TAG_STRING | (reinterpret_cast<uint64_t>(pooled_ptr) | 1ULL);
		}
		interned_key = LuaValue::from_raw(target_raw);
	}

	if (properties) {
		if (value.index() == INDEX_NIL) {
			if (properties->erase(interned_key)) note_structural_mutation();
		} else {
			auto it = properties->find(interned_key);
			if (it != properties->end()) { it->second = value; note_value_mutation(); }
			else { properties->emplace(interned_key, value); note_structural_mutation(); }
		}
		return;
	}

	for (auto it = small_props.begin(); it != small_props.end(); ++it) {
		if (it->first.raw_data() == target_raw) {
			if (value.index() == INDEX_NIL) {
				small_props.erase(it);
				note_structural_mutation();
			} else {
				it->second = value;
				note_value_mutation();
			}
			return;
		}
	}

	if (value.index() != INDEX_NIL) {
		if (small_props.size() >= SMALL_TABLE_THRESHOLD) {
			properties = std::make_unique<LuaObject::PropMap>(); 
			for (auto& p : small_props) {
				properties->emplace(std::move(p.first), std::move(p.second));
			}
			small_props.clear();
			properties->emplace(std::move(interned_key), std::move(value));
		} else {
			small_props.push_back({interned_key, value});
		}
		note_structural_mutation();
	}
}

void LuaObject::set_prop(std::string_view key, const LuaValue& value) {
	set_prop(LuaValue(key), value);
}

void LuaObject::set_item(const LuaValue& key, const LuaValueVector& value) {
	set_item(key, value.empty() ? LuaValue() : value[0]);
}

void LuaObject::table_insert(const LuaValue& value) {
	array_part.push_back(value);
	note_structural_mutation();
}

void LuaObject::table_insert(long long pos, const LuaValue& value) {
	long long current_size = static_cast<long long>(array_part.size());
	if (pos >= 1 && pos <= current_size + 1) {
		array_part.insert(pos - 1, value);
		note_structural_mutation();
	}
}

void lua_table_insert(const LuaValue& t, const LuaValue& v) {
	if (t.index() == INDEX_OBJECT) {
		t.get<LuaObject*>()->table_insert(v);
	}
}

void lua_table_insert(const LuaValue& t, long long pos, const LuaValue& v) {
	if (t.index() == INDEX_OBJECT) {
		t.get<LuaObject*>()->table_insert(pos, v);
	}
}

// ==========================================
// Type Conversions & Printing
// ==========================================

void append_to_string(const LuaValue& value, std::string& out) {
	switch (value.index()) {
		case INDEX_NIL: out.append("nil"); break;
		case INDEX_BOOLEAN: out.append(value.get<bool>() ? "true" : "false"); break;
		case INDEX_DOUBLE: {
			char buf[64];
			auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value.get<double>());
			out.append(buf, ptr - buf);
			break;
		}
		case INDEX_INTEGER: {
			char buf[32];
			auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value.get<long long>());
			out.append(buf, ptr - buf);
			break;
		}
		case INDEX_STRING: out.append(value.get<std::string_view>()); break;
		case INDEX_OBJECT: {
			char buf[32];
			auto* object = value.get<LuaObject*>();
			int len = snprintf(buf, sizeof(buf), "%s: %p",
				object->is_userdata() ? "userdata" : "table", (void*)object);
			out.append(buf, len);
			break;
		}
		case INDEX_FUNCTION: out.append("function"); break;
		case INDEX_COROUTINE: out.append("thread"); break;
		case INDEX_CFUNCTION: out.append("function"); break;
		default: out.append("unknown"); break;
	}
}

std::string to_cpp_string(const LuaValue& value) {
	if (value.index() == INDEX_STRING) return std::string(value.get<std::string_view>());
	std::string res;
	res.reserve(32);
	append_to_string(value, res);
	return res;
}

std::string to_cpp_string(const LuaValueVector& value) {
	return value.empty() ? "nil" : to_cpp_string(value[0]);
}

namespace {

// Indexed by LuaTypeIndex, with one extra entry for userdata boxed as an object.
constexpr std::string_view type_names[] = {
	"nil", "boolean", "number", "number", "string", "table",
	"function", "thread", "function", "userdata"
};
static_assert(std::size(type_names) == INDEX_CFUNCTION + 2);

size_t type_name_index(const LuaValue& value) {
	const auto tag = value.index();
	if (tag == INDEX_OBJECT && value.get<LuaObject*>()->is_userdata())
		return std::size(type_names) - 1;
	return tag;
}

const LuaValue& type_value(const LuaValue& value) {
	static const auto names = [] {
		std::array<LuaValue, std::size(type_names)> result;
		for (size_t i = 0; i < result.size(); ++i) result[i] = type_names[i];
		return result;
	}();
	return names[type_name_index(value)];
}

} // namespace

std::string get_lua_type_name(const LuaValue& val) {
	return std::string(type_names[type_name_index(val)]);
}

void lua_builtin_type(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args == 0) [[unlikely]] out.assign_one(LuaValue("no value"));
	else out.assign_one(type_value(args[0]));
}

void print_value(const LuaValue& value) {
	std::cout << to_cpp_string(value);
}

// ==========================================
// Comparison Logic
// ==========================================

bool operator<=(const LuaValue& lhs, const LuaValue& rhs) {
	return lua_less_equals(lhs, rhs);
}

bool lua_less_than(const LuaValue& a, const LuaValue& b) {
	// 1. Number vs Number
	switch (a.index()) {
		case INDEX_DOUBLE:
			switch (b.index()) {
				case INDEX_DOUBLE: return a.get<double>() < b.get<double>();
				case INDEX_INTEGER: return a.get<double>() < static_cast<double>(b.get<long long>());
				default: break;
			}
			break;
		case INDEX_INTEGER:
			switch (b.index()) {
				case INDEX_INTEGER: return a.get<long long>() < b.get<long long>();
				case INDEX_DOUBLE: return static_cast<double>(a.get<long long>()) < b.get<double>();
				default: break;
			}
			break;
		case INDEX_STRING:
			if (b.index() == INDEX_STRING) {
				std::string_view sa = a.get<std::string_view>();
				std::string_view sb = b.get<std::string_view>();
				return sa < sb;
			}
			break;
		default:
			break;
	}

	// 3. Metamethod __lt
	if (a.index() == INDEX_OBJECT) {
		auto t = a.get<LuaObject*>();
		const LuaValue& lt = t->get_metamethod(LuaObject::Metamethod::Lt);
		if (lt.index() != INDEX_NIL) {
			return is_lua_truthy(lua_call2(lt, a, b));
		}
	}
	if (b.index() == INDEX_OBJECT) {
		auto t = b.get<LuaObject*>();
		const LuaValue& lt = t->get_metamethod(LuaObject::Metamethod::Lt);
		if (lt.index() != INDEX_NIL) {
			return is_lua_truthy(lua_call2(lt, a, b));
		}
	}

	throw std::runtime_error("attempt to compare " + get_lua_type_name(a) + " with " + get_lua_type_name(b));
}

bool lua_less_equals(const LuaValue& a, const LuaValue& b) {
	// 1. Number vs Number
	switch (a.index()) {
		case INDEX_DOUBLE:
			switch (b.index()) {
				case INDEX_DOUBLE: return a.get<double>() <= b.get<double>();
				case INDEX_INTEGER: return a.get<double>() <= static_cast<double>(b.get<long long>());
				default: break;
			}
			break;
		case INDEX_INTEGER:
			switch (b.index()) {
				case INDEX_INTEGER: return a.get<long long>() <= b.get<long long>();
				case INDEX_DOUBLE: return static_cast<double>(a.get<long long>()) <= b.get<double>();
				default: break;
			}
			break;
		case INDEX_STRING:
			if (b.index() == INDEX_STRING) {
				std::string_view sa = a.get<std::string_view>();
				std::string_view sb = b.get<std::string_view>();
				return sa <= sb;
			}
			break;
		default:
			break;
	}

	// 3. Metamethod __le
	if (a.index() == INDEX_OBJECT || b.index() == INDEX_OBJECT) {
		if (a.index() == INDEX_OBJECT) {
			auto t = a.get<LuaObject*>();
			const LuaValue& le = t->get_metamethod(LuaObject::Metamethod::Le);
			if (le.index() != INDEX_NIL) {
				return is_lua_truthy(lua_call2(le, a, b));
			}
		}
		if (b.index() == INDEX_OBJECT) {
			auto t = b.get<LuaObject*>();
			const LuaValue& le = t->get_metamethod(LuaObject::Metamethod::Le);
			if (le.index() != INDEX_NIL) {
				return is_lua_truthy(lua_call2(le, a, b));
			}
		}
		// Fallback to __lt: a <= b  <==> not (b < a)
		return !lua_less_than(b, a);
	}

	return !lua_less_than(b, a);
}

bool lua_greater_than(const LuaValue& a, const LuaValue& b) { return lua_less_than(b, a); }
bool lua_greater_equals(const LuaValue& a, const LuaValue& b) { return lua_less_equals(b, a); }

// Helper to create a non-owning view of a string to avoid copy has been inlined in header

LuaValue lua_concat(const LuaValue& a, const LuaValue& b) {
	const auto left_type = a.index();
	const auto right_type = b.index();
	if (left_type == INDEX_OBJECT) {
		auto* obj_a = a.get<LuaObject*>();
		const LuaValue& concat = obj_a->get_metamethod(LuaObject::Metamethod::Concat);
		if (concat.index() != INDEX_NIL) {
			return lua_call2(concat, a, b);
		}
	}
	if (right_type == INDEX_OBJECT) {
		auto* obj_b = b.get<LuaObject*>();
		const LuaValue& concat = obj_b->get_metamethod(LuaObject::Metamethod::Concat);
		if (concat.index() != INDEX_NIL) {
			return lua_call2(concat, a, b);
		}
	}
	
	std::string res;
	if (left_type == INDEX_STRING && right_type == INDEX_STRING) {
		const auto left = a.get<std::string_view>();
		const auto right = b.get<std::string_view>();
		res.reserve(left.size() + right.size());
		res.append(left);
		res.append(right);
	} else {
		append_to_string(a, res);
		append_to_string(b, res);
	}
	return LuaValue(std::move(res));
}

LuaValue lua_concat(LuaValue&& a, const LuaValue& b) {
	if (a.index() == INDEX_STRING && (a.raw_data() & 1ULL) == 0) {
		auto* ls = reinterpret_cast<LuaString*>(a.raw_data() & PAYLOAD_MASK);
		if (ls && ls->get_ref_count() == 1) {
			append_to_string(b, ls->str);
			return std::move(a);
		}
	}
	return lua_concat(static_cast<const LuaValue&>(a), b);
}

LuaValue lua_concat(const LuaValue& a, LuaValue&& b) {
	if (b.index() == INDEX_STRING && (b.raw_data() & 1ULL) == 0) {
		auto* ls = reinterpret_cast<LuaString*>(b.raw_data() & PAYLOAD_MASK);
		if (ls && ls->get_ref_count() == 1) {
			std::string prefix;
			append_to_string(a, prefix);
			ls->str.insert(0, prefix);
			return std::move(b);
		}
	}
	return lua_concat(a, static_cast<const LuaValue&>(b));
}
 
LuaValue lua_concat(LuaValue&& a, LuaValue&& b) {
	if (a.index() == INDEX_STRING && (a.raw_data() & 1ULL) == 0) {
		auto* ls = reinterpret_cast<LuaString*>(a.raw_data() & PAYLOAD_MASK);
		if (ls && ls->get_ref_count() == 1) {
			append_to_string(b, ls->str);
			return std::move(a);
		}
	}
	return lua_concat(static_cast<const LuaValue&>(a), std::move(b));
}

LuaValue lua_concat_multiple(const LuaValue* args, size_t n_args) {
	bool has_object = false;
	std::size_t string_bytes = 0;
	for (size_t i = 0; i < n_args; i++) {
		const auto type = args[i].index();
		if (type == INDEX_OBJECT) { has_object = true; break; }
		if (type == INDEX_STRING) string_bytes += args[i].get<std::string_view>().size();
	}
	
	if (!has_object) {
		std::string res;
		res.reserve(string_bytes);
		for (size_t i = 0; i < n_args; i++) {
			append_to_string(args[i], res);
		}
		return LuaValue(std::move(res));
	}
	
	LuaValue cur = args[n_args - 1];
	for (long long i = n_args - 2; i >= 0; i--) {
		cur = lua_concat(args[i], cur);
	}
	return cur;
}

// ==========================================
// Standard Library
// ==========================================

void lua_rawget(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 2) [[unlikely]] throw std::runtime_error("bad argument #1 to 'rawget' (table expected)");
	auto table = get_object(args[0]);
	const LuaValue& key = args[1];

	long long idx;
	bool is_int = false;
	switch (key.index()) {
		case INDEX_INTEGER:
			idx = key.get<long long>();
			is_int = true;
			break;
		case INDEX_DOUBLE:
			is_int = is_integer_key(key.get<double>(), idx);
			break;
		default:
			break;
	}

	if (is_int && idx >= 1 && idx <= (long long)(table->array_part.size())) {
		out.assign({table->array_part[idx - 1]});
		return;
	}

	LuaValue val = table->get_prop(key);
	if (val.index() != INDEX_NIL) {
		out.assign({val});
	} else {
		out.assign({LuaValue()});
	}
}

void lua_rawset(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 3) [[unlikely]] throw std::runtime_error("bad argument #1 to 'rawset' (table expected)");
	auto table = get_object(args[0]);
	const LuaValue& key = args[1];
	const LuaValue& value = args[2];

	if (key.index() == INDEX_NIL) [[unlikely]] throw std::runtime_error("table index is nil");

	long long idx;
	bool is_int = false;
	switch (key.index()) {
		case INDEX_INTEGER:
			idx = key.get<long long>();
			is_int = true;
			break;
		case INDEX_DOUBLE:
			is_int = is_integer_key(key.get<double>(), idx);
			break;
		default:
			break;
	}

	if (is_int && idx >= 1) {
		if (idx <= (long long)table->array_part.size()) {
			const size_t old_size = table->array_part.size();
			table->array_part[idx - 1] = value;
			while (!table->array_part.empty() && table->array_part.back().index() == INDEX_NIL)
				table->array_part.pop_back();
			if (table->array_part.size() == old_size) table->note_value_mutation();
			else table->note_structural_mutation();
			out.assign({args[0]});
			return;
		} else if (value.index() != INDEX_NIL && idx < 1000000) {
			table->array_part.resize(idx);
			table->array_part[idx - 1] = value;
			table->note_structural_mutation();
			out.assign({args[0]});
			return;
		}
	}

	table->set_prop(key, value);
	out.assign({args[0]});
}

void lua_rawlen(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 1) [[unlikely]] {
		out.assign({0.0});
		return;
	}
	const LuaValue& v = args[0];
	switch (v.index()) {
		case INDEX_STRING:
			out.assign({static_cast<double>(v.get<std::string_view>().length())});
			break;
		case INDEX_OBJECT:
			out.assign({static_cast<double>(v.get<LuaObject*>()->array_part.size())});
			break;
		default:
			out.assign({0.0});
			break;
	}
}

void lua_rawequal(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	out.assign({n_args >= 2 && LuaValueEq{}(args[0], args[1])});
}

void lua_select(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 1) [[unlikely]] throw std::runtime_error("bad argument #1 to 'select' (value expected)");
	LuaValue index_val = args[0];
	int count = n_args - 1;

	bool is_hash = false;
	switch (index_val.index()) {
		case INDEX_STRING: if (index_val.get<std::string_view>() == "#") is_hash = true; break;
		default: break;
	}
	if (is_hash) {
		out.assign({static_cast<double>(count)});
		return;
	}

	long long n = get_long_long(index_val);
	if (n < 0) n = count + n + 1;
	if (n < 1) n = 1;

	// Copy from args[n] to end
	out.clear();
	for (int i = n; i <= count; ++i) {
		out.push_back(args[i]);
	}
}

void lua_next(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 1) [[unlikely]] throw std::runtime_error("table expected");
	auto table = args[0].get<LuaObject*>();
	const LuaValue nil;
	const LuaValue& key = n_args > 1 ? args[1] : nil;

	// A sparse integer key can also live in the hash part.
	const auto size = table->array_part.size();
	const auto* slot = find_array_slot(*table, key);
	const bool start_hash = key.is_nil() || slot;
	if (start_hash) {
		const size_t first = slot ? (slot - table->array_part.begin()) + 1 : 0;
		for (size_t i = first; i < size; ++i) {
			const auto& value = table->array_part[i];
			if (!value.is_nil()) {
				out.assign_inline({static_cast<long long>(i + 1), value});
				return;
			}
		}
		if (!table->properties && table->small_props.size() == 0) {
			out.clear();
			return;
		}
	}

	// 2. Hash Part - Upgrade to full map if using next() for simplicity of traversal
	if (!table->properties) {
		table->properties = std::make_unique<LuaObject::PropMap>();
		for (auto& p : table->small_props) (*table->properties)[p.first] = p.second;
		table->small_props.clear();
		table->note_structural_mutation();
	}

	auto it = table->properties->begin();
	if (!start_hash) {
		it = table->properties->find(key);
		if (it != table->properties->end()) ++it;
		else if (key.index() == INDEX_INTEGER && key.get<long long>() > 0) {
			// Clearing the last array entry can shrink the array during iteration.
			it = table->properties->begin();
		} else throw std::runtime_error("invalid key to 'next'");
	}

	if (it != table->properties->end()) {
		out.assign_inline({it->first, it->second});
	} else {
		out.clear();
	}
}

void pairs_iterator(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	// Delegates to lua_next
	lua_next(args, n_args, out);
}

void lua_pairs(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 1) [[unlikely]] throw std::runtime_error("bad argument #1 to 'pairs' (table expected)");
	auto table = get_object(args[0]);

	out.clear();

	if (table->metatable) {
		auto m = table->metatable->get_item("__pairs");
		if (m.index() == INDEX_FUNCTION) {
			LuaValue arg_val = table;
			m.get<LuaCallable*>()->call(&arg_val, 1, out);
			return;
		}
	}

	static const auto pairs_iter = LUA_C_FUNC(pairs_iterator);
	out.push_back(pairs_iter);
	out.push_back(args[0]);
	out.push_back(LuaValue());
}

void ipairs_iterator(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	out.clear();
	auto table = args[0].get<LuaObject*>();
	long long next_idx = args[1].get<long long>() + 1;

	size_t arr_size = table->array_part.size();
	if (next_idx >= 1 && next_idx <= (long long)arr_size) {
		const auto& val = table->array_part[next_idx - 1];
		if (val.index() != INDEX_NIL) {
			out.push_back(next_idx);
			out.push_back(val);
			return;
		}
	}
	out.push_back(LuaValue());
}

void lua_ipairs(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 1) [[unlikely]] throw std::runtime_error("bad argument #1 to 'ipairs' (table expected)");
	auto table = get_object(args[0]);

	out.clear();

	if (table->metatable) {
		auto m = table->metatable->get_item("__ipairs");
		if (m.index() == INDEX_FUNCTION) {
			LuaValue arg_val = table;
			m.get<LuaCallable*>()->call(&arg_val, 1, out);
			return;
		}
	}

	static const auto ipairs_iter = LUA_C_FUNC(ipairs_iterator);
	out.push_back(ipairs_iter);
	out.push_back(args[0]);
	out.push_back(0LL);
}

void lua_tonumber(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	// tonumber implementation
	LuaValue val = args[0];

	switch (val.index()) {
		case INDEX_DOUBLE:
			out.assign({val.get<double>()});
			return;
		case INDEX_INTEGER:
			out.assign({static_cast<double>(val.get<long long>())});
			return;
		case INDEX_STRING: {
			std::string_view s = val.get<std::string_view>();
			if (s.empty()) break;

			double result;
			const char* start = s.data();
			const char* end = start + s.size();
			auto [ptr, ec] = std::from_chars(start, end, result);
			if (ec == std::errc()) {
				out.assign({result});
				return;
			}
			break;
		}
		default:
			break;
	}

	out.assign({LuaValue()});
}

// ==========================================
// Runtime Execution Helpers
// ==========================================

LuaTask::LuaTask(LuaTask&& other) noexcept
	: status_(other.status_), results_(std::move(other.results_)), error_(std::move(other.error_)),
	  handle_(other.handle_), yield_request_(other.yield_request_) {
	other.handle_ = {};
	other.yield_request_ = false;
}

LuaTask& LuaTask::operator=(LuaTask&& other) noexcept {
	if (this != &other) {
		reset();
		status_ = other.status_;
		results_ = std::move(other.results_);
		error_ = std::move(other.error_);
		handle_ = other.handle_;
		yield_request_ = other.yield_request_;
		other.handle_ = {};
		other.yield_request_ = false;
	}
	return *this;
}

LuaTask::~LuaTask() { reset(); }

void LuaTask::reset() noexcept {
	if (handle_) handle_.destroy();
	handle_ = {};
}

LuaTask::Status LuaTask::status() const noexcept {
	if (!handle_) return status_;
	if (!handle_.done()) return Status::Suspended;
	return handle_.promise().error ? Status::Failed : Status::Completed;
}

bool LuaTask::done() const noexcept {
	return !handle_ ? status_ != Status::Suspended : handle_.done();
}

LuaTask::handle_type LuaTask::active_leaf() const noexcept {
	auto current = handle_;
	while (current && current.promise().awaiting_child && !current.promise().awaiting_child.done()) {
		current = current.promise().awaiting_child;
	}
	return current;
}

bool LuaTask::yielded() const noexcept {
	return yielded_values() != nullptr;
}

const LuaSmallResults* LuaTask::yielded_values() const noexcept {
	if (yield_request_) return &results_;
	auto leaf = active_leaf();
	return leaf && leaf.promise().has_yielded ? &leaf.promise().yielded_values : nullptr;
}

LuaSmallResults& LuaTask::results() & {
	return handle_ ? handle_.promise().results : results_;
}

const LuaSmallResults& LuaTask::results() const & {
	return handle_ ? handle_.promise().results : results_;
}

const LuaSmallResults& LuaTask::yielded_results() const {
	if (const auto* values = yielded_values()) return *values;
	static const LuaSmallResults empty;
	return empty;
}

LuaSmallResults LuaTask::take_results() {
	rethrow_if_failed();
	return handle_ ? std::move(handle_.promise().results) : std::move(results_);
}

void LuaTask::rethrow_if_failed() const {
	const auto& error = handle_ ? handle_.promise().error : error_;
	if (error) std::rethrow_exception(error);
}

void LuaTask::resume(const LuaValue* args, size_t n_args) {
	if (!handle_ || handle_.done()) return;
	auto leaf = active_leaf();
	if (!leaf || leaf.done()) return;
	auto& promise = leaf.promise();
	if (n_args == 0) promise.resume_values.clear();
	else if (n_args == 1) promise.resume_values.assign_inline({args[0]});
	else promise.resume_values.assign(args, args + n_args);
	promise.yielded_values.clear();
	promise.has_yielded = false;
	leaf.resume();
}

const LuaSmallResults* LuaTask::resume_yielded(const LuaValue* args, size_t n_args) {
	resume(args, n_args);
	if (handle_ && handle_.promise().has_yielded) [[likely]]
		return &handle_.promise().yielded_values;
	return yielded_values();
}

void LuaTask::run_synchronously() {
	while (!done()) {
		resume();
		if (yielded()) throw std::runtime_error("attempt to yield across a C-call boundary");
	}
	rethrow_if_failed();
}

void LuaTask::trace(TraceVisitor visitor, void* context) const {
	if (!visitor) return;
	auto visit_results = [&](const LuaSmallResults& values) {
		for (const auto& value : values) visitor(value, context);
	};
	if (!handle_) {
		visit_results(results_);
		return;
	}
	auto current = handle_;
	while (current) {
		const auto& promise = current.promise();
		visit_results(promise.results);
		visit_results(promise.yielded_values);
		visit_results(promise.resume_values);
		for (const auto* roots : promise.frame_roots) {
			if (roots) visit_results(*roots);
		}
		for (const auto* root = promise.frame_value_roots; root; root = root->next()) {
			visitor(root->value(), context);
		}
		if (!promise.awaiting_child || promise.awaiting_child.done()) break;
		current = promise.awaiting_child;
	}
}

LuaTask LuaTask::make_yield(LuaSmallResults values) {
	LuaTask task(std::move(values));
	task.status_ = Status::Suspended;
	task.yield_request_ = true;
	return task;
}

LuaTask::RootRegistrationAwaiter LuaTask::register_roots(
	const LuaSmallResults& first, const LuaSmallResults& second,
	const LuaSmallResults& third, const LuaSmallResults& fourth) {
	return RootRegistrationAwaiter{{&first, &second, &third, &fourth}};
}

LuaTaskAwaiter LuaTask::operator co_await() && { return LuaTaskAwaiter(std::move(*this)); }

std::coroutine_handle<> LuaTaskAwaiter::await_suspend(LuaTask::handle_type parent) noexcept {
	parent_ = parent;
	if (task_.yield_request_) {
		auto& promise = parent.promise();
		promise.yielded_values = std::move(task_.results_);
		promise.has_yielded = true;
		return std::noop_coroutine();
	}
	auto child = task_.handle_;
	child.promise().parent = parent;
	parent.promise().awaiting_child = child;
	return child;
}

LuaSmallResults LuaTaskAwaiter::await_resume() {
	if (task_.yield_request_) {
		return parent_ ? std::move(parent_.promise().resume_values) : LuaSmallResults{};
	}
	if (parent_) parent_.promise().awaiting_child = {};
	return task_.take_results();
}

LuaTask LuaCallable::start(LuaCallContext&, const LuaValue* args, size_t n_args) {
	try {
		LuaSmallResults results;
		call(args, n_args, results);
		return LuaTask(std::move(results));
	} catch (...) {
		return LuaTask(std::current_exception());
	}
}

LuaTask lua_call_async(
	LuaCallContext& context, const LuaValue& callable,
	const LuaValue* args, size_t n_args) {
	if (callable.index() == INDEX_FUNCTION) {
		return callable.get<LuaCallable*>()->start(context, args, n_args);
	}
	if (callable.index() == INDEX_OBJECT) {
		LuaValue handler = callable.get<LuaObject*>()->get_metamethod(LuaObject::Metamethod::Call);
		if (handler.index() == INDEX_FUNCTION || handler.index() == INDEX_CFUNCTION) {
			LuaSmallResults call_args;
			call_args.reserve(n_args + 1);
			call_args.push_back(callable);
			if (n_args != 0) call_args.insert(call_args.end(), args, args + n_args);
			return lua_call_async(context, handler, call_args.data(), call_args.size());
		}
	}
	if (is_coroutine_yield(callable)) {
		if (!context.continuation_aware) {
			return LuaTask(std::make_exception_ptr(
				std::runtime_error("attempt to yield from outside a coroutine")));
		}
		LuaSmallResults yielded;
		if (n_args != 0) yielded.assign(args, args + n_args);
		return LuaTask::make_yield(std::move(yielded));
	}
	try {
		LuaSmallResults results;
		call_lua_value(callable, args, n_args, results);
		return LuaTask(std::move(results));
	} catch (...) {
		return LuaTask(std::current_exception());
	}
}

LuaValue LuaCallable::call0(LuaValueVector& out) {
	out.clear();
	call(nullptr, 0, out);
	return out.empty() ? LuaValue() : std::move(out[0]);
}

LuaValue lua_call1_slow(const LuaValue& callable, const LuaValue& a1) {
	// Test the resolved function so aliases work and overrides still dispatch.
	if (callable.raw_data() == LuaValue(LUA_C_FUNC(lua_builtin_type)).raw_data())
		return type_value(a1);
	LuaRetBufGuard guard;
	return lua_call1(callable, guard.buf, a1);
}

LuaValue lua_call2_slow(const LuaValue& callable, const LuaValue& a1, const LuaValue& a2) {
	LuaRetBufGuard guard;
	return lua_call2(callable, guard.buf, a1, a2);
}

LuaValue LuaCallable::call1(LuaValueVector& out, const LuaValue& a1) {
	out.clear();
	const LuaValue args[] = {a1};
	call(args, 1, out);
	return out.empty() ? LuaValue() : std::move(out[0]);
}

LuaValue LuaCallable::call2(LuaValueVector& out, const LuaValue& a1, const LuaValue& a2) {
	out.clear();
	const LuaValue args[] = {a1, a2};
	call(args, 2, out);
	return out.empty() ? LuaValue() : std::move(out[0]);
}

LuaValue LuaCallable::call3(LuaValueVector& out, const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) {
	out.clear();
	const LuaValue args[] = {a1, a2, a3};
	call(args, 3, out);
	return out.empty() ? LuaValue() : std::move(out[0]);
}

LuaValue LuaCallable::call0() {
	LuaRetBufGuard guard;
	return call0(guard.buf);
}

LuaValue LuaCallable::call1(const LuaValue& a1) {
	LuaRetBufGuard guard;
	return call1(guard.buf, a1);
}

LuaValue LuaCallable::call2(const LuaValue& a1, const LuaValue& a2) {
	LuaRetBufGuard guard;
	return call2(guard.buf, a1, a2);
}

LuaValue LuaCallable::call3(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) {
	LuaRetBufGuard guard;
	return call3(guard.buf, a1, a2, a3);
}

void LuaCallable::call0_discard() {
	LuaRetBufGuard guard;
	(void)call0(guard.buf);
}

void LuaCallable::call1_discard(const LuaValue& a1) {
	LuaRetBufGuard guard;
	(void)call1(guard.buf, a1);
}

void LuaCallable::call2_discard(const LuaValue& a1, const LuaValue& a2) {
	LuaRetBufGuard guard;
	(void)call2(guard.buf, a1, a2);
}

void LuaCallable::call3_discard(const LuaValue& a1, const LuaValue& a2, const LuaValue& a3) {
	LuaRetBufGuard guard;
	(void)call3(guard.buf, a1, a2, a3);
}

void lua_xpcall(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 2) [[unlikely]] throw std::runtime_error("bad argument #2 to 'xpcall' (value expected)");
	LuaValue func = args[0];
	LuaValue errh = args[1];

	out.clear();

	try {
		// Execute
		LuaValueVector res;
		// Note: we can't write directly to 'out' yet because on error we need to clear it,
		// and on success we need to prepend 'true'.

		call_lua_value(func, args + 2, n_args - 2, res);

		out.reserve(res.size() + 1);
		out.push_back(true);
		out.insert(out.end(), res.begin(), res.end());
	}
	catch (const std::exception& e) {
		out.clear();
		out.push_back(false);

		switch (errh.index()) {
			case INDEX_FUNCTION:
			case INDEX_CFUNCTION: {
				LuaValue err_msg = std::string(e.what());
				LuaValueVector err_res;
				call_lua_value(errh, &err_msg, 1, err_res);
				out.push_back(err_res.empty() ? LuaValue() : err_res[0]);
				break;
			}
			default:
				out.push_back(std::string(e.what()));
				break;
		}
	}
}

void lua_assert(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	if (n_args < 1) [[unlikely]] throw std::runtime_error("bad argument #1 to 'assert' (value expected)");

	if (!is_lua_truthy(args[0])) {
		LuaValue msg = (n_args > 1) ? args[1] : LuaValue(std::string_view("assertion failed!"));
		std::string err_msg = "assertion failed!";
		switch (msg.index()) {
			case INDEX_STRING: err_msg = std::string(msg.get<std::string_view>()); break;
			default: break;
		}
		throw std::runtime_error(err_msg);
	}

	out.clear();
	for (size_t i = 0; i < n_args; i++) {
		out.push_back(args[i]);
	}
}

void lua_warn(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	for (size_t i = 0; i < n_args; i++) {
		std::cerr << to_cpp_string(args[i]);
	}
	std::cerr << std::endl;
	out.clear();
	out.push_back(LuaValue());
}

// These are placeholders as requested, implementation depends on FS
void lua_load(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	throw std::runtime_error("load not supported");
}

void lua_loadfile(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	throw std::runtime_error("loadfile not supported");
}

void lua_dofile(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	throw std::runtime_error("dofile not supported");
}

void lua_collectgarbage(const LuaValue* args, size_t n_args, LuaValueVector& out) {
	out.clear();
	const std::string_view option = n_args > 0 && args[0].index() == INDEX_STRING
		? args[0].get<std::string_view>() : std::string_view("collect");
	if (option == "collect") {
		(void)luax_gc_collect();
		LuaObjectPool::cleanup();
		out.push_back(LuaValue(0LL));
	} else if (option == "step") {
		const auto budget = n_args > 1
			? static_cast<std::size_t>(std::max(1LL, get_integer(args[1])))
			: std::size_t{64};
		out.push_back(LuaValue(luax_gc_step(budget) != 0));
	} else if (option == "stop") {
		luax_gc_set_running(false);
		out.push_back(LuaValue(0LL));
	} else if (option == "restart") {
		luax_gc_set_running(true);
		out.push_back(LuaValue(0LL));
	} else if (option == "isrunning") {
		out.push_back(LuaValue(luax_gc_is_running()));
	} else if (option == "count") {
		out.push_back(LuaValue(
			static_cast<double>(LuaObjectPool::reserved_bytes()) / 1024.0));
	} else {
		throw std::runtime_error("bad argument #1 to 'collectgarbage' (invalid option '" +
			std::string(option) + "')");
	}
}

namespace {

struct ReturnBuffers {
	std::array<LuaValueVector, 8> inline_buffers;
	std::optional<std::deque<LuaValueVector>> overflow;
	size_t depth{0};
};

thread_local ReturnBuffers return_buffers;

} // namespace

LuaValueVector& luax_get_ret_buf() {
	auto& buffers = return_buffers;
	if (buffers.depth < buffers.inline_buffers.size()) [[likely]] {
		auto& result = buffers.inline_buffers[buffers.depth++];
		result.clear();
		return result;
	}
	if (!buffers.overflow) buffers.overflow.emplace();
	const auto index = buffers.depth - buffers.inline_buffers.size();
	if (index == buffers.overflow->size()) buffers.overflow->emplace_back();
	auto& result = (*buffers.overflow)[index];
	++buffers.depth;
	result.clear();
	return result;
}

void luax_release_ret_buf() {
	if (return_buffers.depth != 0) --return_buffers.depth;
}

void luax_flush_thread_pool() {
	LuaObjectPool::cleanup();
}

void luax_cleanup() {
	luax_capi_shutdown();
	if (_G) {
		auto* globals = _G;
		_G = nullptr;
		globals->release();
	}
	(void)luax_gc_collect();
	LuaObjectPool::cleanup();
	get_string_pool().clear();
	LuaObjectPool::shutdown();
}
LuaValue lua_get_member(LuaObject* base, long long key) {
	if (!base) return LuaValue();
	return base->get_item(static_cast<double>(key));
}
