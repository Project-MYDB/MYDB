/* The first packets of a connection: pg_startup_classify on its own, then
 * pg_conn_service over a socketpair. */
#define _DEFAULT_SOURCE

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "pg_conn.h"
#include "pg_errcodes.h"
#include "pg_protocol.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (cond) { tests_passed++; printf("  PASS: %s\n", msg); } \
    else       { printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while(0)

/* A packet under construction: the bytes after the length field. */
typedef struct { uint8_t b[PG_MAX_STARTUP_BODY + 64]; size_t n; } Pkt;

static void put32(Pkt *p, uint32_t v)
{
    for (int s = 24; s >= 0; s -= 8) p->b[p->n++] = (uint8_t)(v >> s);
}
static void puts0(Pkt *p, const char *s)
{
    size_t l = strlen(s) + 1;
    memcpy(p->b + p->n, s, l);
    p->n += l;
}
static void kv(Pkt *p, const char *k, const char *v) { puts0(p, k); puts0(p, v); }

/* StartupMessage: version, then the settings written by `fill`, then the
 * final \0. */
static Pkt startup(uint32_t version)
{
    Pkt p = { .n = 0 };
    put32(&p, version);
    return p;
}
static void finish(Pkt *p) { p->b[p->n++] = 0; }

static Pkt simple(uint32_t code) { Pkt p = { .n = 0 }; put32(&p, code); return p; }

static void classify(Pkt *p, int ssl_done, int gss_done, PgFirstPacket *out)
{
    pg_startup_classify(p->b, (uint32_t)(p->n + 4), ssl_done, gss_done, out);
}

static int is_error(const PgFirstPacket *o, const char *state)
{
    return o->kind == PG_PKT_ERROR && strcmp(o->err_sqlstate, state) == 0;
}

static void test_classify(void)
{
    PgFirstPacket o;
    Pkt p;

    p = simple(NEGOTIATE_SSL_CODE);
    classify(&p, 0, 0, &o);
    CHECK(o.kind == PG_PKT_SSL_REQUEST, "SSLRequest");
    classify(&p, 1, 0, &o);
    CHECK(is_error(&o, "0A000") && strstr(o.err_message, "1234.5679"),
          "a second SSLRequest is an unsupported protocol");

    p = simple(NEGOTIATE_GSS_CODE);
    classify(&p, 1, 0, &o);
    CHECK(o.kind == PG_PKT_GSS_REQUEST, "GSSENCRequest after SSL");
    classify(&p, 0, 1, &o);
    CHECK(is_error(&o, "0A000"), "a second GSSENCRequest is refused");

    p = simple(CANCEL_REQUEST_CODE); put32(&p, 1); put32(&p, 2);
    classify(&p, 0, 0, &o);
    CHECK(o.kind == PG_PKT_CANCEL, "CancelRequest");
    p = simple(CANCEL_REQUEST_CODE); put32(&p, 1);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "08P01"), "CancelRequest of the wrong length");

    p = startup(PG_PROTOCOL(3, 0));
    kv(&p, "user", "ahmad"); kv(&p, "database", "shop");
    kv(&p, "application_name", "psql"); kv(&p, "client_encoding", "utf8");
    kv(&p, "DateStyle", "ISO"); kv(&p, "extra_float_digits", "3");
    finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(o.kind == PG_PKT_STARTUP && o.version == PG_PROTOCOL(3, 0) &&
          strcmp(o.user, "ahmad") == 0 && strcmp(o.database, "shop") == 0 &&
          strcmp(o.application_name, "psql") == 0 && !o.negotiate,
          "good StartupMessage, other settings ignored");

    p = startup(PG_PROTOCOL(3, 0));
    kv(&p, "user", "u"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(o.kind == PG_PKT_STARTUP && o.database[0] == '\0' &&
          o.application_name[0] == '\0', "database and application_name optional");

    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "database", "shop"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "28000") && strstr(o.err_message, "no PostgreSQL user"),
          "no user");
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", ""); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "28000"), "empty user");

    char name[64];
    memset(name, 'a', 31); name[31] = 0;
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", name); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(o.kind == PG_PKT_STARTUP && strlen(o.user) == 31, "31-character user");
    name[31] = 'a'; name[32] = 0;
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", name); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "28000"), "32-character user is too long");

    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u");     /* no final \0 */
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "08P01"), "missing final terminator");
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u"); puts0(&p, "x");
    p.b[p.n - 1] = 'x';                                    /* unterminated value */
    p.b[p.n++] = 0;
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "08P01"), "a name with no value");
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u"); finish(&p); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "08P01"), "list ends before the packet does");
    p = startup(PG_PROTOCOL(3, 0));
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "08P01"), "no settings at all");

    p = startup(PG_PROTOCOL(2, 0)); kv(&p, "user", "u"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "0A000") && strstr(o.err_message, "2.0"),
          "protocol 2.0 refused");
    p = startup(PG_PROTOCOL(4, 0)); kv(&p, "user", "u"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "0A000"), "protocol 4.0 refused");

    p = startup(PG_PROTOCOL(3, 2)); kv(&p, "user", "u"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(o.kind == PG_PKT_STARTUP && o.negotiate && o.n_pq_options == 0,
          "protocol 3.2 asks for negotiation");
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u");
    kv(&p, "_pq_.foo", "1"); kv(&p, "_pq_.bar", "1"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(o.kind == PG_PKT_STARTUP && o.negotiate && o.n_pq_options == 2 &&
          strcmp(o.pq_options[0], "_pq_.foo") == 0 &&
          strcmp(o.pq_options[1], "_pq_.bar") == 0,
          "_pq_ options are listed");

    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u");
    kv(&p, "client_encoding", "LATIN1"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "22023"), "client_encoding LATIN1 refused");
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u");
    kv(&p, "client_encoding", "SQL_ASCII"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(o.kind == PG_PKT_STARTUP, "client_encoding SQL_ASCII accepted");
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u");
    kv(&p, "replication", "database"); finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "0A000"), "replication refused");

    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u");
    for (int i = 0; i <= PG_MAX_PQ_OPTIONS; i++) {
        char k[32]; snprintf(k, sizeof(k), "_pq_.o%d", i);
        kv(&p, k, "1");
    }
    finish(&p);
    classify(&p, 0, 0, &o);
    CHECK(is_error(&o, "08P01"), "too many _pq_ options");
}

/* ---- pg_conn_service over a socketpair ---- */

static int sv[2];

/* Every login is refused, so no engine is needed here. */
static const PgConfig cfg = { .auth_local = PG_AUTH_REJECT,
                              .auth_host = PG_AUTH_REJECT };

static void send_packet(const Pkt *p)
{
    uint8_t len[4];
    uint32_t l = (uint32_t)(p->n + 4);
    for (int i = 0; i < 4; i++) len[i] = (uint8_t)(l >> (24 - 8 * i));
    if (write(sv[1], len, 4) != 4 ||
        write(sv[1], p->b, p->n) != (ssize_t)p->n) perror("write");
}

/* Everything the server has sent so far. */
static size_t received(uint8_t *buf, size_t cap)
{
    ssize_t n = recv(sv[1], buf, cap, MSG_DONTWAIT);
    return n > 0 ? (size_t)n : 0;
}

/* Is `m` of length n the ErrorResponse FATAL <state> ... with this text? */
static int is_fatal(const uint8_t *m, size_t n, const char *state,
                    const char *text)
{
    return n > 5 && m[0] == 'E' && strstr((const char *)m + 5, "SFATAL") &&
           memmem(m, n, state, 5) && memmem(m, n, text, strlen(text));
}

static void test_service(void)
{
    signal(SIGPIPE, SIG_IGN);
    uint8_t out[512];
    Pkt p;
    PgConn  conn, *pc = &conn;

    /* SSL, then GSS, then Startup: 'N' 'N', then the connection goes on. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pg_conn_init(pc, &cfg, 1);
    p = simple(NEGOTIATE_SSL_CODE);
    send_packet(&p);
    CHECK(pg_conn_service(pc, sv[0], NULL) == 0, "SSLRequest keeps the connection");
    CHECK(received(out, sizeof(out)) == 1 && out[0] == 'N', "answered with one 'N'");
    p = simple(NEGOTIATE_GSS_CODE);
    send_packet(&p);
    CHECK(pg_conn_service(pc, sv[0], NULL) == 0 && received(out, sizeof(out)) == 1 &&
          out[0] == 'N', "GSSENCRequest answered with one 'N'");
    p = startup(PG_PROTOCOL(3, 0));
    kv(&p, "user", "ahmad"); kv(&p, "database", "shop"); finish(&p);
    send_packet(&p);
    CHECK(pg_conn_service(pc, sv[0], NULL) == -1, "StartupMessage: refused when logins are rejected");
    size_t n = received(out, sizeof(out));
    CHECK(is_fatal(out, n, "28000", "rejects connection for user \"ahmad\""),
          "answered with FATAL 28000");
    CHECK(strcmp(pc->user, "ahmad") == 0 && strcmp(pc->database, "shop") == 0 &&
          pc->proto_version == PG_PROTOCOL(3, 0), "startup fields stored");
    pg_conn_release(pc); close(sv[0]); close(sv[1]);

    /* The server never reads past the SSLRequest. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pg_conn_init(pc, &cfg, 1);
    p = simple(NEGOTIATE_SSL_CODE);
    send_packet(&p);
    if (write(sv[1], "zz", 2) != 2) perror("write");
    pg_conn_service(pc, sv[0], NULL);
    char left[4];
    CHECK(recv(sv[0], left, sizeof(left), MSG_DONTWAIT) == 2,
          "bytes after the SSLRequest are left unread");
    pg_conn_release(pc); close(sv[0]); close(sv[1]);

    /* Protocol 3.2: NegotiateProtocolVersion first, with the exact bytes. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pg_conn_init(pc, &cfg, 1);
    p = startup(PG_PROTOCOL(3, 2)); kv(&p, "user", "u"); finish(&p);
    send_packet(&p);
    pg_conn_service(pc, sv[0], NULL);
    n = received(out, sizeof(out));
    static const uint8_t v[] = { 'v', 0, 0, 0, 12, 0, 0, 0, 0, 0, 0, 0, 0 };
    CHECK(n > sizeof(v) && memcmp(out, v, sizeof(v)) == 0 &&
          out[sizeof(v)] == 'E', "3.2 gets 'v' (minor 0, no options), then E");
    pg_conn_release(pc); close(sv[0]); close(sv[1]);

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pg_conn_init(pc, &cfg, 1);
    p = startup(PG_PROTOCOL(3, 0)); kv(&p, "user", "u");
    kv(&p, "_pq_.foo", "1"); finish(&p);
    send_packet(&p);
    pg_conn_service(pc, sv[0], NULL);
    n = received(out, sizeof(out));
    static const char vopt[] = "v\0\0\0\x15\0\0\0\0\0\0\0\x01_pq_.foo";
    CHECK(n > sizeof(vopt) && memcmp(out, vopt, sizeof(vopt)) == 0,
          "_pq_ option named in 'v'");
    pg_conn_release(pc); close(sv[0]); close(sv[1]);

    /* Packets that are closed without a word. */
    static const struct { const char *what; uint32_t len; } silent[] = {
        { "length 7", 7 }, { "length 10001", 10001 },
        { "TLS ClientHello (0x16...)", 0x16030100 },
    };
    for (size_t i = 0; i < sizeof(silent) / sizeof(silent[0]); i++) {
        char msg[64];
        socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
        pg_conn_init(pc, &cfg, 1);
        uint8_t len[4];
        for (int k = 0; k < 4; k++) len[k] = (uint8_t)(silent[i].len >> (24 - 8 * k));
        if (write(sv[1], len, 4) != 4) perror("write");
        snprintf(msg, sizeof(msg), "%s: closed, nothing sent", silent[i].what);
        CHECK(pg_conn_service(pc, sv[0], NULL) == -1 && received(out, sizeof(out)) == 0,
              msg);
        pg_conn_release(pc); close(sv[0]); close(sv[1]);
    }

    /* CancelRequest: closed, nothing sent. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pg_conn_init(pc, &cfg, 1);
    p = simple(CANCEL_REQUEST_CODE); put32(&p, 7); put32(&p, 9);
    send_packet(&p);
    CHECK(pg_conn_service(pc, sv[0], NULL) == -1 && received(out, sizeof(out)) == 0,
          "CancelRequest: closed, nothing sent");
    pg_conn_release(pc); close(sv[0]); close(sv[1]);

    /* Half a packet, then EOF. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pg_conn_init(pc, &cfg, 1);
    uint8_t half[] = { 0, 0, 0, 40, 0, 3 };
    if (write(sv[1], half, sizeof(half)) != (ssize_t)sizeof(half)) perror("write");
    shutdown(sv[1], SHUT_WR);
    CHECK(pg_conn_service(pc, sv[0], NULL) == -1, "EOF in the middle of a packet");
    pg_conn_release(pc); close(sv[0]); close(sv[1]);

    /* Protocol 2.0: FATAL 0A000. */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    pg_conn_init(pc, &cfg, 1);
    p = startup(PG_PROTOCOL(2, 0)); kv(&p, "user", "u"); finish(&p);
    send_packet(&p);
    pg_conn_service(pc, sv[0], NULL);
    n = received(out, sizeof(out));
    CHECK(is_fatal(out, n, "0A000", "unsupported frontend protocol 2.0"),
          "protocol 2.0: FATAL 0A000");
    pg_conn_release(pc); close(sv[0]); close(sv[1]);
}

int main(void)
{
    printf("test_pg_startup\n");
    test_classify();
    test_service();
    printf("%d/%d checks passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
