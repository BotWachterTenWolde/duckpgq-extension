#include "duckpgq/common.hpp"
#include "duckpgq/core/functions/scalar/single_source_cheapest_path.hpp"
#include <duckpgq/core/functions/scalar.hpp>
#include <algorithm>

namespace duckdb {

template <class T>
static void CheckWeights(const vector<T> &weights) {
	for (auto weight : weights) {
		// The negated comparison also rejects NaN.
		if (!(weight >= T(0))) {
			throw InvalidInputException("dijkstra requires non-negative edge weights, found the weight %s",
			                            Value::CreateValue<T>(weight).ToString());
		}
	}
}

//! Orders heap entries so that the one with the smallest distance is on top.
template <class T>
struct DijkstraEntryGreater {
	bool operator()(const pair<T, int64_t> &left, const pair<T, int64_t> &right) const {
		return left > right;
	}
};

//! A binary min-heap of (distance, vertex) whose buffer is counted against memory_limit before it grows.
template <class T>
class DijkstraHeap {
public:
	using entry_t = pair<T, int64_t>;

	explicit DijkstraHeap(ClientContext &context) : memory(context) {
	}
	bool Empty() const {
		return entries.empty();
	}
	void Push(T distance, int64_t vertex) {
		if (entries.size() == entries.capacity()) {
			auto capacity = MaxValue<idx_t>(INITIAL_CAPACITY, 2 * entries.capacity());
			memory.Resize(capacity * sizeof(entry_t));
			entries.reserve(capacity);
		}
		entries.emplace_back(distance, vertex);
		std::push_heap(entries.begin(), entries.end(), DijkstraEntryGreater<T>());
	}
	entry_t Pop() {
		std::pop_heap(entries.begin(), entries.end(), DijkstraEntryGreater<T>());
		auto top = entries.back();
		entries.pop_back();
		return top;
	}

private:
	static constexpr idx_t INITIAL_CAPACITY = 1024;
	vector<entry_t> entries;
	DuckPGQMemoryReservation memory;
};

//! Dijkstra's algorithm with a binary heap. Entries that a shorter distance has superseded are skipped when popped.
template <class T>
static void RunDijkstra(ClientContext &context, const CSR &csr, int64_t vertex_count, int64_t source,
                        const vector<T> &weights, SingleSourceCheapestPathState &state, vector<T> &dist) {
	CheckWeights(weights);
	state.Allocate(vertex_count, dist);
	auto &reached = state.reached;
	DuckPGQMemoryReservation settled_memory(context);
	settled_memory.Reserve(SingleSourceCheapestPathState::BitmapBytes(vertex_count));
	vector<bool> settled(vertex_count, false);
	DijkstraHeap<T> queue(context);
	reached[source] = true;
	queue.Push(T(0), source);
	while (!queue.Empty()) {
		context.InterruptCheck();
		auto top = queue.Pop();
		auto vertex = top.second;
		if (settled[vertex]) {
			continue;
		}
		settled[vertex] = true;
		for (int64_t index = csr.v[vertex]; index < csr.v[vertex + 1]; index++) {
			auto neighbour = csr.e[index];
			if (settled[neighbour]) {
				continue;
			}
			auto candidate = ExtendPathLength<T>("dijkstra", top.first, weights[index]);
			if (!reached[neighbour] || candidate < dist[neighbour]) {
				reached[neighbour] = true;
				dist[neighbour] = candidate;
				queue.Push(candidate, neighbour);
			}
		}
	}
}

//------------------------------------------------------------------------------
// Register functions
//------------------------------------------------------------------------------
void CoreScalarFunctions::RegisterDijkstraScalarFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(
	    CreateSingleSourceCheapestPathFunction("dijkstra", RunDijkstra<int64_t>, RunDijkstra<double>));
}

} // namespace duckdb
