#ifndef LUA_VALUE_HPP
#define LUA_VALUE_HPP

#include <array>
#include <string>
#include <string_view>
#include <memory>
#include <cstring>
#include <cstdint>
#include <variant>
#include <vector>
#include <initializer_list>
#include <iterator>
#include <algorithm>
#include <stdexcept>
#include <type_traits>
#include "pool_allocator.hpp"

#if defined(_MSC_VER)
#define LUAX_FORCE_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define LUAX_FORCE_INLINE inline __attribute__((always_inline))
#else
#define LUAX_FORCE_INLINE inline
#endif

// Forward declarations for types used in LuaValue
class LuaObject;
class LuaTableArray;
struct LuaCallable;
class LuaCoroutine;
struct LuaString;
class LuaValue;
class LuaRefCounted;

using LuaGCVisitor = void (*)(LuaRefCounted*, void*);
void luax_gc_register(LuaRefCounted* object);
void luax_gc_unregister(LuaRefCounted* object) noexcept;
void luax_gc_buffer(LuaRefCounted* object) noexcept;
void luax_gc_allocation_checkpoint(std::size_t bytes);
std::size_t luax_gc_collect();
std::size_t luax_gc_step(std::size_t budget = 64);
std::size_t luax_gc_live_count() noexcept;
bool luax_gc_is_running() noexcept;
void luax_gc_set_running(bool enabled) noexcept;
void luax_gc_visit_value(const LuaValue& value, LuaGCVisitor visitor, void* context);

// Fast C function dispatch type
typedef void (*LuaCFunctionPtr)(const void*, size_t, void*);
struct LuaCFunction {
    LuaCFunctionPtr ptr;
    bool operator==(const LuaCFunction& other) const { return ptr == other.ptr; }
};

#define LUA_C_FUNC(f) LuaCFunction{(LuaCFunctionPtr)(f)}

enum LuaTypeIndex {
	INDEX_NIL = 0,
	INDEX_BOOLEAN = 1,
	INDEX_DOUBLE = 2,
	INDEX_INTEGER = 3,
	INDEX_STRING = 4,
	INDEX_OBJECT = 5,
	INDEX_FUNCTION = 6,
	INDEX_COROUTINE = 7,
	INDEX_CFUNCTION = 8
};

// NaN Boxing Constants
// scheme: [0, 0xFFF8) -> doubles, [0xFFF8, 0xFFFF] -> tagged values
constexpr uint64_t NAN_MASK = 0xFFF8000000000000ULL;
constexpr uint64_t DOUBLE_NAN = 0x7FF8000000000000ULL;
constexpr uint64_t TAG_MASK = 0xFFFF000000000000ULL;
constexpr uint64_t PAYLOAD_MASK = 0x0000FFFFFFFFFFFFULL;

enum LuaTag : uint64_t {
    TAG_NIL      = 0xFFF8ULL << 48,
    TAG_BOOLEAN  = 0xFFF9ULL << 48,
    TAG_INTEGER  = 0xFFFAULL << 48,
    TAG_STRING   = 0xFFFBULL << 48,
    TAG_OBJECT   = 0xFFFCULL << 48,
    TAG_FUNCTION = 0xFFFDULL << 48,
    TAG_CORO     = 0xFFFEULL << 48,
    TAG_CFUNC    = 0xFFFFULL << 48
};

class LuaRefCounted {
    static constexpr std::uint32_t GC_NO_BUFFER = 0x80000000U;
    static constexpr std::uint32_t REF_COUNT_MASK = 0x7FFFFFFFU;
    static constexpr std::uint32_t GC_UNREGISTERED = UINT32_MAX;
    mutable std::uint32_t ref_state{GC_NO_BUFFER};
    std::uint32_t gc_registry_index_{GC_UNREGISTERED};
    void release_slow(std::uint32_t remaining) const;
    friend void luax_gc_register(LuaRefCounted*);
    friend void luax_gc_unregister(LuaRefCounted*) noexcept;
    friend struct LuaGCState;
public:
    LuaRefCounted() = default;
    // Each copy starts with an independent reference count and registry position.
    LuaRefCounted(const LuaRefCounted&) noexcept {}
    LuaRefCounted& operator=(const LuaRefCounted&) noexcept { return *this; }
    virtual ~LuaRefCounted() {
        if (gc_is_registered()) luax_gc_unregister(this);
    }
    LUAX_FORCE_INLINE void retain() const { ++ref_state; }
    LUAX_FORCE_INLINE void release() const {
        const std::uint32_t remaining = --ref_state;
        if (remaining < GC_NO_BUFFER + 1U) [[unlikely]]
            release_slow(remaining);
    }
    int get_ref_count() const {
        return static_cast<int>(ref_state & REF_COUNT_MASK);
    }
    virtual bool gc_is_container() const noexcept { return false; }
    virtual void gc_trace(LuaGCVisitor, void*) const {}
    virtual void gc_clear() {}
    bool gc_is_buffered() const noexcept { return (ref_state & GC_NO_BUFFER) != 0; }
    void gc_set_buffered(bool value) const noexcept {
        if (value) ref_state |= GC_NO_BUFFER;
        else if (gc_is_registered()) ref_state &= ~GC_NO_BUFFER;
    }
    bool gc_is_registered() const noexcept { return gc_registry_index_ != GC_UNREGISTERED; }
};

class LuaValue {
    uint64_t data;

    LUAX_FORCE_INLINE LuaRefCounted* reference() const {
        // Interned strings have a tagged pointer. Ref-counted objects are aligned.
        if (data < TAG_STRING || data >= TAG_CFUNC || (data & 1ULL)) return nullptr;
        return reinterpret_cast<LuaRefCounted*>(data & PAYLOAD_MASK);
    }

    LUAX_FORCE_INLINE void retain() const {
        if (auto* ptr = reference()) ptr->retain();
    }

    LUAX_FORCE_INLINE void release() const {
        if (auto* ptr = reference()) ptr->release();
    }

public:
    // Constructors
    LuaValue() : data(TAG_NIL) {}
    LuaValue(std::monostate) : data(TAG_NIL) {}
    LuaValue(bool b) : data(TAG_BOOLEAN | (b ? 1 : 0)) {}
    LuaValue(double d) {
        std::memcpy(&data, &d, sizeof(double));
        if ((data & NAN_MASK) == NAN_MASK) data = DOUBLE_NAN;
    }
    LuaValue(long long i) {
        if (i >= -(1LL << 47) && i < (1LL << 47)) {
            data = TAG_INTEGER | (static_cast<uint64_t>(i) & PAYLOAD_MASK);
        } else {
            double d = static_cast<double>(i);
            std::memcpy(&data, &d, sizeof(double));
        }
    }
    
    LuaValue(LuaObject* obj);
    LuaValue(LuaCallable* func);
    LuaValue(LuaCoroutine* coro);
    LuaValue(LuaCFunction cfunc) : data(TAG_CFUNC | (reinterpret_cast<uint64_t>(cfunc.ptr) & PAYLOAD_MASK)) {}
    LuaValue(const std::string& s);
    LuaValue(std::string&& s);
    LuaValue(std::string_view sv);
    LuaValue(const char* s) : LuaValue(std::string_view(s ? s : "")) {}

    LuaValue(const LuaValue& other) : data(other.data) { retain(); }
    LuaValue(LuaValue&& other) noexcept : data(other.data) { other.data = TAG_NIL; }
    
    ~LuaValue() { release(); }

    LuaValue& operator=(const LuaValue& other) {
        if (this != &other) {
            uint64_t old_data = data;
            data = other.data;
            retain();
            // Assign then release to handle self-assignment correctly if we weren't checking it
            uint64_t temp = data;
            data = old_data;
            release();
            data = temp;
        }
        return *this;
    }
    
    LuaValue& operator=(LuaValue&& other) noexcept {
        if (this != &other) {
            release();
            data = other.data;
            other.data = TAG_NIL;
        }
        return *this;
    }

    LUAX_FORCE_INLINE size_t index() const {
        if (data < NAN_MASK) return INDEX_DOUBLE;
        static constexpr uint8_t tag_to_index[8] = {
            INDEX_NIL,        // 0xFFF8
            INDEX_BOOLEAN,    // 0xFFF9
            INDEX_INTEGER,    // 0xFFFA
            INDEX_STRING,     // 0xFFFB
            INDEX_OBJECT,     // 0xFFFC
            INDEX_FUNCTION,   // 0xFFFD
            INDEX_COROUTINE,  // 0xFFFE
            INDEX_CFUNCTION   // 0xFFFF
        };
        return tag_to_index[(data >> 48) - 0xFFF8];
    }

    LUAX_FORCE_INLINE bool is_nil() const { return (data & TAG_MASK) == TAG_NIL; }
    LUAX_FORCE_INLINE bool is_number() const {
        return data < NAN_MASK || (data & TAG_MASK) == TAG_INTEGER;
    }
    
    template <typename T> T get() const;
    bool operator==(const LuaValue& other) const;
    bool operator!=(const LuaValue& other) const { return !(*this == other); }

    LUAX_FORCE_INLINE uint64_t raw_data() const { return data; }
    static LuaValue from_raw(uint64_t d) { LuaValue v; v.data = d; return v; }
};

struct LuaValueHash {
	using is_transparent = void;
	size_t operator()(const LuaValue& v) const;
	size_t operator()(std::string_view sv) const { return std::hash<std::string_view>{}(sv); }
	size_t operator()(const char* s) const { return std::hash<std::string_view>{}(s); }
};

struct LuaValueEq {
    using is_transparent = void;
    bool operator()(const LuaValue& lhs, const LuaValue& rhs) const;
    bool operator()(const LuaValue& lhs, std::string_view rhs) const;
    bool operator()(std::string_view lhs, const LuaValue& rhs) const { return (*this)(rhs, lhs); }
};

class LuaSmallResults {
public:
	using value_type = LuaValue;
	using allocator_type = PoolAllocator<LuaValue>;
	using size_type = std::size_t;
	using difference_type = std::ptrdiff_t;
	using reference = LuaValue&;
	using const_reference = const LuaValue&;
	using pointer = LuaValue*;
	using const_pointer = const LuaValue*;
	using iterator = LuaValue*;
	using const_iterator = const LuaValue*;
	using reverse_iterator = std::reverse_iterator<iterator>;
	using const_reverse_iterator = std::reverse_iterator<const_iterator>;
	static constexpr size_type INLINE_CAPACITY = 4;

	LuaSmallResults() noexcept {}
	explicit LuaSmallResults(size_type count) { resize(count); }
	LuaSmallResults(size_type count, const LuaValue& value) { assign(count, value); }
	template <typename InputIt, std::enable_if_t<!std::is_integral_v<InputIt>, int> = 0>
	LuaSmallResults(InputIt first, InputIt last) { assign(first, last); }
	LuaSmallResults(std::initializer_list<LuaValue> values) { assign(values); }
	LuaSmallResults(const LuaSmallResults& other) { assign(other.begin(), other.end()); }
	LuaSmallResults(LuaSmallResults&& other) noexcept { move_from(std::move(other)); }
	~LuaSmallResults() { clear(); }

	LuaSmallResults& operator=(const LuaSmallResults& other) {
		if (this != &other) assign(other.begin(), other.end());
		return *this;
	}
	LuaSmallResults& operator=(LuaSmallResults&& other) noexcept {
		if (this != &other) {
			clear();
			overflow_.clear();
			move_from(std::move(other));
		}
		return *this;
	}
	LuaSmallResults& operator=(std::initializer_list<LuaValue> values) {
		assign(values);
		return *this;
	}
	LuaSmallResults& operator=(const LuaTableArray& values);

	[[nodiscard]] bool empty() const noexcept { return size_ == 0; }
	[[nodiscard]] size_type size() const noexcept { return size_; }
	[[nodiscard]] size_type capacity() const noexcept {
		return spilled_ ? overflow_.capacity() : INLINE_CAPACITY;
	}
	LuaValue* data() noexcept { return spilled_ ? overflow_.data() : inline_data(); }
	const LuaValue* data() const noexcept { return spilled_ ? overflow_.data() : inline_data(); }
	iterator begin() noexcept { return data(); }
	iterator end() noexcept { return data() + size_; }
	const_iterator begin() const noexcept { return data(); }
	const_iterator end() const noexcept { return data() + size_; }
	const_iterator cbegin() const noexcept { return begin(); }
	const_iterator cend() const noexcept { return end(); }
	reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
	reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
	const_reverse_iterator rbegin() const noexcept { return const_reverse_iterator(end()); }
	const_reverse_iterator rend() const noexcept { return const_reverse_iterator(begin()); }
	const_reverse_iterator crbegin() const noexcept { return rbegin(); }
	const_reverse_iterator crend() const noexcept { return rend(); }

	LuaValue& operator[](size_type index) noexcept { return data()[index]; }
	const LuaValue& operator[](size_type index) const noexcept { return data()[index]; }
	LuaValue& at(size_type index) {
		if (index >= size_) throw std::out_of_range("LuaSmallResults::at");
		return data()[index];
	}
	const LuaValue& at(size_type index) const {
		if (index >= size_) throw std::out_of_range("LuaSmallResults::at");
		return data()[index];
	}
	LuaValue& front() noexcept { return data()[0]; }
	const LuaValue& front() const noexcept { return data()[0]; }
	LuaValue& back() noexcept { return data()[size_ - 1]; }
	const LuaValue& back() const noexcept { return data()[size_ - 1]; }

	void clear() noexcept {
		if (spilled_) {
			overflow_.clear();
			spilled_ = false;
		} else {
			for (size_type i = 0; i < size_; ++i) inline_data()[i].~LuaValue();
		}
		size_ = 0;
	}

	void reserve(size_type requested) {
		if (requested > INLINE_CAPACITY) spill(requested);
	}
	[[nodiscard]] size_type max_size() const noexcept { return overflow_.max_size(); }
	allocator_type get_allocator() const noexcept { return allocator_type{}; }
	void shrink_to_fit() {
		if (spilled_ && size_ <= INLINE_CAPACITY) {
			resize(size_);
			overflow_.shrink_to_fit();
		}
		else if (spilled_) overflow_.shrink_to_fit();
	}

	void resize(size_type requested) {
		if (requested > INLINE_CAPACITY) {
			spill(requested);
			overflow_.resize(requested);
		} else if (spilled_) {
			LuaValue saved[INLINE_CAPACITY];
			const size_type retained = std::min(requested, size_);
			for (size_type i = 0; i < retained; ++i) saved[i] = std::move(overflow_[i]);
			overflow_.clear();
			spilled_ = false;
			for (size_type i = 0; i < retained; ++i) new (inline_data() + i) LuaValue(std::move(saved[i]));
			for (size_type i = retained; i < requested; ++i) new (inline_data() + i) LuaValue();
		} else {
			if (requested < size_) {
				for (size_type i = requested; i < size_; ++i) inline_data()[i].~LuaValue();
			} else {
				for (size_type i = size_; i < requested; ++i) new (inline_data() + i) LuaValue();
			}
		}
		size_ = requested;
	}
	void resize(size_type requested, const LuaValue& value) {
		if (requested <= size_) {
			resize(requested);
			return;
		}
		reserve(requested);
		while (size_ < requested) push_back(value);
	}

	void push_back(const LuaValue& value) { emplace_value(value); }
	void push_back(LuaValue&& value) { emplace_value(std::move(value)); }
	template <typename... Args>
	LuaValue& emplace_back(Args&&... args) {
		LuaValue value(std::forward<Args>(args)...);
		push_back(std::move(value));
		return back();
	}
	void pop_back() {
		if (size_ == 0) return;
		if (spilled_) overflow_.pop_back();
		else inline_data()[size_ - 1].~LuaValue();
		--size_;
	}

	template <size_type Count>
	void assign_inline(LuaValue (&&values)[Count]) {
		static_assert(Count <= INLINE_CAPACITY);
		clear();
		for (size_type index = 0; index < Count; ++index)
			new (inline_data() + index) LuaValue(std::move(values[index]));
		size_ = Count;
	}

	void assign(std::initializer_list<LuaValue> values) { assign(values.begin(), values.end()); }
	void assign_one(LuaValue value) noexcept {
		clear();
		new (inline_data()) LuaValue(std::move(value));
		size_ = 1;
	}
	void assign(size_type count, const LuaValue& value) {
		if (count == 1) {
			assign_one(value);
			return;
		}
		clear();
		reserve(count);
		for (size_type i = 0; i < count; ++i) push_back(value);
	}
	template <typename InputIt>
	void assign(InputIt first, InputIt last) {
		clear();
		if (first == last) return;
		using Category = typename std::iterator_traits<InputIt>::iterator_category;
		if constexpr (std::is_base_of_v<std::forward_iterator_tag, Category>) {
			const auto distance = std::distance(first, last);
			if (distance > 0) reserve(static_cast<size_type>(distance));
		}
		for (; first != last; ++first) push_back(*first);
	}

	iterator insert(const_iterator position, const LuaValue& value) {
		LuaValue copy = value;
		return insert(position, &copy, &copy + 1);
	}
	iterator insert(const_iterator position, LuaValue&& value) {
		const size_type offset = static_cast<size_type>(position - begin());
		LuaSmallResults tail(begin() + offset, end());
		resize(offset);
		push_back(std::move(value));
		for (auto& item : tail) push_back(std::move(item));
		return begin() + offset;
	}
	iterator insert(const_iterator position, size_type count, const LuaValue& value) {
		const size_type offset = static_cast<size_type>(position - begin());
		LuaValue copy = value;
		LuaSmallResults tail(begin() + offset, end());
		resize(offset);
		for (size_type i = 0; i < count; ++i) push_back(copy);
		for (auto& item : tail) push_back(std::move(item));
		return begin() + offset;
	}
	iterator insert(const_iterator position, std::initializer_list<LuaValue> values) {
		return insert(position, values.begin(), values.end());
	}
	template <typename... Args>
	iterator emplace(const_iterator position, Args&&... args) {
		LuaValue value(std::forward<Args>(args)...);
		return insert(position, std::move(value));
	}

	template <typename InputIt>
	iterator insert(const_iterator position, InputIt first, InputIt last) {
		const size_type offset = static_cast<size_type>(position - begin());
		LuaSmallResults tail;
		tail.assign(begin() + offset, end());
		resize(offset);
		for (; first != last; ++first) push_back(*first);
		for (const auto& value : tail) push_back(value);
		return begin() + offset;
	}

	iterator erase(const_iterator position) {
		const size_type offset = static_cast<size_type>(position - begin());
		for (size_type i = offset + 1; i < size_; ++i) data()[i - 1] = std::move(data()[i]);
		pop_back();
		return begin() + std::min(offset, size_);
	}
	iterator erase(const_iterator first, const_iterator last) {
		const size_type offset = static_cast<size_type>(first - begin());
		const size_type count = static_cast<size_type>(last - first);
		for (size_type i = offset + count; i < size_; ++i) data()[i - count] = std::move(data()[i]);
		for (size_type i = 0; i < count; ++i) pop_back();
		return begin() + std::min(offset, size_);
	}
	void swap(LuaSmallResults& other) noexcept {
		if (this == &other) return;
		LuaSmallResults temporary(std::move(*this));
		*this = std::move(other);
		other = std::move(temporary);
	}

private:
	template <typename T>
	void emplace_value(T&& value) {
		if (!spilled_ && size_ < INLINE_CAPACITY) {
			new (inline_data() + size_) LuaValue(std::forward<T>(value));
			++size_;
			return;
		}
		if (!spilled_) spill(std::max<size_type>(INLINE_CAPACITY * 2, size_ + 1));
		overflow_.push_back(std::forward<T>(value));
		++size_;
	}

	void spill(size_type requested) {
		if (!spilled_) {
			overflow_.clear();
			overflow_.reserve(requested);
			for (size_type i = 0; i < size_; ++i) {
				overflow_.push_back(std::move(inline_data()[i]));
				inline_data()[i].~LuaValue();
			}
			spilled_ = true;
		} else {
			overflow_.reserve(requested);
		}
	}

	void move_from(LuaSmallResults&& other) {
		size_ = other.size_;
		spilled_ = other.spilled_;
		if (spilled_) {
			overflow_ = std::move(other.overflow_);
		} else {
			for (size_type i = 0; i < size_; ++i) {
				new (inline_data() + i) LuaValue(std::move(other.inline_data()[i]));
				other.inline_data()[i].~LuaValue();
			}
		}
		other.size_ = 0;
		other.spilled_ = false;
	}

	LuaValue* inline_data() noexcept {
		return std::launder(reinterpret_cast<LuaValue*>(inline_storage_));
	}
	const LuaValue* inline_data() const noexcept {
		return std::launder(reinterpret_cast<const LuaValue*>(inline_storage_));
	}

	alignas(LuaValue) std::byte inline_storage_[sizeof(LuaValue) * INLINE_CAPACITY];
	std::vector<LuaValue, PoolAllocator<LuaValue>> overflow_;
	size_type size_{0};
	bool spilled_{false};
};

using LuaValueVector = LuaSmallResults;
typedef void (*LuaCFunctionTyped)(const LuaValue*, size_t, LuaValueVector&);

// Declarations of specializations to avoid instantiation order issues
template <> bool LuaValue::get<bool>() const;
template <> double LuaValue::get<double>() const;
template <> long long LuaValue::get<long long>() const;
template <> std::string_view LuaValue::get<std::string_view>() const;
template <> std::string LuaValue::get<std::string>() const;
template <> LuaObject* LuaValue::get<LuaObject*>() const;
template <> LuaCallable* LuaValue::get<LuaCallable*>() const;
template <> LuaCoroutine* LuaValue::get<LuaCoroutine*>() const;
template <> LuaCFunction LuaValue::get<LuaCFunction>() const;

// Basic template getters for primitives (no dependencies)
template <> LUAX_FORCE_INLINE bool LuaValue::get<bool>() const { return data & 1; }

template <> LUAX_FORCE_INLINE long long LuaValue::get<long long>() const {
    if ((data & TAG_MASK) == TAG_INTEGER) {
        uint64_t payload = data & PAYLOAD_MASK;
        if (payload & (1ULL << 47)) payload |= TAG_MASK; // Sign extend
        return static_cast<long long>(payload);
    }
    return static_cast<long long>(get<double>());
}

template <> inline double LuaValue::get<double>() const {
    if ((data & TAG_MASK) == TAG_INTEGER) return static_cast<double>(get<long long>());
    double d;
    std::memcpy(&d, &data, sizeof(double));
    return d;
}

inline bool LuaValueEq::operator()(const LuaValue& lhs, const LuaValue& rhs) const {
    const auto left = lhs.raw_data();
    const auto right = rhs.raw_data();
    if (left == right) {
        constexpr uint64_t double_magnitude_mask = 0x7FFFFFFFFFFFFFFFULL;
        constexpr uint64_t infinity = 0x7FF0000000000000ULL;
        return left >= TAG_NIL || (left & double_magnitude_mask) <= infinity;
    }

    const auto left_tag = left & TAG_MASK;
    const auto right_tag = right & TAG_MASK;
    if (left_tag == TAG_STRING && right_tag == TAG_STRING) {
        // Distinct interned strings have distinct contents. Owned strings
        // still compare by content, including against an interned key.
        return !(left & right & 1ULL) && lhs.get<std::string_view>() == rhs.get<std::string_view>();
    }

    if ((left < TAG_NIL || left_tag == TAG_INTEGER) &&
        (right < TAG_NIL || right_tag == TAG_INTEGER)) {
        return lhs.get<double>() == rhs.get<double>();
    }
    return false;
}

// Compatibility overloads for std::get
namespace std {
    template <typename T>
    inline T get(const LuaValue& v) { return v.get<T>(); }

    template <size_t I>
    inline auto get(const LuaValue& v) {
        if constexpr (I == INDEX_NIL) return LuaValue();
        else if constexpr (I == INDEX_BOOLEAN) return v.get<bool>();
        else if constexpr (I == INDEX_DOUBLE) return v.get<double>();
        else if constexpr (I == INDEX_INTEGER) return v.get<long long>();
        else if constexpr (I == INDEX_STRING) return v.get<std::string_view>();
        else if constexpr (I == INDEX_OBJECT) return v.get<LuaObject*>();
        else if constexpr (I == INDEX_FUNCTION) return v.get<LuaCallable*>();
        else if constexpr (I == INDEX_COROUTINE) return v.get<LuaCoroutine*>();
        else if constexpr (I == INDEX_CFUNCTION) return v.get<LuaCFunction>();
    }
}

#endif // LUA_VALUE_HPP
