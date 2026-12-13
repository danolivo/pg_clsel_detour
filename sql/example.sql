-- Demonstration on a throwaway cluster.  Correlated columns: b = a / 10.
LOAD 'pg_clsel_detour';

CREATE TABLE big (a int NOT NULL, b int NOT NULL, payload text);
INSERT INTO big SELECT i % 1000, (i % 1000) / 10, 'x' FROM generate_series(1, 200000) i;
CREATE INDEX big_ab_idx ON big (a, b);
CREATE TABLE small (a int NOT NULL, b int NOT NULL);
INSERT INTO small SELECT DISTINCT a, b FROM big LIMIT 50;
ANALYZE big, small;

SET enable_mergejoin = off;
SET enable_hashjoin = off;
SET enable_bitmapscan = off;

-- 1. Which clause lists reach the detour.
SET clsel_detour.notice = on;
EXPLAIN SELECT * FROM big t1 JOIN small t2 ON t1.a = t2.a AND t1.b = t2.b;
SET clsel_detour.notice = off;

-- 2. Actual row counts.
EXPLAIN (ANALYZE, TIMING OFF)
SELECT * FROM big t1 JOIN small t2 ON t1.a = t2.a AND t1.b = t2.b;

-- 3. Forced selectivity: 200 rows per probe, 10000 join rows.
SET clsel_detour.force_sel = 0.001;
EXPLAIN SELECT * FROM big t1 JOIN small t2 ON t1.a = t2.a AND t1.b = t2.b;
RESET clsel_detour.force_sel;
