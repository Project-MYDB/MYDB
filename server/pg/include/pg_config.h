#ifndef MYDB_PG_CONFIG_H
#define MYDB_PG_CONFIG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PG_DEFAULT_PORT  5432

typedef struct {
    uint16_t port;    /* TCP port, and the N in .s.PGSQL.N */
} PgConfig;

/* Read $MYDB_PG_PORT; unset or not a port number means PG_DEFAULT_PORT. */
void pg_config_load(PgConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif /* MYDB_PG_CONFIG_H */
