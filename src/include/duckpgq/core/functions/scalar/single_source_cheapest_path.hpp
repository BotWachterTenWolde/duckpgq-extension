//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/functions/scalar/single_source_cheapest_path.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once
#include "duckdb/common/operator/add.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckpgq/common.hpp"
#include "duckpgq/core/utils/compressed_sparse_row.hpp"
#include "duckpgq/core/utils/memory_reservation.hpp"

#include <type_traits>

namespace duckdb {

//! The distances from one source vertex, shared by all copies of the bind data so that the search runs once per query.
struct SingleSourceCheapestPathState {
	explicit SingleSourceCheapestPathState(ClientContext &context) : memory(context) {
	}

	//! Sizes reached and dist for vertex_count vertices, counted against memory_limit.
	template <class T>
	void Allocate(int64_t vertex_count, vector<T> &dist) {
		memory.Resize(BitmapBytes(vertex_count) + NumericCast<idx_t>(vertex_count) * sizeof(T));
		reached.assign(vertex_count, false);
		dist.assign(vertex_count, T(0));
	}
	static idx_t BitmapBytes(int64_t count) {
		return (NumericCast<idx_t>(count) + 7) / 8;
	}

	mutex lock;
	bool computed = false;
	int64_t source = -1;
	//! Per vertex: whether the source reaches it, and the length of the cheapest path to it.
	vector<bool> reached;
	vector<int64_t> dist_bigint;
	vector<double> dist_double;
	//! The memory of reached and of the distances, released with the state at the end of the query.
	DuckPGQMemoryReservation memory;
};

//! A search that fills `dist` and `state.reached` with the cheapest path lengths from `source` over `weights`.
template <class T>
using SingleSourceCheapestPathSearch = void (*)(ClientContext &context, const CSR &csr, int64_t vertex_count,
                                                int64_t source, const vector<T> &weights,
                                                SingleSourceCheapestPathState &state, vector<T> &dist);

//! The search of a single-source cheapest-path scalar function, for integer and for floating-point weights.
struct SingleSourceCheapestPathInfo final : ScalarFunctionInfo {
	SingleSourceCheapestPathInfo(SingleSourceCheapestPathSearch<int64_t> search_bigint,
	                             SingleSourceCheapestPathSearch<double> search_double)
	    : search_bigint(search_bigint), search_double(search_double) {
	}

	SingleSourceCheapestPathSearch<int64_t> search_bigint;
	SingleSourceCheapestPathSearch<double> search_double;
};

//! The length of a path extended by one edge; an integer length that leaves BIGINT is an error of `function_name`.
template <class T>
T ExtendPathLength(const char *function_name, T length, T weight) {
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

//! name(csr_id, source rowid, vertex rowid, integer_weights): the length of the cheapest path from the source to the
//! vertex in the weighted CSR, or NULL when there is none. The search runs once per query, on the first chunk.
ScalarFunction CreateSingleSourceCheapestPathFunction(Identifier name,
                                                      SingleSourceCheapestPathSearch<int64_t> search_bigint,
                                                      SingleSourceCheapestPathSearch<double> search_double);

} // namespace duckdb
