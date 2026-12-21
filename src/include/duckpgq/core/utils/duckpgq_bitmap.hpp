//===----------------------------------------------------------------------===//
//                         DuckPGQ
//
// duckpgq/core/utils/duckpgq_bitmap.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once
#include "duckpgq/common.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class DuckPGQBitmap {
public:
	explicit DuckPGQBitmap(size_t size);
	void set(size_t index);
	bool test(size_t index) const;
	//! Clears one bit; cheaper than reset() when only a few bits were set.
	void clear(size_t index);
	void reset();

private:
	vector<uint64_t> bitmap;
};

} // namespace duckdb
