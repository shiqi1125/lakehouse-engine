"""Generate TPC-H tables as Parquet with DuckDB's dbgen and load them into a warehouse.

    python scripts/gen_tpch.py --sf 10 --out data/tpch --warehouse ./warehouse

Files are sorted on the date column most queries filter on and written with small
row groups, so min/max statistics can actually prune.
"""
import argparse
import subprocess
from pathlib import Path

import duckdb

SORT_KEYS = {
    "lineitem": "l_shipdate",
    "orders": "o_orderdate",
    "customer": "c_custkey",
    "part": "p_partkey",
    "supplier": "s_suppkey",
    "partsupp": "ps_partkey",
    "nation": "n_nationkey",
    "region": "r_regionkey",
}


def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("--sf", type=float, default=1)
    p.add_argument("--out", type=Path, default=Path("data/tpch"))
    p.add_argument("--warehouse", type=Path, default=Path("warehouse"))
    p.add_argument("--files-per-table", type=int, default=8)
    p.add_argument("--row-group-size", type=int, default=122_880)
    p.add_argument("--lhsql", default="build/lhsql")
    args = p.parse_args()

    con = duckdb.connect()
    con.execute("INSTALL tpch; LOAD tpch;")
    con.execute(f"CALL dbgen(sf={args.sf})")

    for table, key in SORT_KEYS.items():
        out_dir = args.out / table
        out_dir.mkdir(parents=True, exist_ok=True)
        n = con.execute(f"SELECT count(*) FROM {table}").fetchone()[0]
        parts = args.files_per_table if n > 1_000_000 else 1
        for i in range(parts):
            path = out_dir / f"part-{i:03d}.parquet"
            con.execute(
                f"""
                COPY (
                    SELECT * FROM {table}
                    QUALIFY ntile({parts}) OVER (ORDER BY {key}) = {i + 1}
                    ORDER BY {key}
                ) TO '{path}' (FORMAT parquet, ROW_GROUP_SIZE {args.row_group_size})
                """
            )
        files = sorted(str(f) for f in out_dir.glob("*.parquet"))
        subprocess.run([args.lhsql, "-w", str(args.warehouse), "load", table, *files], check=True)
        print(f"{table}: {n} rows in {len(files)} files")


if __name__ == "__main__":
    main()
