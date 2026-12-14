#include "session.h"

#include <string.h>
#include <unistd.h>

void session_mgr_init(SessionManager *m)
{
    if (!m) return;
    memset(m, 0, sizeof(*m));
    for (int i = 0; i < MAX_SESSIONS; i++) {
        m->slots[i].client_fd  = -1;
        m->slots[i].pg.conn_id = -1;
    }
}

Session *session_create(SessionManager *m, int client_fd,
                        const PgConfig *cfg, int is_local)
{
    if (!m) return NULL;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        Session *s = &m->slots[i];
        if (!s->active) {
            s->active    = true;
            s->client_fd = client_fd;
            pg_conn_init(&s->pg, cfg, is_local);
            m->count++;
            return s;
        }
    }
    return NULL;   /* session table full */
}

void session_destroy(SessionManager *m, Session *s)
{
    if (!m || !s || !s->active) return;
    if (s->client_fd >= 0) close(s->client_fd);
    pg_conn_release(&s->pg);
    s->active    = false;
    s->client_fd = -1;
    if (m->count > 0) m->count--;
}
