#include "pg_conn.h"
#include "pg_auth.h"
#include "pg_errcodes.h"
#include "pg_io.h"
#include "pg_msg.h"
#include "pg_protocol.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>

PgConn *pg_conn_create(const PgConfig *cfg, int is_local)
{
    PgConn *pc = calloc(1, sizeof(*pc));
    if (!pc) return NULL;
    pc->state         = PG_ST_STARTUP;
    pc->cfg           = cfg;
    pc->is_local      = is_local;
    pc->conn_id       = -1;
    pc->auth_deadline = pg_now() + PG_AUTH_TIMEOUT_SEC;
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

void pg_conn_fatal(PgConn *pc, int fd, const char *sqlstate,
                   const char *fmt, ...)
{
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    pg_msg_error(&pc->out, "FATAL", sqlstate, msg);
    pg_flush(&pc->out, fd);
}

int pg_conn_check_timeout(PgConn *pc, int fd)
{
    if (pc->state != PG_ST_STARTUP && pc->state != PG_ST_AUTH_PASSWORD)
        return 0;
    if (pg_now() < pc->auth_deadline) return 0;

    pg_conn_fatal(pc, fd, SQLSTATE_QUERY_CANCELED,
                  "canceling authentication due to timeout");
    pc->state = PG_ST_CLOSED;
    return -1;
}

/* One packet from a client in PG_ST_STARTUP. */
static int service_startup(PgConn *pc, int fd, struct EngineState *eng)
{
    uint8_t  lenbuf[4];
    uint8_t  body[PG_MAX_STARTUP_BODY];

    if (pg_read_exact(fd, lenbuf, 4) != 0) return -1;
    uint32_t len = ((uint32_t)lenbuf[0] << 24) | ((uint32_t)lenbuf[1] << 16) |
                   ((uint32_t)lenbuf[2] << 8)  |  (uint32_t)lenbuf[3];

    /* Out of range, or not a startup packet at all (a TLS ClientHello
     * starts with 0x16, which reads as a huge length): close silently. */
    if (len < PG_MIN_STARTUP_LEN || len > MAX_STARTUP_PACKET_LENGTH) return -1;
    if (pg_read_exact(fd, body, len - 4) != 0) return -1;

    PgFirstPacket pkt;
    pg_startup_classify(body, len, pc->sent_ssl_reply, pc->sent_gss_reply, &pkt);

    switch (pkt.kind) {
    case PG_PKT_SSL_REQUEST:
        pc->sent_ssl_reply = 1;
        return pg_write_exact(fd, "N", 1);   /* one raw byte, not a message */

    case PG_PKT_GSS_REQUEST:
        pc->sent_gss_reply = 1;
        return pg_write_exact(fd, "N", 1);

    case PG_PKT_CANCEL:
        return -1;                           /* nothing to cancel; no reply */

    case PG_PKT_ERROR:
        pg_conn_fatal(pc, fd, pkt.err_sqlstate, "%s", pkt.err_message);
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
     * options, then carry on as 3.0.  It goes out with whatever the login
     * sends next. */
    if (pkt.negotiate)
        pg_msg_negotiate_version(&pc->out, 0, pkt.pq_options,
                                 pkt.n_pq_options);

    return pg_auth_start(pc, fd, eng);
}

static int send_ready(PgConn *pc, int fd)
{
    size_t at = pgbuf_begin(&pc->out, PqMsg_ReadyForQuery);
    pgbuf_putbyte(&pc->out, 'I');
    pgbuf_end(&pc->out, at);
    return pg_flush(&pc->out, fd);
}

/* One message from a logged-in client.  Queries are not run yet. */
static int service_ready(PgConn *pc, int fd)
{
    uint8_t  type;
    uint32_t len;
    if (pg_read_msg_header(fd, &type, &len) != 0) return -1;
    if (len < 4 || len > PG_MAX_MESSAGE_LEN) {
        pg_conn_fatal(pc, fd, SQLSTATE_PROTOCOL_VIOLATION,
                      "invalid message length");
        return -1;
    }
    if (pg_skip(fd, len - 4) != 0) return -1;

    switch (type) {
    case PqMsg_Terminate:
        return -1;

    case PqMsg_Query:
        pg_msg_error(&pc->out, "ERROR", SQLSTATE_FEATURE_NOT_SUPPORTED,
                     "MyDB does not run queries over the PostgreSQL protocol yet");
        return send_ready(pc, fd);   /* every Query ends with ReadyForQuery */

    case PqMsg_Sync:
        return send_ready(pc, fd);

    default:
        pg_conn_fatal(pc, fd, SQLSTATE_FEATURE_NOT_SUPPORTED,
                      "message type %d is not supported yet", type);
        return -1;
    }
}

int pg_conn_service(PgConn *pc, int fd, struct EngineState *eng)
{
    int rc = -1;
    switch (pc->state) {
    case PG_ST_STARTUP:       rc = service_startup(pc, fd, eng); break;
    case PG_ST_AUTH_PASSWORD: rc = pg_auth_password(pc, fd, eng); break;
    case PG_ST_READY:         rc = service_ready(pc, fd); break;
    case PG_ST_CLOSED:        break;
    }
    if (rc != 0) pc->state = PG_ST_CLOSED;
    return rc;
}
