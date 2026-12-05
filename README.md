# MiniDB

A small command-line SQL database engine written in C11. It supports table creation, CRUD queries, basic aggregates, binary page persistence on disk, and a B+Tree index on `id`.

## What It Supports

- Interactive REPL (`minidb>`) with multi-line `;`-terminated queries, `-e` / `-f` execution, and dot commands (`.help`, `.tables`, `.schema`, `.stats`, `.save`, `.bench`, `.exit`)
- `CREATE TABLE`, `DROP TABLE`, `INSERT INTO ... VALUES`, `SELECT`, `UPDATE ... SET`, `DELETE FROM`, `SHOW TABLES`, `DESCRIBE`, `EXPLAIN`
- `INT` and `TEXT` column types
- `WHERE` filtering with `=`, `!=` / `<>`, `<`, `>`, `<=`, `>=`, and `AND`
- `COUNT(*)`, `COUNT(col)`, `SUM(col)`, `AVG(col)`
- `ORDER BY col [ASC|DESC]` and `LIMIT n`
- Fixed 4096-byte page storage on disk (header page, catalog pages, data pages)
- Order-64 B+Tree index built automatically on `id INT` columns for equality and range lookups

## Files

- `src/minidb.h`: shared structs, AST types, and function declarations
- `src/storage.c`: in-memory tables/rows and 4 KB page file load/save
- `src/tokenizer.c`: SQL lexer
- `src/parser.c`: recursive-descent parser
- `src/index.c`: B+Tree index implementation
- `src/executor.c`: query planner, `WHERE` evaluation, aggregates, sorting, table output
- `src/bench.c`: 100k-row full scan vs. index benchmark
- `src/main.c`: CLI flags and REPL loop
- `tests/test_minidb.c`: unit and integration tests

## Build & Run

On Windows (MinGW-w64):

```sh
mingw32-make all
./minidb.exe
```

On Linux / macOS:

```sh
make all
./minidb
```

Run tests and benchmark:

```sh
mingw32-make test
./minidb.exe --bench 100000
```

## Example

```sql
minidb> CREATE TABLE users (id INT, name TEXT, age INT);
minidb> INSERT INTO users VALUES (1, 'Sami', 22);
minidb> INSERT INTO users VALUES (2, 'Amina', 28);
minidb> SELECT name, age FROM users WHERE age > 20 ORDER BY age DESC;
minidb> SELECT COUNT(*), SUM(age), AVG(age) FROM users WHERE age > 20;
minidb> EXPLAIN SELECT name FROM users WHERE id = 1;
```

## Benchmark (100,000 rows)

Output from `./minidb.exe --bench 100000` (gcc 16.2.0, `-O2`):

```text
=== MiniDB Benchmark (100000 rows, 1000 point queries) ===
Insert + B+Tree build : 20.64 ms (4844140 rows/sec)
B+Tree stats          : entries=100000, height=4, nodes=3222, leaves=3125
Point Lookup (1000 queries):
  Full Table Scan     : 130.60 ms total (130.60 us/query)
  B+Tree Index Scan   : 0.25 ms total (0.25 us/query)
  Speedup             : 526.2x faster
Range Scan (100 queries, 50-row window, matched=4968/4968):
  Full Table Scan     : 21.05 ms total (210.54 us/query)
  B+Tree Range Scan   : 0.08 ms total (0.79 us/query)
  Speedup             : 266.5x faster
Disk Persistence (4KB pages, 689 pages = 2.69 MB):
  Save to disk        : 10.41 ms
  Load + rebuild idx  : 23.46 ms
```
