# The path-finding operator in the translation of MATCH

With `duckpgq_path_finding_operator` on, the translation of `GRAPH_TABLE` hands the quantified edges of a
`MATCH` to the path-finding operator instead of translating them to SQL, each to an operator of its own. An operator
answers its edge in one of two ways:

- **Pair mode.** The query under the operator yields the candidate pairs (source, destination), and the operator returns
  the length of the shortest path, or the path itself, for each pair.
- **Reach mode.** The query under the operator yields the sources only, and the operator returns every vertex each source
  reaches, with its distance. The destination table is joined to that result afterwards.

For a pattern such as `(a WHERE a.id IN (...))-[e:Knows]->{1,4}(b)` the pair list is the cross product of the
selected sources with every row of `b`, although the search from a source finds all of its destinations by itself.
Reach mode exists to skip that list. This note describes when the translation takes it, in which order several
operators run, and what it generates. The code is in `src/core/functions/table/`: `PlanPathFindingOperator`
(`match_path_finding_operator.cpp`) decides whether the operator takes an edge, `PlanPathFindingOrder`
(`match_path_finding_order.cpp`) chooses the order and the modes, and `FinishPathFindingOperator`
(`match_path_finding_queries.cpp`) builds the queries. What an expression reads of the elements, on which all of it
depends, is found by `PGQElementReader` (`match_element_reads.cpp`).

## 1. When the operator takes the edge

`PlanPathFindingOperator` takes a quantified edge when

- the `MATCH` has one branch (the branches of a label disjunction or of a `{0,1}` edge keep the SQL translation);
- the edge points right (`->`) or is undirected (`-`), and has no `WHERE` of its own and no sublabel (a sublabel
  of a quantified edge is translated to such a `WHERE`);
- the quantifier's lower bound is 0 or 1 (`*`, `+`, `{0,n}`, `{1,n}`);
- both ends of the edge table are the same vertex table;
- the path functions of its path, if there are any, can be computed from the operator's result: the path is that one
  edge between two vertices, and no column combines a path function with a subquery, a function called on a column
  (`b.name.lower()`) or `path_cost`. Otherwise a shortest-path CTE of the SQL translation computes the path.

A lower bound is met by the shortest walk at least that long (`docs/SQLPGQ_CONFORMANCE.md`, G035). With a lower
bound of 1 that is the shortest path between two different vertices, and for a vertex and itself the shortest cycle
through it, which the operator searches (section 3). From 2 on the walk may pass a vertex twice, for example there
and back over an undirected edge, and is not found by a search that visits every vertex once; such an edge keeps
the SQL translation (`iterativelengthbounded`, `shortestpathbounded`).

It then reads a CSR index on the edge table when there is a usable one (`docs/CSR_INDEX_DESIGN.md`, section 8), and
otherwise builds a CSR for the query from an endpoint subquery. The two routes number vertices differently: over an
index a vertex is its key, in a CSR built for the query it is its row id in the vertex table. A vertex row that
the open transaction inserted has a row id outside the range of the table until it is committed, so the build route
raises a `NotImplementedException` while the vertex table has such rows (the SQL translation numbers vertices by
row id as well); the index route answers the query.

## 2. The order and the modes

`PlanPathFindingOrder` runs after the whole pattern is processed, when all conditions and columns are known. Each
operator runs over the rows that the operators before it leave. The table of a vertex is joined just before the first
operator that needs it (`PathFindingOperatorPlan::late_elements`), so that an operator is not given the product of its
own candidates with those of the others. In `(a WHERE a.id = 1)-[k]->*(b), (c WHERE c.id = 2)-[l]->*(b)`,
the first operator reaches every `b` from `a`, and the second is given the pairs of `c` with those `b`.

Joined before the first operator, in the translated `MATCH`, are the elements that are no endpoint of an operator's
edge, and the endpoints that a condition ties to another element: a comparison of two variables, or a fixed edge at
that vertex. All of them are when an expression can read any element (a subquery, or an unqualified name that is a
column of an element table), or when the `MATCH` has an optional segment.

A vertex is bound once its table is joined. The next edge is the one that costs least by these rules, in this order:

1. an edge with a bound end comes before one without, which would multiply the rows by its own;
2. the edge with the more restricted ends: a bound vertex counts 0, one with a condition of its own 1, any other 2;
3. the edge with the more restricted source;
4. the order of the pattern.

These are rules over the pattern; no cardinality is estimated.

An operator runs in reach mode when its destination is not bound yet and none of the following holds; each of them
keeps the pair mode.

1. **A condition references the destination.** Any predicate on the destination variable counts, a key lookup
   (`b.id = 5`) as much as any other (`b.city = 'B'`), and so does the join of a further edge that continues from
   the destination. With few selected destinations each search stops early in pair mode, while a reach runs to
   exhaustion and is filtered afterwards.
2. **An expression can read any element**, as above.
3. **A column uses the destination together with another element**, for example `a.id + b.id`, or it uses another
   element in a window function, `matchnum() + a.id`. `MATCHNUM()` is a window function by then.
4. **The path is projected**: `element_id(p)`, `vertices(p)` or `edges(p)` is a column (`CollectPathProjections`).
   A path is reconstructed per pair; the reach result has distances only. `path_length(p)` alone is served by reach
   mode. When another operator ran before, the pairs would be all its rows times the destination table, so two
   operators serve the edge: a reach finds the pairs that have a path, and the second returns the paths of these.
5. **The `MATCH` has an optional segment.** The conditions of an optional segment are kept apart from the ones this
   rule examines.
6. **The source and the destination are the same variable** (a self pattern).

The mode can be switched off for tests with `SET duckpgq_path_finding_debug = 'reach=false'`; it is an internal
parameter, on by default, not a setting.

## 3. The generated queries

The translated `MATCH` is query 0. Around it come two queries per operator: one that runs operator `k`, and one, query
`k`, that keeps the rows with a path, joins the vertices whose table is joined after `k` operators, and hands on what
the queries around it need. The last one is the outermost and computes `COLUMNS`.

```
query k:      SELECT <COLUMNS>                                       -- the outermost
                     pairs.* EXCLUDE (<of operator k>), <endpoints and columns of c>          -- any other
              FROM operator k AS pairs
                   [JOIN <destination table> b ON CAST(b.<key or rowid> AS BIGINT) = result_k[1]]    -- reach mode
                   [, <vertex table> c]                              -- joined after k operators
              WHERE <conditions on c> AND <length of result_k> BETWEEN l AND u
operator k:   SELECT candidates.*, <marker>(src_k, dst_k, <graph>) AS result_k
              FROM query k-1 AS candidates [, endpoints]
query 0:      SELECT <endpoints and columns of the elements joined first>
              FROM <elements joined first> WHERE <conditions on them>
```

- `src_k` and `dst_k` are the key or the row id of the two vertices, cast to `BIGINT` in the query that joins their
  table. The marker is `reachoperator` in reach mode, which has no `dst_k`: it repeats `src_k` and the operator
  ignores it. In pair mode it is `shortestpathoperator` when the path is projected and `iterativelengthoperator`
  otherwise.
- The length is `result_k[2]` in reach mode, `len(result_k) // 2` for a path, and `result_k` itself otherwise. A path
  function becomes an expression over `result_k`, also inside a larger expression or together with other paths.
- `<graph>` is `V, E, '<cache key>'[, u[, l]]`, preceded on the build route by `struct_pack(src := ..., dst := ...)`
  over the endpoint subquery. Over an index there is no endpoint input and the cache key names the index. The upper
  bound `u` is passed when the quantifier has one, so the search stops at that depth. The lower bound `l` is passed
  when it is 1, after `u` or after a 0 that stands for no upper bound.
- With the lower bound 1 a search does not start with its source reached: it finds the source again at the length
  of the shortest cycle through it, or not at all. A pair of a vertex with itself then has that length, and that
  cycle as its path, instead of length 0, and a reach lists the source at that length. A self-loop is a cycle of
  length 1, and an undirected edge one of length 2 for both of its ends. A pair of a vertex with itself is not
  searched from both ends, whose two sides would start at the same vertex, but from the source.
- `COLUMNS` is computed over the matches: a window function (`MATCHNUM()` is `row_number() OVER ()` by then), an
  aggregate, `UNNEST` or `random()` in a query further in would see the candidates without a path, or only the sources
  of a reach. A column reference to an element joined further in is handed on under a generated name
  (`__duckpgq_column_<n>`), and the expression around it is computed in the outermost query.
- Not so for an expression with a subquery or a function called on a column, whose references cannot be replaced. All
  elements are joined first then, and it is computed in query 0. Together with a window function it raises a
  `NotImplementedException`.
- The destination table of a reach is joined only when a column or a later operator uses it. A query that projects
  nothing of the destination, such as a count per source, has no join.
- The join column is the vertex key over an index and `rowid` on the build route, matching what the operator
  returns on that route.
- The bounds are also a filter on `result[2]`, `BETWEEN l AND u`, or `>= l` without an upper bound. With `{0,u}` the
  source itself is in the result at length 0; with `{1,u}` it is there only at the length of a cycle.
- What only operator `k` needed is dropped in query `k`, since the next operator keeps its input in memory.

## 4. What the operator returns in reach mode

`reachoperator` is a marker function (`src/core/functions/scalar/reach_operator.cpp`) with the argument forms of
`iterativelengthoperator`; the optimizer rule replaces it by the operator in the mode `REACH`. For each input row it
yields one row per vertex the source reaches, with the input row's columns repeated and the result `[dst, len]`, a
`LIST(BIGINT)`:

- `dst` is the vertex, as its key over an index and as its row id otherwise;
- `len` is the hop distance; the source itself is in the result at distance 0, or, when the marker's lower bound is
  1, at the length of the shortest cycle through it if there is one.

The result is a list and not a struct because DuckDB's optimizer pulls the extraction of a struct field up through
projections, which fails on the marker's column.

A reach always searches forward, from the source. Over an index a source key that the index does not know (a
vertex without edges) reaches only itself, and nothing when the lower bound is 1. The operator keeps every source's reached set until it is emitted and
charges it to a budget derived from `memory_limit` (`ReachResultBudget`); a result that does not fit fails the query
with an out-of-memory error.

## 5. Paths in pair mode

A `MATCH` that projects the path stays in pair mode, with `shortestpathoperator`, whose result is the list
`[v0, e0, v1, ..., vk]`. The outer query derives `path_length(p)` as half its length, `vertices(p)` and `edges(p)`
as its even and odd positions, and `element_id(p)` as the list itself.

`vertices(p)` and `element_id(p)` name a vertex by its key on both routes. Over an index the operator returns keys.
On the build route the path holds row ids of the vertex table, and the outer query wraps it in
`duckpgq_path_vertex_keys`, which replaces each vertex row id by the key of that row. The row ids stay when the
vertex key has several columns or is not an integer that fits a `BIGINT`. Edges are row ids of the edge table on
both routes.

## 6. Limits

- The order is chosen by the pattern alone. Two paths without a common vertex run one after the other, so the second
  search is given its pairs once per row of the first.
- Without an index every operator builds its own CSR, also over the same edge table.
- Any predicate on the destination keeps the pair mode, also one that selects most of the vertex table. The rule
  does not estimate selectivity.
- A reach returns every vertex in the CSR that the source reaches. Over an index that is used with
  `duckpgq_csr_index_requires_foreign_key` off, that can include a key with no row in the vertex table; such a row
  is dropped only when the destination table is joined.
- Paths are not available in reach mode.
