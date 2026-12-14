//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/utils/weighted_search.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/operator/add.hpp"
#include "duckpgq/common.hpp"
#include "duckpgq/core/utils/memory_reservation.hpp"

#include <algorithm>
#include <type_traits>

namespace duckdb {

//! Throws when a weight is negative or NaN: the searches over weighted CSRs need non-negative edge weights.
template <class T>
void CheckNonNegativeWeights(const vector<T> &weights, const char *function_name) {
	for (auto weight : weights) {
		// The negated comparison also rejects NaN.
		if (!(weight >= T(0))) {
			throw InvalidInputException("%s requires non-negative edge weights, found the weight %s", function_name,
			                            Value::CreateValue<T>(weight).ToString());
		}
	}
}

//! The length of a path extended by an edge; throws when an integer length overflows BIGINT.
template <class T>
T AddPathLength(T length, T weight, const char *function_name) {
	if constexpr (std::is_integral<T>::value) {
		T result;
		if (!TryAddOperator::Operation<T, T, T>(length, weight, result)) {
			throw OutOfRangeException("%s: the length of a path overflows BIGINT", function_name);
		}
		return result;
	} else {
		return length + weight;
	}
}

//! A binary min-heap of (key, vertex) whose buffer is counted against memory_limit before it grows.
template <class K>
class WeightedSearchHeap {
public:
	using entry_t = pair<K, int64_t>;

	explicit WeightedSearchHeap(ClientContext &context) : memory(context) {
	}
	bool Empty() const {
		return entries.empty();
	}
	void Push(K key, int64_t vertex) {
		if (entries.size() == entries.capacity()) {
			auto capacity = MaxValue<idx_t>(INITIAL_CAPACITY, 2 * entries.capacity());
			memory.Resize(capacity * sizeof(entry_t));
			entries.reserve(capacity);
		}
		entries.emplace_back(key, vertex);
		std::push_heap(entries.begin(), entries.end(), EntryGreater());
	}
	entry_t Pop() {
		std::pop_heap(entries.begin(), entries.end(), EntryGreater());
		auto top = entries.back();
		entries.pop_back();
		return top;
	}

private:
	//! Orders entries so that the one with the smallest key is on top.
	struct EntryGreater {
		bool operator()(const entry_t &left, const entry_t &right) const {
			return left > right;
		}
	};

	static constexpr idx_t INITIAL_CAPACITY = 1024;
	vector<entry_t> entries;
	DuckPGQMemoryReservation memory;
};

} // namespace duckdb
