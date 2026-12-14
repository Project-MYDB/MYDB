#include "listener.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>   /* chmod */
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>   /* getenv */
#include <errno.h>

/* Is a server accepting on this Unix socket path right now? */
static int socket_in_use(const char *path)
{
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    int in_use = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    close(fd);
    return in_use;
}

int listener_socket_path(char *buf, size_t cap, uint16_t port)
{
    if (!buf || cap == 0) return -1;
    /* Directory, highest priority first:
     *   1. $MYDB_SOCKET_DIR — explicit.  Lets a deployment keep the socket
     *      in a world-traversable runtime dir while $MYDB_HOME stays
     *      private.  The system service sets /run/mydb.
     *   2. $MYDB_HOME — dev mode keeps the socket in its data home.
     *   3. /run/mydb. */
    const char *dir  = getenv("MYDB_SOCKET_DIR");
    const char *home = getenv("MYDB_HOME");
    if (!dir || dir[0] == '\0')
        dir = (home && home[0] != '\0') ? home : "/run/mydb";
    int n = snprintf(buf, cap, "%s/.s.PGSQL.%u", dir, port);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

int listener_init(Listener *l, uint16_t port)
{
    if (!l) return -1;
    l->fd = -1;
    l->socket_path[0] = '\0';

    char path[sizeof(l->socket_path)];
    if (listener_socket_path(path, sizeof(path), port) != 0)
        return -1;
    return listener_init_path(l, path);
}

int listener_init_path(Listener *l, const char *path)
{
    if (!l) return -1;
    l->fd = -1;
    l->socket_path[0] = '\0';

    /* sun_path is a fixed 108-byte field — reject paths that won't fit. */
    if (!path || path[0] == '\0' ||
        strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path))
        return -1;

    /* A live socket here belongs to another server (in a shared directory
     * it could be PostgreSQL's): leave it alone. */
    if (socket_in_use(path)) return -1;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    /* Drop any stale socket file left by a previous crash before binding. */
    unlink(path);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, LISTENER_BACKLOG) != 0) {
        close(fd);
        unlink(path);
        return -1;
    }

    /* Let clients running as a different user connect: the daemon runs as
     * 'mydb', clients run as the invoking user. Connecting to an AF_UNIX
     * socket needs write permission on the socket file, which the default
     * umask denies to non-owners. The login still gates access. Best-effort: a failed chmod leaves a same-user-only socket. */
    (void)chmod(path, 0666);

    snprintf(l->socket_path, sizeof(l->socket_path), "%s", path);
    l->fd = fd;
    return 0;
}

int listener_accept(Listener *l)
{
    if (!l || l->fd < 0) return -1;
    int cfd;
    do {
        cfd = accept(l->fd, NULL, NULL);
    } while (cfd < 0 && errno == EINTR);
    return cfd;
}

void listener_close(Listener *l)
{
    if (!l) return;
    if (l->fd >= 0) {
        close(l->fd);
        l->fd = -1;
    }
    if (l->socket_path[0] != '\0')
        unlink(l->socket_path);
}
