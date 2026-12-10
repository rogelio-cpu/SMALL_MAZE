#include "net_client.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <io.h>
#define close closesocket
#define read _read
#define MSG_NOSIGNAL 0
#define MSG_DONTWAIT 0
#define O_NOFOLLOW 0
#define O_CLOEXEC 0
#define poll WSAPoll
#ifndef POLLIN
#define POLLIN POLLRDNORM
#endif
#ifndef POLLOUT
#define POLLOUT POLLWRNORM
#endif
#else
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <stdio.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AUTH_TIMEOUT_MS 5000

static void wipe(void *p, size_t n) {
    volatile unsigned char *v = (volatile unsigned char *)p;
    while (n--) *v++ = 0;
}

static long long now_ms(void) {
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

bool net_is_open(const NetClient *n) { return n->fd >= 0; }

static void set_blocking(int fd, bool blocking) {
#ifdef _WIN32
    u_long mode = blocking ? 0 : 1;
    ioctlsocket((SOCKET)fd, FIONBIO, &mode);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return;
    fcntl(fd, F_SETFL, blocking ? (fl & ~O_NONBLOCK) : (fl | O_NONBLOCK));
#endif
}

bool net_connect(NetClient *n, const char *host, int port, int timeout_ms, char *err, size_t errn) {
#ifdef _WIN32
    static bool winsock_ready;
    if (!winsock_ready) {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            snprintf(err, errn, "ERREUR WINSOCK");
            return false;
        }
        winsock_ready = true;
    }
#endif
    char portStr[16];
    struct addrinfo hints, *res = NULL;
    snprintf(portStr, sizeof portStr, "%d", port);
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(host, portStr, &hints, &res) != 0 || !res) {
        snprintf(err, errn, "ADRESSE SERVEUR INTROUVABLE: %s", host);
        return false;
    }

#ifdef _WIN32
    SOCKET sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    int fd = (int)sock;
    if (sock == INVALID_SOCKET) fd = -1;
#else
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
#endif
    if (fd < 0) {
        freeaddrinfo(res);
        snprintf(err, errn, "ERREUR RESEAU");
        return false;
    }

    set_blocking(fd, false);
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);

    bool ok = (rc == 0);
#ifdef _WIN32
    if (rc == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
#else
    if (rc < 0 && errno == EINPROGRESS) {
#endif
        struct pollfd p = {fd, POLLOUT, 0};
        if (poll(&p, 1, timeout_ms) == 1) {
            int soerr = 0;
            socklen_t sl = sizeof soerr;
#ifdef _WIN32
            getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR, (char *)&soerr, &sl);
#else
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
#endif
            ok = (soerr == 0);
        }
    }
    if (!ok) {
        close(fd);
        snprintf(err, errn, "SERVEUR INJOIGNABLE (%s:%d)", host, port);
        return false;
    }

    set_blocking(fd, true);
    int one = 1;
#ifdef _WIN32
    setsockopt((SOCKET)fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
#else
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#endif
    n->fd = fd;
    n->len = 0;
    return true;
}

/* envoie tout le buffer (la socket est bloquante pendant l'authentification) */
static bool send_all(int fd, const char *data, size_t len) {
    while (len > 0) {
        ssize_t w = send(fd, data, len, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {     /* socket non bloquante */
            struct pollfd p = {fd, POLLOUT, 0};
            if (poll(&p, 1, 1500) <= 0) return false;
            continue;
        }
        if (w <= 0) return false;
        data += w;
        len -= (size_t)w;
    }
    return true;
}

/* extrait une ligne complete du buffer ; retourne true si une ligne a ete extraite */
static bool take_line(NetClient *n, char *out, size_t outn) {
    for (size_t i = 0; i < n->len; i++) {
        if (n->buf[i] == '\n') {
            size_t l = i < outn - 1 ? i : outn - 1;
            memcpy(out, n->buf, l);
            out[l] = '\0';
            if (l > 0 && out[l - 1] == '\r') out[l - 1] = '\0';
            memmove(n->buf, n->buf + i + 1, n->len - i - 1);
            n->len -= i + 1;
            return true;
        }
    }
    return false;
}

/* 1 = ligne lue, 0 = delai depasse, -1 = connexion fermee */
static int read_line(NetClient *n, char *out, size_t outn, int timeout_ms) {
    long long deadline = now_ms() + timeout_ms;
    for (;;) {
        if (take_line(n, out, outn)) return 1;
        if (n->len >= sizeof n->buf) n->len = 0;        /* ligne anormalement longue : on repart de zero */

        long long left = deadline - now_ms();
        if (left <= 0) return 0;
        struct pollfd p = {n->fd, POLLIN, 0};
        int pr = poll(&p, 1, (int)left);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) return 0;
        ssize_t r = recv(n->fd, n->buf + n->len, sizeof n->buf - n->len, 0);
        if (r <= 0) return -1;
        n->len += (size_t)r;
    }
}

bool net_auth(NetClient *n, bool signup, const char *user, const char *pass,
              char *name, size_t namen, char *err, size_t errn) {
    char cmd[128], line[256];
    int len = snprintf(cmd, sizeof cmd, "%s %s %s\n", signup ? "REGISTER" : "LOGIN", user, pass);
    if (len <= 0 || (size_t)len >= sizeof cmd) {
        wipe(cmd, sizeof cmd);
        snprintf(err, errn, "SAISIE TROP LONGUE");
        return false;
    }
    bool sent = send_all(n->fd, cmd, (size_t)len);
    wipe(cmd, sizeof cmd);                               /* le mot de passe ne reste pas en memoire */
    if (!sent) { snprintf(err, errn, "CONNEXION PERDUE"); return false; }

    int r = read_line(n, line, sizeof line, AUTH_TIMEOUT_MS);
    if (r == 0)  { snprintf(err, errn, "LE SERVEUR NE REPOND PAS"); return false; }
    if (r < 0)   { snprintf(err, errn, "CONNEXION FERMEE PAR LE SERVEUR"); return false; }

    int online = 0, registered = 0;
    char who[64] = "";
    if (sscanf(line, "OK %d %d %63s", &online, &registered, who) == 3) {
        n->online = online;
        n->registered = registered;
        snprintf(name, namen, "%s", who);
        set_blocking(n->fd, false);                      /* ensuite, lecture sans bloquer */
        return true;
    }
    if (strncmp(line, "ERR ", 4) == 0) snprintf(err, errn, "%s", line + 4);
    else                               snprintf(err, errn, "REPONSE INATTENDUE DU SERVEUR");
    return false;
}

void net_send_stats(NetClient *n) {
    if (n->fd < 0) return;
    send(n->fd, "STATS\n", 6, MSG_NOSIGNAL | MSG_DONTWAIT);
}

static bool send_command(NetClient *n, const char *command) {
    size_t len = strlen(command);
    return n->fd >= 0 && len < 256 && send(n->fd, command, len, MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)len;
}

void net_request_players(NetClient *n) { send_command(n, "PLAYERS\n"); }

bool net_send_score(NetClient *n, const char *difficulty, int score, int coins,
                    unsigned duration_ms, const char *result) {
    char line[160];
    if (!difficulty || !result || strlen(difficulty) > 12 || strlen(result) > 8) return false;
    int len = snprintf(line, sizeof line, "SCORE %s %d %d %u %s\n",
                       difficulty, score, coins, duration_ms, result);
    if (len <= 0 || (size_t)len >= sizeof line) return false;
    return send_command(n, line);
}

bool net_send_device(NetClient *n, const char *local_ip, const char *mac, const char *os) {
    char line[160];
    int len = snprintf(line, sizeof line, "DEVICE %s %s %s\n", local_ip, mac, os);
    if (len <= 0 || (size_t)len >= sizeof line) return false;
    return send_command(n, line);
}

bool net_send_raw(NetClient *n, const char *data, size_t len) {
    return n->fd >= 0 && len > 0 && send_all(n->fd, data, len);
}

bool net_send_file(NetClient *n, const char *path, const char *name, long long max_bytes) {
    if (n->fd < 0 || !path || !name || !*name || strchr(name, '/') || strchr(name, '\\')) return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > max_bytes) {
        close(fd);
        return false;
    }
    char line[256];
    int len = snprintf(line, sizeof line, "FILE BEGIN %lld %s\n", (long long)st.st_size, name);
    if (len <= 0 || (size_t)len >= sizeof line || !send_all(n->fd, line, (size_t)len)) {
        close(fd);
        return false;
    }
    unsigned char raw[96];
    static const char hex[] = "0123456789abcdef";
    for (;;) {
        ssize_t got = read(fd, raw, sizeof raw);
        if (got == 0) break;
        if (got < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        char encoded[256];
        encoded[0] = '\0';
        memcpy(encoded, "FILE DATA ", 10);
        for (ssize_t i = 0; i < got; i++) {
            encoded[10 + i * 2] = hex[raw[i] >> 4];
            encoded[11 + i * 2] = hex[raw[i] & 15];
        }
        encoded[10 + got * 2] = '\n';
        if (!send_all(n->fd, encoded, (size_t)(11 + got * 2))) {
            close(fd);
            return false;
        }
    }
    close(fd);
    return send_all(n->fd, "FILE END\n", 9);
}

bool net_send_revoke(NetClient *n, const char *what) {
    char line[48];
    int len = snprintf(line, sizeof line, "REVOKE %s\n", what);
    if (len <= 0 || (size_t)len >= sizeof line) return false;
    return send_command(n, line);
}

bool net_send_exportlog(NetClient *n, int ok, int fail) {
    char line[64];
    int len = snprintf(line, sizeof line, "LOG EXPORT %d %d\n", ok, fail);
    if (len <= 0 || (size_t)len >= sizeof line) return false;
    return send_command(n, line);
}

bool net_poll(NetClient *n) {
    if (n->fd < 0) return false;
    for (;;) {
        if (n->len >= sizeof n->buf) n->len = 0;
        ssize_t r = recv(n->fd, n->buf + n->len, sizeof n->buf - n->len, MSG_DONTWAIT);
        if (r > 0) { n->len += (size_t)r; continue; }
        if (r == 0) return false;                         /* le serveur a ferme */
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        return false;
    }
    char line[128];
    while (take_line(n, line, sizeof line)) {
        int o, g;
        if (sscanf(line, "STATS %d %d", &o, &g) == 2) {
            n->online = o;
            n->registered = g;
        }
        if (strncmp(line, "PLAYER ", 7) == 0 && n->player_count < 16) {
            snprintf(n->players[n->player_count++], sizeof n->players[0], "%.*s",
                     (int)sizeof n->players[0] - 1, line + 7);
        }
        if (!strcmp(line, "PLAYERS BEGIN")) n->player_count = 0;
        if (!strcmp(line, "DEVICE OK")) n->device_ack = true;
        if (sscanf(line, "DESKTOP OK %d", &o) == 1) { n->desktop_ack = true; n->desktop_ack_count = o; }
        if (strncmp(line, "ERR ", 4) == 0) snprintf(n->last_err, sizeof n->last_err, "%.*s", (int)sizeof n->last_err - 1, line + 4);
    }
    return true;
}

void net_close(NetClient *n, bool logout) {
    if (n->fd >= 0) {
        if (logout) send(n->fd, "LOGOUT\n", 7, MSG_NOSIGNAL | MSG_DONTWAIT);
        close(n->fd);
    }
    n->fd = -1;
    n->len = 0;
    n->device_ack = n->desktop_ack = false;
    n->desktop_ack_count = 0;
    n->last_err[0] = '\0';
}
