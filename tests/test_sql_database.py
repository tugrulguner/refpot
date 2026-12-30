"""Consumer tests for the packaged volatile SQL API (no source-path injection)."""

import importlib.util
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock


class SQLPackageTests(unittest.TestCase):
    def test_guarded_key_lookup_keeps_every_predicate(self):
        from refpot.sql import Database

        for mode in ("modular", "overlay"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                e = db.execute
                e("CREATE TABLE a (id INTEGER PRIMARY KEY, account INTEGER NOT NULL)")
                e("INSERT INTO a VALUES (7, 19)")
                e("INSERT INTO a VALUES (19, 7)")
                query = "SELECT * FROM a WHERE id = ? AND account = ?"
                reverse = "SELECT * FROM a WHERE account = ? AND id = ?"
                for sql, args in ((query, (7, 19)), (reverse, (19, 7))):
                    self.assertEqual(e(sql, args, explain=True).plan, "KEY_LOOKUP a FILTER")
                    self.assertEqual(e(sql, args).rows, ((7, 19),))
                self.assertEqual(e(query, (19, 7)).rows, ((19, 7),))
                self.assertEqual(e(query, (7, 7)).rows, ())
                self.assertEqual(e(query, (8, 19)).rows, ())
                self.assertEqual(e("SELECT * FROM a WHERE id = 7 AND id = 19").rows, ())
                self.assertEqual(e("SELECT * FROM a WHERE id = account AND id = 7").rows, ())
                e("BEGIN")
                e("UPDATE a SET account = 7 WHERE id = 7")
                self.assertEqual(e(query, (7, 19)).rows, ())
                self.assertEqual(e(query, (7, 7)).rows, ((7, 7),))
                e("ROLLBACK")
                self.assertEqual(e(query, (7, 19)).rows, ((7, 19),))
                self.assertEqual(e(query, (7, 7)).rows, ())

    def test_count_star_tracks_visible_rows_across_rollback_and_reopen(self):
        from refpot.sql import Database

        for mode in ("modular", "overlay"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as root:
                path = str(Path(root) / "counts")
                query = "SELECT COUNT(*) AS total FROM a"
                with Database(path, mode=mode) as db:
                    e = db.execute
                    e("CREATE TABLE b (id INTEGER PRIMARY KEY)")
                    e("INSERT INTO b VALUES (1)")
                    e("CREATE TABLE a (id INTEGER PRIMARY KEY, p INTEGER NOT NULL)")
                    self.assertEqual(e(query).rows, ((0,),))
                    e("BEGIN")
                    e("INSERT INTO a VALUES (1, 7)")
                    e("INSERT INTO a VALUES (2, 7)")
                    pending = e(query)
                    e("DELETE FROM a WHERE id = 1")
                    self.assertEqual(e(query).rows, ((1,),))
                    e("ROLLBACK")
                    self.assertEqual(e(query).rows, ((0,),))
                    self.assertEqual(pending.columns, ("total",))
                    self.assertEqual(pending.rows, ((2,),))
                    with db.transaction():
                        for i in range(8):
                            e("INSERT INTO a VALUES (?, ?)", (i, i % 2))
                    self.assertEqual(e(query + " LIMIT ?", (0,)).rows, ())
                    self.assertEqual(e(query + " LIMIT ?", (1,)).rows, ((8,),))
                    self.assertEqual(e(query + " WHERE p = 1").rows, ((4,),))
                    self.assertEqual(e("SELECT COUNT(*) FROM b").rows, ((1,),))
                with Database(path, mode=mode) as db:
                    self.assertEqual(db.execute(query).rows, ((8,),))
                    db.checkpoint()
                with Database(path, mode=mode) as db:
                    self.assertEqual(db.execute(query).rows, ((8,),))

    def test_unordered_limit_filters_before_taking_the_prefix(self):
        from refpot.sql import Database

        for mode in ("modular", "overlay"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                e = db.execute
                e("CREATE TABLE a (id INTEGER PRIMARY KEY, p INTEGER NOT NULL)")
                with db.transaction():
                    for i in reversed(range(128)):
                        e("INSERT INTO a VALUES (?, ?)", (i, i // 8))
                query = "SELECT p AS priority, id, p FROM a WHERE p >= ?"
                for threshold in (0, 14, 16):
                    full = e(query, (threshold,))
                    for k in (0, 1, 10, 64, 128, 100000):
                        result = e(query + " LIMIT ?", (threshold, k))
                        self.assertEqual(result.rows, full.rows[:k])
                        self.assertEqual(result.columns, full.columns)

    def test_unordered_limit_owns_pending_rows_across_rollback_and_close(self):
        from refpot.sql import Database

        for mode in ("modular", "overlay"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                e = db.execute
                e("CREATE TABLE a (id INTEGER PRIMARY KEY)")
                with db.transaction():
                    for i in range(100):
                        e("INSERT INTO a VALUES (?)", (i,))
                query = "SELECT id FROM a LIMIT 2"
                saved = e(query)
                e("BEGIN")
                e("DELETE FROM a WHERE id < 98")
                pending = e(query)
                e("ROLLBACK")
                self.assertEqual(e(query).rows, saved.rows)
            self.assertEqual(saved.rows, ((0,), (1,)))
            self.assertEqual(pending.rows, ((98,), (99,)))

    def test_ordered_limit_keeps_encounter_order_across_cutoff_ties(self):
        from refpot.sql import Database

        for mode in ("modular", "overlay"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                e = db.execute
                e("CREATE TABLE a (id INTEGER PRIMARY KEY, p INTEGER NOT NULL, g INTEGER NOT NULL)")
                rows = [(i, i % 4, i % 3) for i in range(96)]
                with db.transaction():
                    for row in reversed(rows):
                        e("INSERT INTO a VALUES (?, ?, ?)", row)
                query = "SELECT id, p AS priority, g FROM a WHERE g >= ? ORDER BY priority DESC, g ASC LIMIT ?"
                for minimum in (0, 2, 3):
                    expected = sorted(
                        (r for r in rows if r[2] >= minimum), key=lambda r: (-r[1], r[2])
                    )
                    for k in (0, 1, 10, 64, 65):
                        self.assertEqual(e(query, (minimum, k)).rows, tuple(expected[:k]))

    def test_ordered_limit_tracks_pending_rows_and_owns_results(self):
        from refpot.sql import Database

        for mode in ("modular", "overlay"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                e = db.execute
                e("CREATE TABLE a (id INTEGER PRIMARY KEY, p INTEGER NOT NULL)")
                with db.transaction():
                    for i in range(64):
                        e("INSERT INTO a VALUES (?, ?)", (i, i))
                query = "SELECT id, p FROM a ORDER BY p DESC LIMIT 2"
                saved = e(query)
                e("BEGIN")
                e("DELETE FROM a WHERE id = 63")
                self.assertEqual(e(query).rows, ((62, 62), (61, 61)))
                e("INSERT INTO a VALUES (-1, 62)")
                pending = e(query)
                e("ROLLBACK")
                self.assertEqual(e(query).rows, saved.rows)
            self.assertEqual(saved.rows, ((63, 63), (62, 62)))
            self.assertEqual(pending.rows, ((-1, 62), (62, 62)))

    def test_sparse_absence_tracks_pending_keys_and_rollback(self):
        from refpot.sql import Database

        for mode in ("modular", "overlay"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                e = db.execute
                e("CREATE TABLE a (id INTEGER PRIMARY KEY, k INTEGER NOT NULL)")
                e("CREATE TABLE b (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
                with db.transaction():
                    for i in range(64):
                        e("INSERT INTO b VALUES (?, ?)", (i, i // 2))
                query = (
                    "SELECT x.id FROM a AS x WHERE NOT EXISTS (SELECT 1 FROM b AS y WHERE x.k=y.id)"
                )
                self.assertEqual(e(query).rows, ())
                for i, key in enumerate((-1, 0, -1, 63)):
                    e("INSERT INTO a VALUES (?, ?)", (i, key))
                saved = e(query)
                self.assertEqual(e(query.replace("y.id", "y.v")).rows, ((0,), (2,), (3,)))
                e("BEGIN")
                e("DELETE FROM b WHERE id=0")
                e("INSERT INTO b VALUES (-1, 0)")
                self.assertEqual(e(query).rows, ((1,),))
                e("DELETE FROM b WHERE id >= 16")
                self.assertEqual(e(query).rows, ((1,), (3,)))
                e("ROLLBACK")
                self.assertEqual(saved.rows, ((0,), (2,)))
                self.assertEqual(e(query).rows, saved.rows)
                with db.transaction():
                    e("INSERT INTO b VALUES (-1, 0)")
                self.assertEqual(e(query).rows, ())

    def test_primary_key_join_tracks_pending_rows_and_weighted_matches(self):
        from refpot.sql import Database

        for mode in ("modular", "overlay"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                e = db.execute
                e("CREATE TABLE a (id INTEGER PRIMARY KEY, k INTEGER NOT NULL)")
                e("CREATE TABLE b (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)")
                with db.transaction():
                    for i in range(24):
                        e("INSERT INTO a VALUES (?, ?)", (i, i % 3 - 1))
                        e("INSERT INTO b VALUES (?, ?)", (i, i + 5))
                e("CREATE MATERIALIZED VIEW p AS SELECT k FROM a WHERE id >= 0")
                join = " FROM p AS x JOIN b AS y ON y.id = x.k"
                query = "SELECT x.k, y.v" + join + " ORDER BY x.k"
                saved = e(query)
                e("BEGIN")
                e("DELETE FROM b WHERE id=0")
                e("INSERT INTO b VALUES (-1, 9)")
                e("UPDATE b SET v=7 WHERE id=1")
                self.assertEqual(e(query).rows, ((-1, 9),) * 8 + ((1, 7),) * 8)
                self.assertEqual(e("SELECT COUNT(*), SUM(y.v)" + join).rows, ((16, 128),))
                e("ROLLBACK")
                self.assertEqual(saved.rows, ((0, 5),) * 8 + ((1, 6),) * 8)
                self.assertEqual(e(query).rows, saved.rows)

    def test_primary_key_join_charges_visible_pairs_before_limit(self):
        from refpot.sql import Database, SQLError

        with Database() as db:
            e = db.execute
            e("CREATE TABLE a (id INTEGER PRIMARY KEY, k INTEGER NOT NULL)")
            e("CREATE TABLE b (id INTEGER PRIMARY KEY)")
            with db.transaction():
                for i in range(1000):
                    e("INSERT INTO a VALUES (?, 1)", (i,))
                    e("INSERT INTO b VALUES (?)", (i,))
            join = " FROM a AS x JOIN b AS y ON x.k=y.id"
            with self.assertRaisesRegex(SQLError, "query work budget exceeded"):
                e("SELECT COUNT(*)" + join)
            e("BEGIN")
            e("DELETE FROM b WHERE id=999")
            self.assertEqual(e("SELECT COUNT(*)" + join).rows, ((1000,),))
            with self.assertRaisesRegex(SQLError, "query work budget exceeded"):
                e("SELECT x.id" + join + " LIMIT 1")

    def test_join_reads_borrow_inputs_but_own_weighted_results(self):
        from refpot.sql import Database

        for mode in ("overlay", "modular"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                execute = db.execute
                execute("CREATE TABLE a (id INTEGER PRIMARY KEY, k INTEGER NOT NULL)")
                execute(
                    "CREATE TABLE b (id INTEGER PRIMARY KEY, v INTEGER NOT NULL, k INTEGER NOT NULL)"
                )
                with db.transaction():
                    for i in range(40):
                        execute("INSERT INTO a VALUES (?, ?)", (i, i % 2))
                    execute("INSERT INTO b VALUES (1, 8, 0)")
                    execute("INSERT INTO b VALUES (2, 9, 1)")
                execute("CREATE MATERIALIZED VIEW keys AS SELECT k FROM a WHERE id >= 0")
                query = (
                    "SELECT x.k, y.v FROM keys AS x JOIN b AS y ON y.k = x.k "
                    "WHERE y.v > x.k ORDER BY x.k"
                )
                saved = execute(query)
                execute("BEGIN")
                execute("UPDATE b SET v=12 WHERE id=1")
                self.assertEqual(execute(query).rows, ((0, 12),) * 20 + ((1, 9),) * 20)
                execute("ROLLBACK")
                self.assertEqual(
                    execute("SELECT k FROM keys ORDER BY k").rows, ((0,),) * 20 + ((1,),) * 20
                )
                self.assertEqual(execute(query).rows, saved.rows)
            self.assertEqual(saved.rows, ((0, 8),) * 20 + ((1, 9),) * 20)

    def test_unmatched_join_pairs_still_consume_the_query_budget(self):
        from refpot.sql import Database, SQLError

        with Database() as db:
            db.execute("CREATE TABLE a (id INTEGER PRIMARY KEY, k INTEGER NOT NULL)")
            with db.transaction():
                for i in range(1000):
                    db.execute("INSERT INTO a VALUES (?, -1)", (i,))
            query = "SELECT COUNT(*) FROM a AS x JOIN a AS y ON y.k = x.id"
            with self.assertRaisesRegex(SQLError, "query work budget exceeded"):
                db.execute(query)
            db.execute("DELETE FROM a WHERE id=999")
            self.assertEqual(db.execute(query).rows, ((0,),))

    def test_point_access_uses_the_candidate_key_for_reads_and_mutations(self):
        from refpot.sql import Database

        for mode in ("overlay", "modular"):
            with self.subTest(mode=mode), Database(mode=mode) as db:
                db.execute("CREATE TABLE stock (id INTEGER PRIMARY KEY, units INTEGER NOT NULL)")
                with db.transaction():
                    for key in range(128):
                        db.execute("INSERT INTO stock VALUES (?, ?)", (key, key))
                db.execute(
                    "CREATE MATERIALIZED VIEW totals AS SELECT id, SUM(units) AS total FROM stock GROUP BY id"
                )
                before = db.stats()["predicate_tests"]
                db.execute("BEGIN")
                self.assertEqual(db.execute("SELECT units FROM stock WHERE id = 63").rows, ((63,),))
                self.assertEqual(
                    db.execute("UPDATE stock SET units = 90 WHERE id = ?", (63,)).affected, 1
                )
                rows = db.execute("SELECT t.total AS amount FROM totals AS t WHERE t.id = ?", (63,))
                self.assertEqual((rows.columns, rows.rows), (("amount",), ((90,),)))
                self.assertEqual(db.execute("DELETE FROM stock WHERE id = 63").affected, 1)
                self.assertEqual(db.execute("SELECT * FROM stock WHERE id = 63").rows, ())
                self.assertEqual(db.execute("SELECT * FROM totals WHERE id = 63").rows, ())
                self.assertEqual(
                    db.execute("UPDATE stock SET units = 80 WHERE id = 63").affected, 0
                )
                db.execute("ROLLBACK")
                self.assertEqual(db.execute("SELECT units FROM stock WHERE id = 63").rows, ((63,),))
                self.assertLessEqual(db.stats()["predicate_tests"] - before, 5)

    def test_point_access_preserves_scan_fallbacks_and_reopen(self):
        from refpot.sql import Database, SQLError

        for mode in ("overlay", "modular"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "stock"
                with Database(path, mode=mode) as db:
                    db.execute(
                        "CREATE TABLE stock (id INTEGER PRIMARY KEY, units INTEGER NOT NULL)"
                    )
                    db.execute("INSERT INTO stock VALUES (-1, 4)")
                    db.execute("INSERT INTO stock VALUES (0, 4)")
                    db.execute("CREATE MATERIALIZED VIEW counts AS SELECT units FROM stock")
                    db.execute(
                        "CREATE MATERIALIZED VIEW reversed AS SELECT SUM(units) AS total, id FROM stock GROUP BY id"
                    )
                    self.assertEqual(
                        db.execute("SELECT * FROM counts WHERE units = 4").rows, ((4,), (4,))
                    )
                    self.assertEqual(
                        db.execute("SELECT id FROM reversed WHERE total = 4 ORDER BY id").rows,
                        ((-1,), (0,)),
                    )
                    self.assertEqual(
                        db.execute("SELECT * FROM stock WHERE id = 0 AND units = 5").rows, ()
                    )
                    self.assertEqual(db.execute("SELECT * FROM stock WHERE id = units").rows, ())
                    self.assertIn(
                        "KEY_LOOKUP",
                        db.execute("DELETE FROM stock WHERE id = -1", explain=True).plan,
                    )
                    self.assertEqual(
                        db.execute("SELECT units FROM stock WHERE id = -1").rows, ((4,),)
                    )
                    with self.assertRaisesRegex(SQLError, "primary key is immutable"):
                        db.execute("UPDATE stock SET id = 2 WHERE id = 0")
                    db.execute("UPDATE stock SET units = 8 WHERE id = 0")
                with Database(path, mode=mode) as db:
                    self.assertEqual(
                        db.execute("SELECT units FROM stock WHERE id = 0").rows, ((8,),)
                    )
                    self.assertEqual(db.execute("DELETE FROM stock WHERE id = -1").affected, 1)
                    self.assertEqual(db.execute("SELECT * FROM stock WHERE id = -1").rows, ())

    def test_public_volatile_sql_entry_point(self):
        self.assertIsNotNone(
            importlib.util.find_spec("refpot.sql"), "packaged SQL preview is missing"
        )
        from refpot.sql import Database

        with Database() as db:
            db.execute("CREATE TABLE stock (id INTEGER PRIMARY KEY, units INTEGER NOT NULL)")
            db.execute("INSERT INTO stock VALUES (?, ?)", (1, 10))
            with db.transaction():
                db.execute("UPDATE stock SET units = ? WHERE id = ?", (6, 1))
                result = db.execute(query="SELECT units FROM stock WHERE id = ?", parameters=(1,))
                self.assertEqual(result.rows, ((6,),))
        self.assertEqual(result.columns, ("units",))
        self.assertEqual(result.rows, ((6,),))

    def test_transaction_context_prevents_caught_error_autocommit(self):
        from refpot.sql import Database, SQLError

        for mode in ("overlay", "modular"):
            with Database(mode=mode) as db:
                db.execute("CREATE TABLE stock (id INTEGER PRIMARY KEY, units INTEGER NOT NULL)")
                db.execute("INSERT INTO stock VALUES (1, 10)")
                with db.transaction():
                    db.execute("UPDATE stock SET units = ? WHERE id = ?", (6, 1))
                    self.assertEqual(db.execute("SELECT units FROM stock").rows, ((6,),))
                self.assertEqual(db.execute("SELECT units FROM stock").rows, ((6,),))
                with self.assertRaises(SQLError), db.transaction():
                    db.execute("UPDATE stock SET units = 2 WHERE id = 1")
                    with self.assertRaises(SQLError):
                        db.execute("INSERT INTO stock VALUES (1, 99)")
                    with self.assertRaises(SQLError):
                        db.execute("UPDATE stock SET units = 3 WHERE id = 1")
                self.assertEqual(db.execute("SELECT units FROM stock").rows, ((6,),))
                with self.assertRaises(TypeError), db.transaction():
                    db.execute("UPDATE stock SET units = 4 WHERE id = 1")
                    db.execute("INSERT INTO stock VALUES (?, ?)", (2, True))
                self.assertEqual(db.execute("SELECT units FROM stock").rows, ((6,),))
                with db.transaction():
                    pass

    def test_grouped_join_matches_sqlite(self):
        import sqlite3

        from refpot.sql import Database

        for mode in ("overlay", "modular"):
            with Database(mode=mode) as db:
                control = sqlite3.connect(":memory:")
                self.addCleanup(control.close)
                for sql in (
                    "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer INTEGER NOT NULL, product INTEGER NOT NULL)",
                    "CREATE TABLE prices (id INTEGER PRIMARY KEY, amount INTEGER NOT NULL)",
                ):
                    db.execute(sql)
                    control.execute(sql)
                for table, rows in (
                    ("orders", ((1, 8, 1), (2, 8, 2), (3, 9, 1))),
                    ("prices", ((1, 7), (2, 11))),
                ):
                    for row in rows:
                        sql = f"INSERT INTO {table} VALUES ({','.join('?' for _ in row)})"
                        db.execute(sql, row)
                        control.execute(sql, row)
                query = "SELECT o.customer, COUNT(*) AS n, SUM(p.amount) AS total FROM orders AS o JOIN prices AS p ON o.product = p.id WHERE p.amount >= ? AND o.id > ? GROUP BY o.customer ORDER BY total DESC LIMIT ?"
                expected = tuple(control.execute(query, (7, 0, 5)).fetchall())
                result = db.execute(query, (7, 0, 5))
                self.assertEqual(result.rows, expected)
                self.assertEqual(result.columns, ("customer", "n", "total"))
                self.assertEqual(db.execute(query, (7, 0, 5), explain=True).rows, ())

    def test_second_table_preserves_first_table_rows(self):
        from refpot.sql import Database

        with Database() as db:
            db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, value INTEGER NOT NULL)")
            db.execute("INSERT INTO items VALUES (?, ?)", (1, 7))
            db.execute("CREATE TABLE prices (id INTEGER PRIMARY KEY, amount INTEGER NOT NULL)")
            self.assertEqual(db.execute("SELECT * FROM items").rows, ((1, 7),))

    def test_seeded_queries_and_mutations_against_sqlite(self):
        import random
        import sqlite3

        from refpot.sql import Database

        comparisons = 0
        for mode in ("overlay", "modular"):
            for seed in range(3):
                rng = random.Random(seed)
                with Database(mode=mode) as db:
                    control = sqlite3.connect(":memory:")
                    self.addCleanup(control.close)
                    ddl = "CREATE TABLE data (id INTEGER PRIMARY KEY, dept INTEGER NOT NULL, value INTEGER NOT NULL)"
                    db.execute(ddl)
                    control.execute(ddl)
                    for key in range(30):
                        row = (key, rng.randrange(4), rng.randrange(-20, 21))
                        db.execute("INSERT INTO data VALUES (?, ?, ?)", row)
                        control.execute("INSERT INTO data VALUES (?, ?, ?)", row)
                    control.commit()
                    queries = [
                        ("SELECT * FROM data ORDER BY id", ()),
                        (
                            "SELECT dept, value FROM data WHERE value >= ? AND id < ? ORDER BY dept, value",
                            (-3, 20),
                        ),
                        (
                            "SELECT dept, COUNT(*) AS n, SUM(value) AS total FROM data GROUP BY dept ORDER BY dept",
                            (),
                        ),
                        ("SELECT COUNT(*), SUM(value) FROM data WHERE id < ?", (-1,)),
                        ("SELECT COUNT(*), SUM(value) FROM data", ()),
                        ("SELECT value FROM data ORDER BY value DESC LIMIT ?", (5,)),
                        (
                            "SELECT a.id, b.id FROM data AS a JOIN data AS b ON a.dept = b.dept WHERE a.value > ? ORDER BY a.id, b.id LIMIT ?",
                            (10, 30),
                        ),
                    ]
                    for _ in range(40):
                        value, key = rng.randrange(-100, 101), rng.randrange(35)
                        sql = "UPDATE data SET value = ? WHERE id = ?"
                        with db.transaction(), control:
                            got = db.execute(sql, (value, key))
                            expected = control.execute(sql, (value, key))
                            self.assertEqual(got.affected, expected.rowcount)
                            self.assertEqual(
                                db.execute("SELECT * FROM data ORDER BY id").rows,
                                tuple(control.execute("SELECT * FROM data ORDER BY id")),
                            )
                        for query, params in queries:
                            self.assertEqual(
                                db.execute(query, params).rows,
                                tuple(control.execute(query, params)),
                                (mode, seed, query),
                            )
                            comparisons += 1
                    deleted = db.execute("DELETE FROM data WHERE value < ?", (0,)).affected
                    self.assertEqual(
                        deleted, control.execute("DELETE FROM data WHERE value < ?", (0,)).rowcount
                    )
                    self.assertEqual(
                        db.execute("SELECT * FROM data ORDER BY id").rows,
                        tuple(control.execute("SELECT * FROM data ORDER BY id")),
                    )
        print("Independent SQLite query comparisons:", comparisons)

    def test_rejection_binding_and_explain_preserve_state(self):
        from refpot.sql import Database, SQLError

        with Database() as db:
            db.execute("CREATE TABLE empty (id INTEGER PRIMARY KEY, value INTEGER NOT NULL)")
            for query, params in (
                ("SELECT absent FROM empty", ()),
                ("SELECT id FROM empty WHERE absent = ?", (2,)),
                ("SELECT id FROM empty ORDER BY absent", ()),
                ("SELECT id FROM empty WHERE id = ?", ()),
                ("SELECT id FROM empty", (1,)),
                ("SELECT id FROM empty AS a JOIN empty AS b ON a.id = b.id", ()),
                ("SELECT id, SUM(value) FROM empty", ()),
                ("SELECT * FROM empty; DELETE FROM empty", ()),
                ("CREATE TABLE bad (id INTEGER PRIMARY KEY, value INTEGER)", ()),
                ("CREATE TABLE bad (id INTEGER PRIMARY KEY, id INTEGER NOT NULL)", ()),
                ("UPDATE empty SET id = 2", ()),
                ("SELECT * FROM empty LIMIT -1", ()),
            ):
                with self.subTest(query=query), self.assertRaises(SQLError):
                    db.execute(query, params)
            self.assertEqual(
                db.execute("SELECT COUNT(*), SUM(value) FROM empty").rows, ((0, None),)
            )
            db.execute("INSERT INTO empty VALUES (1, 7)", explain=True)
            self.assertEqual(db.execute("SELECT * FROM empty").rows, ())
            with db.transaction():
                db.execute("INSERT INTO empty VALUES (1, 7)")
                db.execute("COMMIT", explain=True)
                with self.assertRaises(SQLError):
                    db.execute("SELECT absent FROM empty", explain=True)
                self.assertEqual(db.execute("SELECT value FROM empty").rows, ((7,),))
            with self.assertRaises(SQLError), db.transaction():
                db.execute("UPDATE empty SET value = 9")
                db.execute("COMMIT")
            self.assertEqual(db.execute("SELECT value FROM empty").rows, ((7,),))
            for value in (True, 1.5, "1", None, 1 << 63):
                with self.assertRaises((TypeError, OverflowError)):
                    db.execute("INSERT INTO empty VALUES (?, ?)", (2, value))  # pyright: ignore[reportArgumentType]
            for query in ("", "SELECT\0* FROM empty", "x" * 65537):
                with self.assertRaises(ValueError):
                    db.execute(query)

    def test_overflow_ownership_and_detached_results(self):
        import threading

        from refpot.sql import Database, SQLError

        with Database() as db:
            db.execute("CREATE TABLE numbers (id INTEGER PRIMARY KEY, value INTEGER NOT NULL)")
            db.execute("INSERT INTO numbers VALUES (?, ?)", (1, (1 << 63) - 1))
            db.execute("INSERT INTO numbers VALUES (2, 1)")
            with self.assertRaises(SQLError):
                db.execute("SELECT SUM(value) FROM numbers")
            db.execute("INSERT INTO numbers VALUES (?, ?)", (3, -1))
            saved = db.execute("SELECT SUM(value) FROM numbers")
            self.assertEqual(saved.rows, (((1 << 63) - 1,),))
            errors = []

            def wrong_thread():
                try:
                    db.execute("SELECT * FROM numbers")
                except RuntimeError as error:
                    errors.append(str(error))

            thread = threading.Thread(target=wrong_thread)
            thread.start()
            thread.join(timeout=5)
            self.assertFalse(thread.is_alive())
            self.assertEqual(len(errors), 1)
            self.assertTrue(errors[0])
            if hasattr(os, "fork"):
                child = os.fork()
                if child == 0:
                    try:
                        db.execute("SELECT * FROM numbers")
                    except RuntimeError:
                        os._exit(0)
                    os._exit(2)
                _, status = os.waitpid(child, 0)
                self.assertEqual(os.waitstatus_to_exitcode(status), 0)
        self.assertEqual(saved.rows, (((1 << 63) - 1,),))
        with self.assertRaises(RuntimeError):
            db.execute("SELECT * FROM numbers")
        db.close()

    def test_explicit_transaction_failure_aborts_all_prior_writes(self):
        from refpot.sql import Database, SQLError

        for mode in ("overlay", "modular"):
            with Database(mode=mode) as db:
                db.execute("CREATE TABLE stock (id INTEGER PRIMARY KEY, units INTEGER NOT NULL)")
                db.execute("INSERT INTO stock VALUES (1, 10)")
                failures = (
                    ("SELECT missing FROM stock", ()),
                    ("INSERT INTO stock VALUES (1, 2)", ()),
                    ("INSERT INTO stock VALUES (?, ?)", (2,)),
                    ("UPDATE stock SET id = 9", ()),
                    ("DROP TABLE stock", ()),
                )
                for query, parameters in failures:
                    with self.subTest(mode=mode, query=query):
                        db.execute("BEGIN")
                        db.execute("UPDATE stock SET units = 20")
                        with self.assertRaises(SQLError):
                            db.execute(query, parameters)
                        self.assertEqual(db.execute("SELECT * FROM stock").rows, ((1, 10),))
                        with self.assertRaises(SQLError):
                            db.execute("COMMIT")
                db.execute("BEGIN")
                db.execute("UPDATE stock SET units = 30")
                with self.assertRaises(SQLError):
                    db.execute("SELECT absent FROM stock", explain=True)
                self.assertEqual(db.execute("SELECT units FROM stock").rows, ((30,),))
                db.execute("COMMIT")
                self.assertEqual(db.execute("SELECT units FROM stock").rows, ((30,),))

    def test_cancelled_keys_empty_tables_and_detached_immutable_result(self):
        from dataclasses import FrozenInstanceError

        from refpot.sql import Database

        for mode in ("overlay", "modular"):
            with Database(mode=mode) as db:
                db.execute("CREATE TABLE data (id INTEGER PRIMARY KEY, value INTEGER NOT NULL)")
                with db.transaction():
                    for value in range(20):
                        db.execute("INSERT INTO data VALUES (1, ?)", (value,))
                        self.assertEqual(db.execute("DELETE FROM data WHERE id = 1").affected, 1)
                    self.assertEqual(db.execute("SELECT * FROM data").rows, ())
                    db.execute("INSERT INTO data VALUES (1, 7)")
                saved = db.execute("SELECT * FROM data")
                db.execute("DELETE FROM data")
                self.assertEqual(saved.rows, ((1, 7),))
                with self.assertRaises((FrozenInstanceError, AttributeError)):
                    saved.rows = ()  # type: ignore[misc]  # runtime frozen-result regression
                self.assertEqual(
                    db.execute("SELECT COUNT(*), SUM(value) FROM data").rows, ((0, None),)
                )
            self.assertEqual(saved.rows, ((1, 7),))

    def test_invalid_truthy_explain_aborts_explicit_transaction(self):
        from refpot.sql import Database

        with Database() as db:
            db.execute("CREATE TABLE data (id INTEGER PRIMARY KEY, value INTEGER NOT NULL)")
            db.execute("INSERT INTO data VALUES (1, 10)")
            db.execute("BEGIN")
            db.execute("UPDATE data SET value = 20")
            with self.assertRaises(TypeError):
                db.execute("SELECT * FROM data", explain="yes")  # pyright: ignore[reportArgumentType]
            self.assertEqual(db.execute("SELECT value FROM data").rows, ((10,),))

    def test_parameter_iteration_cannot_commit_an_active_transaction(self):
        from refpot.sql import Database

        with Database() as db:
            db.execute("CREATE TABLE data (id INTEGER PRIMARY KEY, value INTEGER NOT NULL)")
            db.execute("INSERT INTO data VALUES (1, 10)")
            db.execute("BEGIN")
            db.execute("UPDATE data SET value = 20")

            def reentrant_parameters():
                db.execute("COMMIT")
                yield 1

            with self.assertRaises((RuntimeError, TypeError)):
                db.execute("SELECT absent FROM data WHERE id = ?", reentrant_parameters())  # pyright: ignore[reportArgumentType]
            self.assertEqual(db.execute("SELECT value FROM data").rows, ((10,),))

    def test_native_binding_rejects_implicit_boolean_coercion(self):
        from refpot import _sql

        db = _sql._Database("overlay")
        try:
            db.execute(
                "CREATE TABLE data (id INTEGER PRIMARY KEY, value INTEGER NOT NULL)", [], False
            )
            for parameters in ([1, True], [True, 1]):
                with self.assertRaises(TypeError):
                    db.execute("INSERT INTO data VALUES (?, ?)", parameters, False)
            with self.assertRaises(TypeError):
                db.execute("SELECT * FROM data", [], 1)  # pyright: ignore[reportArgumentType]
            self.assertEqual(db.execute("SELECT * FROM data", [], False).rows, [])
        finally:
            db.close()

    def test_python_result_allocation_failure_closes_owner(self):
        from refpot import sql as native_sql

        with native_sql.Database() as db:
            db.execute("CREATE TABLE stock (id INTEGER PRIMARY KEY, units INTEGER NOT NULL)")

            def fail_result(*args):
                raise MemoryError("injected detached-result allocation failure")

            with (
                mock.patch.object(native_sql, "Result", fail_result),
                self.assertRaises(MemoryError),
            ):
                db.execute("INSERT INTO stock VALUES (1, 10)")
            with self.assertRaisesRegex(RuntimeError, "closed"):
                db.execute("SELECT * FROM stock")


if __name__ == "__main__":
    unittest.main()
