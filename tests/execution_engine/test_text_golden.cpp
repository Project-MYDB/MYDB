/*
 * test_text_golden.cpp — the MyDB client's text output, byte for byte.
 *
 * Runs a fixed list of statements through engine_execute_sql() and compares
 * each result (return code and text, with the "(N.NNs)" timing removed)
 * with golden/text_output.txt.  It was recorded BEFORE the executor was
 * changed to send results to a ResultSink, so it proves that the text
 * client still sees exactly what it saw before.
 *
 * To record again after a deliberate change to the text:
 *     GOLDEN_RECORD=1 ./test_text_golden
 * and review the diff of golden/text_output.txt.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "engine.h"
#include "common.h"
}

#ifndef GOLDEN_FILE
#error "GOLDEN_FILE must name golden/text_output.txt"
#endif

#define ROOT  "/tmp/mydb_test_text_golden"
#define USER  "root"
#define PASS  "pass"

static const char *const STATEMENTS[] = {
    /* databases and tables */
    "CREATE DATABASE shop;",
    "CREATE DATABASE shop;",
    "SHOW DATABASES;",
    "USE shop;",
    "DATABASE;",
    "CREATE TABLE customers (id INT PRIMARY KEY, name VARCHAR(30) NOT NULL, "
        "balance DECIMAL(10,2), vip BOOL, joined DATE, last_seen DATETIME, "
        "tier ENUM('basic','gold','vip'));",
    "CREATE TABLE orders (id INT PRIMARY KEY, customer_id INT, amount INT, "
        "FOREIGN KEY (customer_id) REFERENCES customers(id));",
    "CREATE TABLE orders (id INT PRIMARY KEY);",
    "CREATE INDEX ON orders(customer_id);",
    "SHOW TABLES;",
    "DESCRIBE customers;",
    "DESCRIBE TABLE orders;",
    /* DESCRIBE SCHEMA / PARTITION print timestamps and paths: not repeatable. */
    /* inserts */
    "INSERT INTO customers VALUES (1, 'Ann', 10.50, true, '2026-12-07', "
        "'2026-12-07 14:05:09', 'gold');",
    "INSERT INTO customers VALUES (2, 'Bob', -0.50, false, '2025-01-31', "
        "'2025-01-31 00:00:01', 'basic');",
    "INSERT INTO customers VALUES (3, 'Cy', -12.75, NULL, NULL, NULL, NULL);",
    "INSERT INTO customers VALUES (4, 'Di', 0.05, true, '2024-02-29', "
        "'2024-02-29 23:59:59', 'vip');",
    "INSERT INTO customers VALUES (1, 'Dup', 1.00, true, NULL, NULL, NULL);",
    "INSERT INTO orders VALUES (10, 1, 100);",
    "INSERT INTO orders VALUES (11, 1, 250);",
    "INSERT INTO orders VALUES (12, 2, 75);",
    "INSERT INTO orders VALUES (13, 99, 5);",
    /* queries */
    "SELECT * FROM customers;",
    "SELECT name, balance FROM customers;",
    "SELECT name AS who, vip FROM customers WHERE id > 1;",
    "SELECT * FROM customers WHERE name = 'nobody';",
    "SELECT * FROM customers WHERE balance < 0 ORDER BY balance;",
    "SELECT id, name FROM customers ORDER BY id DESC LIMIT 2;",
    "SELECT COUNT(DISTINCT customer_id) FROM orders;",
    "SELECT COUNT(*) FROM orders;",
    "SELECT COUNT(*), SUM(amount), MIN(amount), MAX(amount), AVG(amount) FROM orders;",
    "SELECT COUNT(vip) AS n FROM customers;",
    "SELECT MIN(balance), MAX(balance), SUM(balance) FROM customers;",
    "SELECT customer_id, COUNT(*), SUM(amount) FROM orders GROUP BY customer_id;",
    "SELECT customer_id, SUM(amount) AS total FROM orders GROUP BY customer_id "
        "HAVING total > 100;",
    "SELECT customers.name, orders.amount FROM customers "
        "JOIN orders ON customers.id = orders.customer_id;",
    "SELECT c.name, o.amount FROM customers c "
        "JOIN orders o ON c.id = o.customer_id WHERE o.amount > 80 ORDER BY o.amount;",
    "SELECT * FROM customers WHERE name LIKE 'A%';",
    "SELECT * FROM customers WHERE vip IS NULL;",
    "SELECT * FROM missing;",
    "SELECT nope FROM customers;",
    "SELEC 1;",
    /* update and delete */
    "UPDATE customers SET balance = 99.99 WHERE id = 3;",
    "UPDATE customers SET balance = 1.00 WHERE id = 1000;",
    "SELECT id, balance FROM customers WHERE id = 3;",
    "DELETE FROM orders WHERE id = 12;",
    "DELETE FROM orders WHERE id = 1234;",
    "DELETE FROM customers WHERE id = 1;",
    /* transactions */
    "COMMIT;",
    "ROLLBACK;",
    "BEGIN;",
    "BEGIN;",
    "INSERT INTO orders VALUES (20, 4, 1);",
    "ROLLBACK;",
    "SELECT COUNT(*) FROM orders;",
    "BEGIN;",
    "INSERT INTO orders VALUES (21, 4, 2);",
    "COMMIT;",
    "SELECT COUNT(*) FROM orders;",
    /* utility and users */
    "ANALYZE TABLE orders;",
    /* SHOW USERS prints login times: not repeatable. */
    "SHOW GRANTS;",
    "CREATE USER alice IDENTIFIED BY 'pw12345678';",
    "CREATE USER alice IDENTIFIED BY 'pw12345678';",
    "ALTER USER alice IDENTIFIED BY 'newpw1234567';",
    "ALTER USER alice SET QUOTA 200M;",
    "DROP USER alice;",
    "DROP USER alice;",
    /* drops */
    "DROP TABLE orders;",
    "DROP TABLE orders;",
    "SHOW TABLES;",
    "DISCONNECT;",
    "SHOW TABLES;",
    "DROP DATABASE shop;",
    "SHOW DATABASES;",
};

/* "text  (0.12s)" -> "text": the timing changes on every run. */
static std::string strip_timing(std::string s)
{
    size_t p = s.rfind("  (");
    if (p != std::string::npos && s.size() > p + 4 &&
        s.compare(s.size() - 2, 2, "s)") == 0) {
        bool digits = true;
        for (size_t i = p + 3; i + 2 < s.size(); i++)
            if (!(isdigit((unsigned char)s[i]) || s[i] == '.')) digits = false;
        if (digits) s.erase(p);
    }
    return s;
}

int main()
{
    printf("=== test_text_golden ===\n");
    (void)!system("rm -rf " ROOT);
    EngineState eng;
    if (engine_bootstrap(ROOT, USER, PASS) != MYDB_OK ||
        engine_start(ROOT, USER, PASS, &eng) != MYDB_OK) {
        printf("  FATAL: cannot start the engine\n");
        return 1;
    }

    std::string got;
    static char res[65536];
    for (const char *q : STATEMENTS) {
        res[0] = '\0';
        int rc = engine_execute_sql(&eng, 0, q, res, sizeof(res));
        got += "### ";
        got += q;
        got += "\nrc=" + std::to_string(rc) + "\n";
        got += strip_timing(res);
        got += "\n";
    }
    engine_close(&eng);
    (void)!system("rm -rf " ROOT);

    if (getenv("GOLDEN_RECORD")) {
        FILE *f = fopen(GOLDEN_FILE, "wb");
        if (!f) { printf("  FATAL: cannot write %s\n", GOLDEN_FILE); return 1; }
        fwrite(got.data(), 1, got.size(), f);
        fclose(f);
        printf("  recorded %zu bytes in %s\n", got.size(), GOLDEN_FILE);
        return 0;
    }

    FILE *f = fopen(GOLDEN_FILE, "rb");
    if (!f) { printf("  FATAL: cannot read %s\n", GOLDEN_FILE); return 1; }
    std::string want;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) want.append(buf, n);
    fclose(f);

    if (got == want) {
        printf("  PASS: output of %zu statements is unchanged\n",
               sizeof(STATEMENTS) / sizeof(STATEMENTS[0]));
        return 0;
    }

    /* Show the first statement whose output differs. */
    size_t i = 0;
    while (i < got.size() && i < want.size() && got[i] == want[i]) i++;
    size_t s = got.rfind("### ", i);
    printf("  FAIL: output differs near byte %zu, in the statement:\n      %.*s\n",
           i, (int)(got.find('\n', s == std::string::npos ? 0 : s) - (s == std::string::npos ? 0 : s)),
           got.c_str() + (s == std::string::npos ? 0 : s));
    printf("  got:  %.200s\n  want: %.200s\n", got.c_str() + i,
           want.size() > i ? want.c_str() + i : "(end)");
    return 1;
}
