#ifndef MYDB_PG_CONFIG_H
#define MYDB_PG_CONFIG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PG_DEFAULT_PORT  5432

/* How a PostgreSQL client proves who it is ("hba-lite").
 *   PASSWORD  cleartext password (code 3): readable on the network, as
 *             there is no TLS, so keep it to the socket or localhost
 *   SCRAM     SCRAM-SHA-256 (not written yet: connections are refused)
 *   REJECT    refuse every connection */
typedef enum {
    PG_AUTH_PASSWORD = 0,
    PG_AUTH_SCRAM,
    PG_AUTH_REJECT
} PgAuthMethod;

typedef struct {
    uint16_t     port;         /* TCP port, and the N in .s.PGSQL.N      */
    PgAuthMethod auth_local;   /* connections on the Unix socket          */
    PgAuthMethod auth_host;    /* connections over TCP                     */
} PgConfig;

/* Read $MYDB_PG_PORT, $MYDB_PG_AUTH_LOCAL and $MYDB_PG_AUTH_HOST.  Unset
 * or invalid values give the defaults (an invalid one is reported on
 * stderr).  Until SCRAM is written both methods default to PASSWORD. */
void pg_config_load(PgConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_CONFIG_H */
