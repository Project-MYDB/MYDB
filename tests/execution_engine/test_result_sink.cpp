/*
 * test_result_sink.cpp — what the executor sends to a ResultSink.
 *
 * A recording sink captures every callback of engine_execute_sql_sink(), so
 * the columns, types, rows, tags and errors of each statement type can be
 * checked without any text formatting.
 */

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "engine.h"
#include "common.h"
}

#define ROOT  "/tmp/mydb_test_result_sink"
#define USER  "root"
#define PASS  "pass"

static int tests_run = 0, tests_passed = 0;
#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else      { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

struct Rec {
    std::vector<SinkColumn>               cols;      /* of the last result set */
    std::vector<std::string>              names;
    std::vector<std::vector<std::string>> rows;
    std::vector<std::vector<int>>         nulls;
    int  n_begin = 0, n_complete = 0, n_error = 0;
    std::string tag, text, err;
    int64_t     tag_rows = -2;
    int         err_rc = 0;
};

static int r_begin(void *c, const SinkColumn *cols, int n)
{
    Rec *r = (Rec *)c;
    r->n_begin++;
    r->names.clear();
    r->cols.assign(cols, cols + n);
    for (int i = 0; i < n; i++) r->names.push_back(cols[i].name);
    for (int i = 0; i < n; i++) r->cols[i].name = nullptr;
    r->rows.clear();
    r->nulls.clear();
    return 0;
}
static int r_row(void *c, const SinkCell *cells, int n)
{
    Rec *r = (Rec *)c;
    std::vector<std::string> row;
    std::vector<int> nl;
    for (int i = 0; i < n; i++) {
        row.push_back(cells[i].is_null ? "" : cells[i].text);
        nl.push_back(cells[i].is_null);
    }
    r->rows.push_back(row);
    r->nulls.push_back(nl);
    return 0;
}
static int r_complete(void *c, const char *tag, int64_t rows, const char *text)
{
    Rec *r = (Rec *)c;
    r->n_complete++;
    r->tag = tag ? tag : "";
    r->tag_rows = rows;
    r->text = text ? text : "(none)";
    return 0;
}
static int r_error(void *c, int rc, const char *, const char *msg, const char *)
{
    Rec *r = (Rec *)c;
    r->n_error++;
    r->err_rc = rc;
    r->err = msg ? msg : "";
    return 0;
}
static int r_text(void *, const char *) { return 0; }
static int r_notice(void *, const char *, const char *) { return 0; }

static EngineState eng;
static Rec rec;

static int run(const char *sql, int pg_style = 1)
{
    rec = Rec();
    ResultSink s = {};
    s.ctx = &rec; s.pg_style = pg_style;
    s.begin_rows = r_begin; s.row = r_row; s.complete = r_complete;
    s.error = r_error; s.text = r_text; s.notice = r_notice;
    return engine_execute_sql_sink(&eng, 0, sql, &s);
}

static bool one_ending() { return rec.n_complete + rec.n_error == 1; }

int main()
{
    printf("=== test_result_sink ===\n");
    (void)!system("rm -rf " ROOT);
    if (engine_bootstrap(ROOT, USER, PASS) != MYDB_OK ||
        engine_start(ROOT, USER, PASS, &eng) != MYDB_OK) {
        printf("  FATAL: cannot start the engine\n");
        return 1;
    }

    printf("\n[statements without rows]\n");
    CHECK(run("CREATE DATABASE d;") == MYDB_OK && one_ending() && rec.n_complete == 1 &&
          rec.tag == "CREATE SCHEMA" && rec.n_begin == 0, "CREATE DATABASE -> CREATE SCHEMA");
    CHECK(run("USE d;") == MYDB_OK && rec.tag == "SET", "USE -> SET");
    CHECK(run("CREATE TABLE t (id INT PRIMARY KEY, name VARCHAR(20), "
              "price DECIMAL(8,2), ok BOOL, born DATE, seen DATETIME, "
              "kind ENUM('a','b'));") == MYDB_OK && rec.tag == "CREATE TABLE",
          "CREATE TABLE");
    CHECK(run("INSERT INTO t VALUES (1,'Ann',0.50,true,'2026-12-07',"
              "'2026-12-07 14:05:09','b');") == MYDB_OK &&
          rec.tag == "INSERT" && rec.tag_rows == 1, "INSERT: tag and row count");
    CHECK(run("INSERT INTO t VALUES (2,'Bob',12.25,false,NULL,NULL,NULL);") == MYDB_OK,
          "INSERT with NULLs");
    CHECK(run("UPDATE t SET name = 'Bo' WHERE id = 2;") == MYDB_OK &&
          rec.tag == "UPDATE" && rec.tag_rows == 1, "UPDATE");
    CHECK(run("DELETE FROM t WHERE id = 999;") == MYDB_OK &&
          rec.tag == "DELETE" && rec.tag_rows == 0, "DELETE: 0 rows");
    CHECK(run("BEGIN;") == MYDB_OK && rec.tag == "BEGIN" &&
          run("COMMIT;") == MYDB_OK && rec.tag == "COMMIT", "BEGIN, COMMIT");

    printf("\n[SELECT: columns and types]\n");
    CHECK(run("SELECT * FROM t;") == MYDB_OK && one_ending() && rec.n_begin == 1 &&
          rec.tag == "SELECT" && rec.rows.size() == 2, "SELECT *: one result set, 2 rows");
    CHECK(rec.cols.size() == 7 &&
          rec.cols[0].type == SINK_INT4 && rec.cols[1].type == SINK_VARCHAR &&
          rec.cols[1].typmod == 20 && rec.cols[2].type == SINK_NUMERIC &&
          rec.cols[2].typmod == ((8 << 16) | 2) && rec.cols[3].type == SINK_BOOL &&
          rec.cols[4].type == SINK_DATE && rec.cols[5].type == SINK_TIMESTAMP &&
          rec.cols[6].type == SINK_TEXT, "types: int4, varchar(20), numeric(8,2), bool, date, timestamp, enum->text");
    CHECK(rec.names[1] == "name" && rec.names[6] == "kind", "column names");

    printf("\n[SELECT: values in PostgreSQL style]\n");
    CHECK(rec.rows[0][0] == "1" && rec.rows[0][1] == "Ann", "int and varchar");
    CHECK(rec.rows[0][2] == "0.50", "decimal with its scale");
    CHECK(rec.rows[0][3] == "t" && rec.rows[1][3] == "f", "bool is t / f");
    CHECK(rec.rows[0][4] == "2026-12-07", "date is YYYY-MM-DD");
    CHECK(rec.rows[0][5] == "2026-12-07 14:05:09", "timestamp");
    CHECK(rec.rows[0][6] == "b", "enum label");
    CHECK(rec.nulls[1][4] == 1 && rec.nulls[1][5] == 1 && rec.nulls[1][6] == 1 &&
          rec.nulls[0][4] == 0, "NULL is flagged, not the text \"NULL\"");

    printf("\n[SELECT: values in MyDB style]\n");
    CHECK(run("SELECT ok, born FROM t WHERE id = 1;", 0) == MYDB_OK &&
          rec.rows[0][0] == "true" && rec.rows[0][1] == "07-12-2026",
          "pg_style 0: true, DD-MM-YYYY (unchanged)");

    printf("\n[SELECT: projections, aggregates, groups, joins]\n");
    CHECK(run("SELECT name AS who, id FROM t;") == MYDB_OK &&
          rec.names[0] == "who" && rec.cols[0].type == SINK_VARCHAR &&
          rec.cols[1].type == SINK_INT4, "alias and projection");
    CHECK(run("SELECT COUNT(*), SUM(id), AVG(id), MIN(price), MAX(name) FROM t;") == MYDB_OK &&
          rec.cols[0].type == SINK_INT8 && rec.cols[1].type == SINK_INT8 &&
          rec.cols[2].type == SINK_NUMERIC && rec.cols[3].type == SINK_NUMERIC &&
          rec.cols[4].type == SINK_VARCHAR && rec.rows.size() == 1 &&
          rec.rows[0][0] == "2" && rec.rows[0][1] == "3",
          "COUNT int8, SUM(int) int8, AVG numeric, MIN/MAX keep the type");
    CHECK(run("SELECT SUM(price) FROM t;") == MYDB_OK && rec.cols[0].type == SINK_NUMERIC,
          "SUM(decimal) is numeric");
    CHECK(run("SELECT ok, COUNT(*) FROM t GROUP BY ok;") == MYDB_OK &&
          rec.cols[0].type == SINK_BOOL && rec.cols[1].type == SINK_INT8 &&
          rec.rows.size() == 2, "GROUP BY");
    run("CREATE TABLE u (id INT PRIMARY KEY, tid INT);");
    run("INSERT INTO u VALUES (1, 1);");
    CHECK(run("SELECT t.name, u.id FROM t JOIN u ON t.id = u.tid;") == MYDB_OK &&
          rec.cols.size() == 2 && rec.cols[0].type == SINK_VARCHAR &&
          rec.cols[1].type == SINK_INT4 && rec.names[0] == "t.name" &&
          rec.rows.size() == 1, "JOIN");
    CHECK(run("SELECT * FROM t WHERE id = 999;") == MYDB_OK && rec.n_begin == 1 &&
          rec.rows.empty() && rec.cols.size() == 7, "no rows: columns are still sent");

    printf("\n[SHOW and DESCRIBE]\n");
    CHECK(run("SHOW TABLES;") == MYDB_OK && rec.cols.size() == 1 &&
          rec.cols[0].type == SINK_TEXT && rec.rows.size() == 2 &&
          rec.tag == "SHOW", "SHOW TABLES: a text column, tag SHOW");
    CHECK(run("DESCRIBE t;") == MYDB_OK && rec.cols.size() == 8 && rec.rows.size() == 7,
          "DESCRIBE: 8 text columns, 7 rows");

    printf("\n[errors]\n");
    CHECK(run("SELECT * FROM nope;") == MYDB_ERR_NOT_FOUND && one_ending() &&
          rec.n_error == 1 && rec.n_begin == 0 && rec.err == "table 'nope' does not exist",
          "unknown table: one error, no prefix");
    CHECK(run("SELEC 1;") == MYDB_ERR && one_ending() && rec.n_error == 1 &&
          rec.err.find("parse error") == 0, "parse error goes to error()");
    CHECK(run("INSERT INTO t VALUES (1,'x',1.00,true,NULL,NULL,NULL);") == MYDB_ERR_DUPLICATE &&
          rec.n_error == 1 && rec.err_rc == MYDB_ERR_DUPLICATE, "duplicate key: rc passed on");
    CHECK(run("COMMIT;") == MYDB_ERR_NO_TXN && rec.n_error == 1, "COMMIT with no transaction");

    engine_close(&eng);
    (void)!system("rm -rf " ROOT);
    printf("\n%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
