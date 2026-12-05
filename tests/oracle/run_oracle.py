"""Differential testing against SQLite.

Builds a small random table, loads the same rows into the engine (as Parquet) and into
SQLite, generates random queries from a grammar, and compares the results row by row.

    python tests/oracle/run_oracle.py --lhsql build/lhsql --queries 300
"""
import argparse
import math
import random
import sqlite3
import subprocess
import tempfile
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq

COLUMNS = {"id": "int", "grp": "str", "qty": "int", "price": "float", "day": "date"}
GROUPS = ["red", "green", "blue", "black", "white"]


def make_rows(n: int, rng: random.Random) -> list[dict]:
    rows = []
    for i in range(n):
        rows.append({
            "id": i,
            "grp": rng.choice(GROUPS),
            "qty": rng.randint(0, 100),
            "price": round(rng.uniform(0, 500), 2),
            "day": f"2024-{rng.randint(1, 12):02d}-{rng.randint(1, 28):02d}",
        })
    return rows


def literal(col: str, rng: random.Random) -> str:
    kind = COLUMNS[col]
    if kind == "int":
        return str(rng.randint(0, 100))
    if kind == "float":
        return f"{rng.uniform(0, 500):.2f}"
    if kind == "date":
        return f"'2024-{rng.randint(1, 12):02d}-{rng.randint(1, 28):02d}'"
    return f"'{rng.choice(GROUPS)}'"


def predicate(rng: random.Random, depth: int = 0) -> str:
    if depth < 2 and rng.random() < 0.4:
        op = rng.choice(["AND", "OR"])
        return f"({predicate(rng, depth + 1)} {op} {predicate(rng, depth + 1)})"
    col = rng.choice(list(COLUMNS))
    if COLUMNS[col] in ("int", "float") and rng.random() < 0.2:
        lo, hi = sorted([float(literal(col, rng)), float(literal(col, rng))])
        return f"{col} BETWEEN {lo} AND {hi}"
    op = rng.choice(["=", "<>", "<", "<=", ">", ">="])
    return f"{col} {op} {literal(col, rng)}"


def query(rng: random.Random) -> str:
    where = f" WHERE {predicate(rng)}" if rng.random() < 0.9 else ""
    if rng.random() < 0.5:
        agg = rng.choice(["count(*)", "sum(qty)", "min(price)", "max(day)", "sum(qty * price)"])
        if rng.random() < 0.5:
            return f"SELECT grp, {agg} AS v FROM t{where} GROUP BY grp ORDER BY grp"
        return f"SELECT {agg} AS v FROM t{where}"
    cols = rng.sample(list(COLUMNS), k=rng.randint(1, 3))
    if "id" not in cols:
        cols.append("id")
    return f"SELECT {', '.join(cols)} FROM t{where} ORDER BY id LIMIT {rng.randint(1, 50)}"


def normalize(v):
    if v is None or v == "NULL":
        return None
    try:
        f = float(v)
        return round(f, 4)
    except (TypeError, ValueError):
        return str(v)


def same(a, b) -> bool:
    if isinstance(a, float) and isinstance(b, float):
        return math.isclose(a, b, rel_tol=1e-6, abs_tol=1e-4)
    return a == b


def run_engine(lhsql: str, warehouse: Path, sql: str) -> list[tuple]:
    out = subprocess.run([lhsql, "-w", str(warehouse), "--csv", "sql", sql],
                         capture_output=True, text=True, check=True).stdout
    lines = out.strip().splitlines()[1:]
    return [tuple(normalize(x) for x in line.split(",")) for line in lines]


def main() -> None:
    p = argparse.ArgumentParser()
    p.add_argument("--lhsql", default="build/lhsql")
    p.add_argument("--rows", type=int, default=5000)
    p.add_argument("--queries", type=int, default=300)
    p.add_argument("--seed", type=int, default=0)
    args = p.parse_args()
    rng = random.Random(args.seed)

    rows = make_rows(args.rows, rng)
    tmp = Path(tempfile.mkdtemp())
    warehouse = tmp / "warehouse"
    files = []
    for i in range(4):
        chunk = rows[i::4]
        path = tmp / f"t{i}.parquet"
        pq.write_table(pa.Table.from_pylist(chunk), path, row_group_size=256)
        files.append(str(path))
    subprocess.run([args.lhsql, "-w", str(warehouse), "load", "t", *files], check=True, capture_output=True)

    db = sqlite3.connect(":memory:")
    db.execute("CREATE TABLE t (id INTEGER, grp TEXT, qty INTEGER, price REAL, day TEXT)")
    db.executemany("INSERT INTO t VALUES (:id, :grp, :qty, :price, :day)", rows)

    failures = 0
    for n in range(args.queries):
        sql = query(rng)
        expected = [tuple(normalize(x) for x in r) for r in db.execute(sql).fetchall()]
        try:
            got = run_engine(args.lhsql, warehouse, sql)
        except subprocess.CalledProcessError as e:
            failures += 1
            print(f"[{n}] ERROR {sql}\n    {e.stderr.strip()}")
            continue
        ok = len(got) == len(expected) and all(
            len(a) == len(b) and all(same(x, y) for x, y in zip(a, b)) for a, b in zip(got, expected)
        )
        if not ok:
            failures += 1
            print(f"[{n}] MISMATCH {sql}\n    engine: {got[:5]}\n    sqlite: {expected[:5]}")
    print(f"{args.queries - failures}/{args.queries} queries matched")
    raise SystemExit(1 if failures else 0)


if __name__ == "__main__":
    main()
