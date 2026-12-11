#ifndef MYDB_PG_STARTUP_H
#define MYDB_PG_STARTUP_H

#include <stdbool.h>
#include <stdint.h>

#include "common.h"      /* MAX_USERNAME */
#include "pg_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pg_startup.h — what a client sends first on a connection.
 *
 * Four packets have no type byte: SSLRequest, GSSENCRequest, CancelRequest
 * and StartupMessage.  They are told apart by the Int32 code that follows
 * the length.  This file turns the bytes after the length into a decision;
 * it does no I/O.
 */

#define PG_MAX_DBNAME       64
#define PG_MAX_APPNAME      64
#define PG_MAX_PQ_OPTIONS   32
#define PG_MIN_STARTUP_LEN  8
/* The bytes after the length field of the longest legal packet
 * (MAX_STARTUP_PACKET_LENGTH, which counts the length field). */
#define PG_MAX_STARTUP_BODY 9996

typedef enum {
    PG_PKT_SSL_REQUEST,   /* answer with one raw 'N'                     */
    PG_PKT_GSS_REQUEST,   /* the same                                    */
    PG_PKT_CANCEL,        /* close, send nothing                         */
    PG_PKT_STARTUP,       /* a valid StartupMessage; fields are filled   */
    PG_PKT_ERROR          /* send FATAL err_sqlstate / err_message       */
} PgPacketKind;

typedef struct {
    PgPacketKind kind;

    /* PG_PKT_STARTUP */
    uint32_t     version;                       /* e.g. 0x00030000       */
    char         user[MAX_USERNAME];
    char         database[PG_MAX_DBNAME];       /* "" if not given       */
    char         application_name[PG_MAX_APPNAME];
    /* `_pq_.` options the client asked for.  They point into the packet
     * that was parsed and are valid only while it is. */
    const char  *pq_options[PG_MAX_PQ_OPTIONS];
    int          n_pq_options;
    bool         negotiate;     /* send NegotiateProtocolVersion first   */

    /* PG_PKT_ERROR */
    const char  *err_sqlstate;
    char         err_message[192];
} PgFirstPacket;

/* Decide what the packet is.  `len` is the Int32 at the start of the
 * packet, which counts itself, and `body` holds the len - 4 bytes after
 * it.  The caller has checked 8 <= len <= 10000.  `ssl_done` / `gss_done`
 * say whether that request was already answered; a second one is not
 * special and falls through to the version check. */
void pg_startup_classify(const uint8_t *body, uint32_t len,
                         bool ssl_done, bool gss_done, PgFirstPacket *out);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_STARTUP_H */
