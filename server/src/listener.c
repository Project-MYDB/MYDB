#include "listener.h"
#include "protocol.h"   /* proto_socket_path */

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>   /* chmod */
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

int listener_init(Listener *l)
{
    if (!l) return -1;
    l->fd = -1;
    l->socket_path[0] = '\0';

    char path[sizeof(l->socket_path)];
    if (proto_socket_path(path, sizeof(path)) != 0)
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
     * umask denies to non-owners. DB auth (challenge-response) still gates
     * access. Best-effort: a failed chmod leaves a same-user-only socket. */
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
