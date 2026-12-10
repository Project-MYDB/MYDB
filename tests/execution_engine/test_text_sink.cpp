/*
 * test_text_sink.cpp — TextSink turns sink callbacks into the MyDB client's
 * text, and the sink helpers the handlers use.
 */

#include <cstdio>
#include <cstdint>
#include <cstring>

#include "text_sink.hpp"

static int tests_run = 0, tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else      { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

static const SinkColumn COLS[] = {
    { "id",   SINK_INT4,    -1 },
    { "name", SINK_VARCHAR, 20 },
};

int main()
{
    printf("=== test_text_sink ===\n");
    char out[1024];

    {   /* a message */
        TextSink t(out, sizeof(out));
        ResultSink *s = t.sink();
        CHECK(out[0] == '\0', "buffer is empty at the start");
        CHECK(s->complete(s->ctx, "INSERT", 1, "OK  1 row affected") == 0 &&
              strcmp(out, "OK  1 row affected") == 0, "complete(text) prints the text");
    }
    {   /* an error */
        TextSink t(out, sizeof(out));
        ResultSink *s = t.sink();
        s->error(s->ctx, -2, nullptr, "table 'x' does not exist", nullptr);
        CHECK(strcmp(out, "  Error: table 'x' does not exist") == 0,
              "error prints \"  Error: \" and the message");
    }
    {   /* a table */
        TextSink t(out, sizeof(out));
        ResultSink *s = t.sink();
        SinkCell r1[2] = { { "1", 0 }, { "Alice", 0 } };
        SinkCell r2[2] = { { "22", 0 }, { nullptr, 1 } };
        s->begin_rows(s->ctx, COLS, 2);
        s->row(s->ctx, r1, 2);
        s->row(s->ctx, r2, 2);
        s->complete(s->ctx, "SELECT", -1, nullptr);
        CHECK(strcmp(out, "id  name\n"
                          "--  -----\n"
                          "1   Alice\n"
                          "22  NULL\n"
                          "\n(2 rows)") == 0,
              "a table: aligned columns, NULL, footer");
    }
    {   /* empty table */
        TextSink t(out, sizeof(out));
        ResultSink *s = t.sink();
        s->begin_rows(s->ctx, COLS, 2);
        s->complete(s->ctx, "SELECT", -1, nullptr);
        CHECK(strcmp(out, "id  name\n--  ----\n\n(0 rows)") == 0, "no rows: (0 rows)");
    }
    {   /* a table that is cut short by an error */
        TextSink t(out, sizeof(out));
        ResultSink *s = t.sink();
        SinkCell r1[2] = { { "1", 0 }, { "A", 0 } };
        s->begin_rows(s->ctx, COLS, 2);
        s->row(s->ctx, r1, 2);
        s->error(s->ctx, -1, nullptr, "boom", nullptr);
        CHECK(strstr(out, "(1 row)") && strstr(out, "  Error: boom"),
              "an error after rows prints both");
    }
    {   /* the text style is the MyDB one */
        TextSink t(out, sizeof(out));
        CHECK(t.sink()->pg_style == 0, "pg_style is 0");
    }
    {   /* a small buffer is never overrun */
        char small[64];
        TextSink t(small, sizeof(small));
        ResultSink *s = t.sink();
        s->complete(s->ctx, "X", -1, "0123456789012345678901234567890123456789012345678901234567890123456789");
        CHECK(strlen(small) < sizeof(small), "output is cut to the buffer");
    }
    {   /* format_error_message and format_error agree */
        char a[128], b[128];
        format_error_message(MYDB_ERR_DUPLICATE, a, sizeof(a), "t");
        format_error(MYDB_ERR_DUPLICATE, b, sizeof(b), "t");
        CHECK(strcmp(a, "duplicate key value: t") == 0 &&
              strcmp(b, "  Error: duplicate key value: t") == 0,
              "format_error_message is format_error without the prefix");
    }

    {   /* PostgreSQL text format of single values */
        ColumnDef d = {};
        d.type = TYPE_DECIMAL; d.scale = 2; d.max_len = 8;
        Value v = {};
        v.type = TYPE_DECIMAL;
        v.v.decimal_val = -50;
        CHECK(pg_value_to_text(v, d) == "-0.50", "pg: -0.50 keeps its sign");
        v.v.decimal_val = -1275;
        CHECK(pg_value_to_text(v, d) == "-12.75", "pg: -12.75");
        v.v.decimal_val = 5;
        CHECK(pg_value_to_text(v, d) == "0.05", "pg: 0.05");
        v.v.decimal_val = INT64_MIN;
        CHECK(pg_value_to_text(v, d).find("-92233720368547758") == 0,
              "pg: INT64_MIN does not overflow");

        ColumnDef b = {}; b.type = TYPE_BOOL;
        Value bv = {}; bv.type = TYPE_BOOL; bv.v.bool_val = 1;
        CHECK(pg_value_to_text(bv, b) == "t", "pg: bool true is t");
        bv.v.bool_val = 0;
        CHECK(pg_value_to_text(bv, b) == "f", "pg: bool false is f");

        ColumnDef dt = {}; dt.type = TYPE_DATE;
        Value dv = {}; dv.type = TYPE_DATE; dv.v.date_val = 20261207;
        CHECK(pg_value_to_text(dv, dt) == "2026-12-07", "pg: date is ISO");
        CHECK(value_to_str(dv, dt) == "07-12-2026", "MyDB style date is unchanged");

        ColumnDef ts = {}; ts.type = TYPE_DATETIME;
        Value tv = {}; tv.type = TYPE_DATETIME; tv.v.datetime_val = 20261207140509LL;
        CHECK(pg_value_to_text(tv, ts) == "2026-12-07 14:05:09", "pg: timestamp");
    }

    printf("\n%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
