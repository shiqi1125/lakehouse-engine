# lakehouse-engine

A small vectorized SQL engine in C++ over Parquet files, with a Delta Lake-style transaction log for ACID writes and time travel.

Tables live in a warehouse directory. Each table is a set of Parquet data files plus an ordered log of JSON commits that says which files make up the table at each version. Queries are parsed, optimized with rule-based rewrites, and executed by pull-based operators that process 4,096-row column batches.

## Features

**Storage**
- Reads Parquet through Apache Arrow, decoding only the columns a query needs
- Transaction log in `_delta_log/` with `metaData`, `add`, `remove` and `commitInfo` actions
- Optimistic concurrency: each commit claims the next version with a create-if-absent write; a writer that loses the race checks the commits that beat it for real conflicts (removed files it read, schema changes) and retries on the next version
- Time travel with `VERSION AS OF n`, plus snapshots by timestamp
- `DELETE ... WHERE` rewrites only the files that contain matching rows and commits the remove/add pairs atomically
- Per-file min/max statistics recorded in the log at commit time

**Query processing**
- SQL subset: `SELECT` lists with arithmetic and aggregates, `FROM` with inner equi-joins, `WHERE` with `AND`/`OR`/`NOT`, comparisons, `BETWEEN`, `IN`, `LIKE`, `GROUP BY`, `ORDER BY`, `LIMIT`, `DATE '...'` literals
- Rule-based planner:
  - **predicate pushdown:** `WHERE` is split into conjuncts and each one is pushed below joins to the side that owns its columns, ending inside the scan
  - **column pruning:** every scan reads only the columns used above it
- **Data skipping** at two levels: whole files using the log's statistics, then row groups using Parquet footer statistics
- Vectorized operators: scan, filter (tight loops for column-vs-literal comparisons, conjunctions evaluated on surviving rows only), project, hash join, hash aggregate, sort, limit
- `EXPLAIN` prints the optimized plan, including which predicates reached each scan

**Tooling**
- `lhsql`: load Parquet files, run SQL, show table history, interactive shell
- `tpch_bench`: runs a folder of `.sql` files and reports median time, rows, row groups read and bytes read
- `scripts/gen_tpch.py`: generates TPC-H data with DuckDB, sorted on the main filter column and split into row groups, and loads it
- `tests/oracle/run_oracle.py`: differential testing that runs randomly generated queries on both the engine and SQLite and compares every row

## Layout

```
include/lh/       public headers
src/
  batch.cc        column and batch types
  expr.cc         expression trees, vectorized evaluation, min/max pruning checks
  sql_parser.cc   lexer and recursive-descent parser
  planner.cc      logical plans, predicate pushdown, column pruning
  operators.cc    filter, project, hash join, hash aggregate, sort, limit
  parquet_scan.cc Parquet reader with file and row-group skipping; Parquet writer
  delta_log.cc    transaction log, snapshots, optimistic commits
  engine.cc       catalog, SELECT/DELETE/EXPLAIN execution
tools/lhsql.cc    command-line client
bench/            benchmark runner and TPC-H queries
scripts/          data generation
tests/oracle/     SQLite differential tests
```

## Building

Requires a C++20 compiler and Apache Arrow with Parquet (for example `brew install apache-arrow` or `apt install libarrow-dev libparquet-dev`).

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## Usage

```bash
# load files into a table (creates it on first load)
./build/lhsql -w warehouse load lineitem data/tpch/lineitem/*.parquet

# query
./build/lhsql -w warehouse sql "SELECT l_returnflag, count(*) AS n FROM lineitem GROUP BY l_returnflag"

# see the optimized plan
./build/lhsql -w warehouse sql "EXPLAIN SELECT o_orderpriority, count(*) AS n
  FROM lineitem JOIN orders ON l_orderkey = o_orderkey
  WHERE l_quantity > 45 AND o_orderpriority = '1-URGENT' GROUP BY o_orderpriority"

# delete, then read the table as it was before
./build/lhsql -w warehouse sql "DELETE FROM lineitem WHERE l_returnflag = 'R'"
./build/lhsql -w warehouse sql "SELECT count(*) AS n FROM lineitem VERSION AS OF 1"
./build/lhsql -w warehouse history lineitem

# interactive shell, statements end with ';'
./build/lhsql -w warehouse
```

Example `EXPLAIN` output:

```
Project o_orderpriority n
  Aggregate by [o_orderpriority] count(*)
    HashJoin l_orderkey = o_orderkey
      Scan lineitem [l_orderkey, l_quantity] filter (l_quantity > 45)
      Scan orders [o_orderkey, o_orderpriority] filter (o_orderpriority = '1-URGENT')
```

## Benchmarks

```bash
pip install duckdb pyarrow
python scripts/gen_tpch.py --sf 10 --lhsql build/lhsql
./build/tpch_bench -w warehouse -q bench/queries -n 5
```

The benchmark prints, for each query, the median time over the runs together with how many row groups were read out of the total, which shows how much the statistics pruned.

## Correctness tests

```bash
pip install pyarrow
python tests/oracle/run_oracle.py --lhsql build/lhsql --queries 300
```

Each run builds a random table split across several Parquet files with small row groups, so the skipping paths are exercised, then compares the engine's answers with SQLite's for every generated query.
