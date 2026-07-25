#ifndef FLAT_LUA_MAP_HPP
#define FLAT_LUA_MAP_HPP

#include "lua_value.hpp"

#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

// Compact open-addressed storage for the hash portion of Lua tables. Slots are
// kept in one contiguous allocation; insertions may move every slot, so callers
// must continue to use LuaObject::layout_version before reusing cached addresses.
class LuaFlatMap {
public:
	struct Slot {
		LuaValue first;
		LuaValue second;
		std::uint8_t state{0};
	};

	template <bool IsConst>
	class Iterator {
		using Storage = std::conditional_t<
			IsConst, const std::vector<Slot, PoolAllocator<Slot>>,
			std::vector<Slot, PoolAllocator<Slot>>>;
		using BaseIterator = std::conditional_t<
			IsConst, typename Storage::const_iterator, typename Storage::iterator>;

	public:
		using iterator_category = std::forward_iterator_tag;
		using value_type = Slot;
		using difference_type = std::ptrdiff_t;
		using pointer = std::conditional_t<IsConst, const Slot*, Slot*>;
		using reference = std::conditional_t<IsConst, const Slot&, Slot&>;

		Iterator() = default;
		Iterator(BaseIterator current, BaseIterator end) : current_(current), end_(end) {
			skip_empty();
		}
		template <bool Other, std::enable_if_t<IsConst && !Other, int> = 0>
		Iterator(const Iterator<Other>& other)
			: current_(other.current_), end_(other.end_) {}

		reference operator*() const { return *current_; }
		pointer operator->() const { return std::addressof(*current_); }
		Iterator& operator++() {
			++current_;
			skip_empty();
			return *this;
		}
		Iterator operator++(int) {
			Iterator copy = *this;
			++*this;
			return copy;
		}
		friend bool operator==(const Iterator& left, const Iterator& right) {
			return left.current_ == right.current_;
		}
		friend bool operator!=(const Iterator& left, const Iterator& right) {
			return !(left == right);
		}

	private:
		template <bool>
		friend class Iterator;
		void skip_empty() {
			while (current_ != end_ && current_->state != OCCUPIED) ++current_;
		}
		BaseIterator current_{};
		BaseIterator end_{};
	};

	using iterator = Iterator<false>;
	using const_iterator = Iterator<true>;

	LuaFlatMap() = default;
	LuaFlatMap(const LuaFlatMap&) = delete;
	LuaFlatMap& operator=(const LuaFlatMap&) = delete;

	[[nodiscard]] bool empty() const noexcept { return size_ == 0; }
	[[nodiscard]] std::size_t size() const noexcept { return size_; }
	iterator begin() { return iterator(slots_.begin(), slots_.end()); }
	iterator end() { return iterator(slots_.end(), slots_.end()); }
	const_iterator begin() const { return const_iterator(slots_.begin(), slots_.end()); }
	const_iterator end() const { return const_iterator(slots_.end(), slots_.end()); }

	template <typename Key>
	iterator find(const Key& key) {
		const auto index = find_index(key);
		return index == npos ? end() : iterator(slots_.begin() + index, slots_.end());
	}
	template <typename Key>
	const_iterator find(const Key& key) const {
		const auto index = find_index(key);
		return index == npos ? end() : const_iterator(slots_.begin() + index, slots_.end());
	}

	template <typename Key>
	std::size_t erase(const Key& key) {
		const auto index = find_index(key);
		if (index == npos) return 0;
		auto& slot = slots_[index];
		slot.first = LuaValue();
		slot.second = LuaValue();
		slot.state = TOMBSTONE;
		--size_;
		++tombstones_;
		if (size_ == 0) {
			slots_.clear();
			tombstones_ = 0;
		} else if (tombstones_ > size_) {
			rehash(slots_.size());
		}
		return 1;
	}

	template <typename Key, typename Value>
	std::pair<iterator, bool> emplace(Key&& key, Value&& value) {
		ensure_insert_capacity();
		auto [index, found] = insertion_index(key);
		if (found) return {iterator(slots_.begin() + index, slots_.end()), false};
		auto& slot = slots_[index];
		if (slot.state == TOMBSTONE) --tombstones_;
		slot.first = LuaValue(std::forward<Key>(key));
		slot.second = LuaValue(std::forward<Value>(value));
		slot.state = OCCUPIED;
		++size_;
		return {iterator(slots_.begin() + index, slots_.end()), true};
	}

	LuaValue& operator[](const LuaValue& key) {
		auto [position, inserted] = emplace(key, LuaValue());
		(void)inserted;
		return position->second;
	}

	void clear() {
		slots_.clear();
		size_ = 0;
		tombstones_ = 0;
	}

private:
	static constexpr std::uint8_t EMPTY = 0;
	static constexpr std::uint8_t OCCUPIED = 1;
	static constexpr std::uint8_t TOMBSTONE = 2;
	static constexpr std::size_t npos = static_cast<std::size_t>(-1);
	static constexpr std::size_t INITIAL_CAPACITY = 16;

	template <typename Key>
	std::size_t find_index(const Key& key) const {
		if (slots_.empty()) return npos;
		const auto mask = slots_.size() - 1;
		auto index = LuaValueHash{}(key) & mask;
		for (std::size_t probes = 0; probes < slots_.size(); ++probes) {
			const auto& slot = slots_[index];
			if (slot.state == EMPTY) return npos;
			if (slot.state == OCCUPIED && LuaValueEq{}(slot.first, key)) return index;
			index = (index + 1) & mask;
		}
		return npos;
	}

	template <typename Key>
	std::pair<std::size_t, bool> insertion_index(const Key& key) const {
		const auto mask = slots_.size() - 1;
		auto index = LuaValueHash{}(key) & mask;
		auto first_tombstone = npos;
		for (;;) {
			const auto& slot = slots_[index];
			if (slot.state == EMPTY) {
				return {first_tombstone == npos ? index : first_tombstone, false};
			}
			if (slot.state == TOMBSTONE) {
				if (first_tombstone == npos) first_tombstone = index;
			} else if (LuaValueEq{}(slot.first, key)) {
				return {index, true};
			}
			index = (index + 1) & mask;
		}
	}

	void ensure_insert_capacity() {
		if (slots_.empty()) {
			rehash(INITIAL_CAPACITY);
		} else if ((size_ + tombstones_ + 1) * 10 >= slots_.size() * 7) {
			rehash(slots_.size() * 2);
		}
	}

	void rehash(std::size_t capacity) {
		std::vector<Slot, PoolAllocator<Slot>> previous = std::move(slots_);
		slots_.clear();
		slots_.resize(capacity);
		size_ = 0;
		tombstones_ = 0;
		for (auto& slot : previous) {
			if (slot.state != OCCUPIED) continue;
			auto [index, found] = insertion_index(slot.first);
			(void)found;
			auto& destination = slots_[index];
			destination.first = std::move(slot.first);
			destination.second = std::move(slot.second);
			destination.state = OCCUPIED;
			++size_;
		}
	}

	std::vector<Slot, PoolAllocator<Slot>> slots_;
	std::size_t size_{0};
	std::size_t tombstones_{0};
};

#endif
