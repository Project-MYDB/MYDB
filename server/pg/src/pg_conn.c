#include "pg_conn.h"
#include "pg_errcodes.h"
#include "pg_msg.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* Same two helpers as the MyDB protocol's (protocol.c).  They read and
 * write exactly n bytes and nothing more: after the one-byte answer to an
 * SSLRequest, no byte past the request may have been consumed. */
static int read_exact(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = read(fd, p, n);
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        return -1;                       /* EOF, timeout or error */
    }
    return 0;
}

static int write_exact(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n > 0) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w > 0) { p += w; n -= (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

PgConn *pg_conn_create(void)
{
    PgConn *pc = calloc(1, sizeof(*pc));
    if (!pc) return NULL;
    pc->state = PG_ST_STARTUP;
    pgbuf_init(&pc->out);
    return pc;
}

void pg_conn_free(PgConn *pc)
{
    if (!pc) return;
    pgbuf_free(&pc->out);
    free(pc);
}

void pg_conn_set_timeouts(int fd)
{
    struct timeval tv = { .tv_sec = PG_SOCKET_TIMEOUT_SEC, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* Send everything built so far.  Returns 0, or -1 if it cannot be sent. */
static int flush_out(PgConn *pc, int fd)
{
    int rc = 0;
    if (pc->out.failed)
        rc = -1;
    else if (pc->out.len > 0)
        rc = write_exact(fd, pc->out.data, pc->out.len);
    pgbuf_reset(&pc->out);
    return rc;
}

/* One packet from a client in PG_ST_STARTUP. */
static int service_startup(PgConn *pc, int fd)
{
    uint8_t  lenbuf[4];
    uint8_t  body[PG_MAX_STARTUP_BODY];

    if (read_exact(fd, lenbuf, 4) != 0) return -1;
    uint32_t len = ((uint32_t)lenbuf[0] << 24) | ((uint32_t)lenbuf[1] << 16) |
                   ((uint32_t)lenbuf[2] << 8)  |  (uint32_t)lenbuf[3];

    /* Out of range, or not a startup packet at all (a TLS ClientHello
     * starts with 0x16, which reads as a huge length): close silently. */
    if (len < PG_MIN_STARTUP_LEN || len > MAX_STARTUP_PACKET_LENGTH) return -1;
    if (read_exact(fd, body, len - 4) != 0) return -1;

    PgFirstPacket pkt;
    pg_startup_classify(body, len, pc->sent_ssl_reply, pc->sent_gss_reply, &pkt);

    switch (pkt.kind) {
    case PG_PKT_SSL_REQUEST:
        pc->sent_ssl_reply = 1;
        return write_exact(fd, "N", 1);     /* one raw byte, not a message */

    case PG_PKT_GSS_REQUEST:
        pc->sent_gss_reply = 1;
        return write_exact(fd, "N", 1);

    case PG_PKT_CANCEL:
        return -1;                           /* nothing to cancel; no reply */

    case PG_PKT_ERROR:
        pg_msg_error(&pc->out, "FATAL", pkt.err_sqlstate, pkt.err_message);
        flush_out(pc, fd);
        return -1;

    case PG_PKT_STARTUP:
        break;
    }

    pc->proto_version = pkt.version;
    snprintf(pc->user, sizeof(pc->user), "%s", pkt.user);
    snprintf(pc->database, sizeof(pc->database), "%s", pkt.database);
    snprintf(pc->application_name, sizeof(pc->application_name), "%s",
             pkt.application_name);

    /* We speak 3.0 only: tell a newer client, or one asking for _pq_
     * options, then carry on as 3.0. */
    if (pkt.negotiate)
        pg_msg_negotiate_version(&pc->out, 0, pkt.pq_options,
                                 pkt.n_pq_options);

    /* Login comes in the next milestone. */
    pg_msg_error(&pc->out, "FATAL", SQLSTATE_INVALID_AUTHORIZATION_SPECIFICATION,
                 "MyDB does not accept PostgreSQL logins yet");
    flush_out(pc, fd);
    return -1;
}

int pg_conn_service(PgConn *pc, int fd)
{
    int rc = -1;
    if (pc->state == PG_ST_STARTUP)
        rc = service_startup(pc, fd);
    if (rc != 0) pc->state = PG_ST_CLOSED;
    return rc;
}
