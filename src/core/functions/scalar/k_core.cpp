#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckpgq/common.hpp"
#include "duckpgq/core/functions/function_data/k_core_function_data.hpp"
#include "duckpgq/core/utils/duckpgq_utils.hpp"

#include <duckpgq/core/functions/scalar.hpp>

namespace duckdb {

// Core number of every vertex of an undirected CSR, by the bucket algorithm of Batagelj and Zaversnik
// (O(n + m)): vertices are processed in order of their remaining degree, and processing a vertex lowers the
// remaining degree of each neighbour that still has a higher one. The degree a vertex has when it is processed is its
// core number. A self-loop is not a neighbour. The undirected CSR holds each neighbour of a vertex once, so parallel
// edges and the two directions of a pair are already merged.
static void ComputeCoreNumbers(const std::atomic<int64_t> *v, const vector<int64_t> &e, int64_t n,
                               vector<int64_t> &deg) {
	deg.assign(n, 0);
	int64_t max_degree = 0;
	for (int64_t i = 0; i < n; i++) {
		int64_t d = 0;
		for (int64_t offset = v[i]; offset < v[i + 1]; offset++) {
			if (e[offset] != i) {
				d++;
			}
		}
		deg[i] = d;
		max_degree = MaxValue(max_degree, d);
	}

	// bin[d]: first position in `vert` of the vertices with remaining degree d.
	vector<int64_t> bin(max_degree + 1, 0);
	for (int64_t i = 0; i < n; i++) {
		bin[deg[i]]++;
	}
	int64_t start = 0;
	for (int64_t d = 0; d <= max_degree; d++) {
		int64_t count = bin[d];
		bin[d] = start;
		start += count;
	}
	vector<int64_t> vert(n);
	vector<int64_t> pos(n);
	for (int64_t i = 0; i < n; i++) {
		pos[i] = bin[deg[i]];
		vert[pos[i]] = i;
		bin[deg[i]]++;
	}
	for (int64_t d = max_degree; d > 0; d--) {
		bin[d] = bin[d - 1];
	}
	bin[0] = 0;

	for (int64_t i = 0; i < n; i++) {
		int64_t vertex = vert[i];
		for (int64_t offset = v[vertex]; offset < v[vertex + 1]; offset++) {
			int64_t u = e[offset];
			if (u == vertex || deg[u] <= deg[vertex]) {
				continue;
			}
			// Move u to the front of its bucket, then shrink that bucket by one so u lands in the one below.
			int64_t du = deg[u];
			int64_t pu = pos[u];
			int64_t pw = bin[du];
			int64_t w = vert[pw];
			if (u != w) {
				pos[u] = pw;
				vert[pu] = w;
				pos[w] = pu;
				vert[pw] = u;
			}
			bin[du]++;
			deg[u]--;
		}
	}
}

static void KCoreFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &info = func_expr.BindInfo()->Cast<KCoreFunctionData>();
	auto duckpgq_state = GetDuckPGQState(info.context);

	auto csr_entry = duckpgq_state->csr_list.find(info.csr_id);
	if (csr_entry == duckpgq_state->csr_list.end()) {
		throw ConstraintException("CSR not found. Is the graph populated?");
	}
	auto &csr = *csr_entry->second;
	if (!(csr.initialized_v && csr.initialized_e)) {
		throw ConstraintException("Need to initialize CSR before doing k-core decomposition.");
	}
	// The CSR has two padding entries after the last vertex.
	const int64_t n = static_cast<int64_t>(csr.vsize) - 2;

	if (!info.computed) {
		std::lock_guard<std::mutex> guard(info.k_core_lock);
		if (!info.computed) {
			ComputeCoreNumbers(csr.v, csr.e, n, info.core_numbers);
			info.computed = true;
		}
	}

	auto &src = args.data[1];
	UnifiedVectorFormat vdata_src;
	src.ToUnifiedFormat(vdata_src);
	auto src_data = reinterpret_cast<const int64_t *>(vdata_src.data);

	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = FlatVector::GetDataMutable<int64_t>(result);
	auto &result_validity = FlatVector::ValidityMutable(result);

	for (idx_t i = 0; i < args.size(); i++) {
		auto src_sel = vdata_src.sel->get_index(i);
		if (!vdata_src.validity.RowIsValid(src_sel)) {
			result_validity.SetInvalid(i);
			continue;
		}
		int64_t src_node = src_data[src_sel];
		if (src_node >= 0 && src_node < n) {
			result_data[i] = info.core_numbers[src_node];
		} else {
			result_validity.SetInvalid(i);
		}
	}
	duckpgq_state->csr_to_delete.insert(info.csr_id);
}

//------------------------------------------------------------------------------
// Register functions
//------------------------------------------------------------------------------
void CoreScalarFunctions::RegisterKCoreScalarFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(ScalarFunction("k_core", {LogicalType::INTEGER, LogicalType::BIGINT}, LogicalType::BIGINT,
	                                       KCoreFunction, KCoreFunctionData::KCoreBind));
}

} // namespace duckdb
