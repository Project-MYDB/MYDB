#include <stdio.h>
#include <string.h>

#include "pg_buf.h"
#include "pg_protocol.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

/* The buffer holds exactly these bytes. */
static int buf_is(const PgBuf *b, const void *want, size_t n)
{
    return !b->failed && b->len == n && memcmp(b->data, want, n) == 0;
}

static void test_known_messages(void)
{
    PgBuf b;
    pgbuf_init(&b);

    size_t at = pgbuf_begin(&b, PqMsg_ReadyForQuery);
    pgbuf_putbyte(&b, 'I');
    pgbuf_end(&b, at);
    static const uint8_t ready[] = { 0x5A, 0, 0, 0, 5, 0x49 };
    CHECK(buf_is(&b, ready, sizeof(ready)), "ReadyForQuery 'I'");

    pgbuf_reset(&b);
    at = pgbuf_begin(&b, PqMsg_AuthenticationRequest);
    pgbuf_put32(&b, AUTH_REQ_OK);
    pgbuf_end(&b, at);
    static const uint8_t auth_ok[] = { 0x52, 0, 0, 0, 8, 0, 0, 0, 0 };
    CHECK(buf_is(&b, auth_ok, sizeof(auth_ok)), "AuthenticationOk");

    pgbuf_reset(&b);
    at = pgbuf_begin(&b, PqMsg_ParameterStatus);
    pgbuf_putstr(&b, "client_encoding");
    pgbuf_putstr(&b, "UTF8");
    pgbuf_end(&b, at);
    static const char param[] = "S\0\0\0\x19" "client_encoding\0" "UTF8";
    CHECK(buf_is(&b, param, sizeof(param)),   /* sizeof counts UTF8's \0 */
          "ParameterStatus, length 25");

    pgbuf_free(&b);
}

static void test_integers(void)
{
    PgBuf b;
    pgbuf_init(&b);

    pgbuf_put16(&b, 0x0102);
    pgbuf_put32(&b, 0x01020304);
    static const uint8_t be[] = { 1, 2, 1, 2, 3, 4 };
    CHECK(buf_is(&b, be, sizeof(be)), "put16 / put32 are big-endian");

    pgbuf_reset(&b);
    pgbuf_put32(&b, -1);
    pgbuf_put16(&b, -1);
    static const uint8_t neg[] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    CHECK(buf_is(&b, neg, sizeof(neg)), "-1 is all ones (SQL NULL length)");

    pgbuf_free(&b);
}

static void test_two_messages(void)
{
    PgBuf b;
    pgbuf_init(&b);

    size_t at = pgbuf_begin(&b, PqMsg_CommandComplete);
    pgbuf_putstr(&b, "BEGIN");
    pgbuf_end(&b, at);
    at = pgbuf_begin(&b, PqMsg_ReadyForQuery);
    pgbuf_putbyte(&b, 'T');
    pgbuf_end(&b, at);

    static const char want[] = "C\0\0\0\x0A" "BEGIN\0" "Z\0\0\0\x05" "T";
    CHECK(buf_is(&b, want, sizeof(want) - 1), "two messages back to back");

    pgbuf_free(&b);
}

static void test_growth(void)
{
    PgBuf b;
    pgbuf_init(&b);

    enum { N = 100000 };
    size_t at = pgbuf_begin(&b, PqMsg_DataRow);
    for (int i = 0; i < N; i++)
        pgbuf_putbyte(&b, (uint8_t)(i % 251));
    pgbuf_end(&b, at);

    CHECK(!b.failed && b.len == 1 + 4 + N, "buffer grows");

    static const uint8_t head[] = { 'D', 0x00, 0x01, 0x86, 0xA4 };  /* N + 4 */
    CHECK(memcmp(b.data, head, sizeof(head)) == 0, "length of a large message");

    int intact = 1;
    for (int i = 0; i < N; i++)
        if (b.data[5 + i] != (uint8_t)(i % 251)) intact = 0;
    CHECK(intact, "data survives reallocation");

    pgbuf_free(&b);
    CHECK(b.data == NULL && b.len == 0 && b.cap == 0, "free empties the buffer");
}

static void test_failed_is_sticky(void)
{
    PgBuf b;
    pgbuf_init(&b);

    size_t at = pgbuf_begin(&b, PqMsg_DataRow);
    size_t len = b.len;
    uint8_t one = 0;
    pgbuf_putbytes(&b, &one, SIZE_MAX);      /* refused before any copy */
    CHECK(b.failed && b.len == len, "oversized write sets failed");

    pgbuf_put32(&b, 1);
    pgbuf_end(&b, at);
    CHECK(b.failed && b.len == len, "later writes do nothing");

    pgbuf_reset(&b);
    pgbuf_putbyte(&b, 'x');
    CHECK(!b.failed && b.len == 1, "reset clears failed");

    pgbuf_free(&b);
}

int main(void)
{
    printf("test_pg_buf\n");
    test_known_messages();
    test_integers();
    test_two_messages();
    test_growth();
    test_failed_is_sticky();

    printf("%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
