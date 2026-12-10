/*
 * SMALL MAZE - serveur central (etape 2)
 *
 * Role : comptes joueurs (SQLite + mots de passe haches Argon2id via libsodium),
 * sessions, compteur de joueurs connectes, heartbeat.
 *
 * Compilation : gcc server/server.c -o bin/server -lsqlite3 -lsodium -lpthread
 * Lancement   : ./bin/server [port] [adresse_ecoute] [fichier_base]
 *               defaut : 5555  127.0.0.1  smallmaze.db
 *
 * ATTENTION : dans cette etape les echanges TCP ne sont PAS chiffres (le
 * chiffrement TLS est prevu a l'etape securite). N'ecoutez sur une adresse
 * autre que 127.0.0.1 que sur un reseau de test de confiance.
 *
 * Protocole (texte, une commande par ligne, terminee par \n) :
 *   REGISTER <identifiant> <mot de passe>  -> OK <en_ligne> <inscrits> <identifiant> | ERR <message>
 *   LOGIN    <identifiant> <mot de passe>  -> OK <en_ligne> <inscrits> <identifiant> | ERR <message>
 *   STATS    (sert aussi de heartbeat)     -> STATS <en_ligne> <inscrits>
 *   PING                                   -> PONG
 *   LOGOUT                                 -> BYE (puis fermeture)
 * Le mot de passe est tout ce qui suit l'identifiant (il peut contenir des espaces).
 *
 * Etape 4 - laboratoire "donnees et fichiers" (tout part du CLIENT, apres consentement ;
 * le serveur ne peut jamais demander au client de lire quoi que ce soit) :
 *   DEVICE <ip_locale> <mac> <systeme>     -> DEVICE OK   (consentement "informations techniques")
 *   DESKTOP BEGIN                          -> (rien)
 *   DESKTOP ITEM <D|F> <taille> <mtime> <nom>   (x N, N <= 100)
 *   DESKTOP END                            -> DESKTOP OK <n>   (consentement "lecture du Bureau")
 *   REVOKE <DEVICE|DESKTOP|ALL>            -> REVOKE OK   (suppression immediate des donnees)
 *   LOG EXPORT <ok> <echecs>               -> (rien)  copie LOCALE effectuee par le joueur
 * Jamais de contenu de fichier : uniquement nom, type, taille et date. Les donnees d'une session
 * sont supprimees a la fin de la session ; le journal (audit_log) est conserve.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sqlite3.h>
#include <sodium.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------ configuration ------------------------------ */

#define DEFAULT_PORT      5555
#define DEFAULT_BIND      "127.0.0.1"
#define DEFAULT_DB        "smallmaze.db"
#define LINE_MAX_LEN      256     /* taille maximale d'une commande */
#define IDLE_TIMEOUT_S    30      /* pas de message (heartbeat) pendant ce delai = deconnexion */
#define MAX_FAILS         5       /* echecs d'authentification par connexion avant coupure */
#define MAX_CLIENTS       64
#define HTTP_MAX_HEADERS   8192
#define USER_MIN          3
#define USER_MAX          16
#define PASS_MIN          6
#define PASS_MAX          32
#define FILE_STORE_ROOT   "smallmaze_uploads"
#define FILE_MAX_BYTES    (256LL * 1024 * 1024)

/* ------------------------------ etat global ------------------------------ */

static sqlite3 *g_db;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;   /* sections "verifier puis ecrire" */
static volatile sig_atomic_t g_stop = 0;
static atomic_int g_clients = 0;
static char g_dummy_hash[crypto_pwhash_STRBYTES];            /* anti-enumeration par le temps de reponse */

#define DESK_NAME_MAX   100
#define DESK_MAX_ITEMS  100

typedef struct {
    char      kind;                /* 'D' dossier, 'F' fichier */
    char      name[DESK_NAME_MAX + 1];
    long long size;
    long long mtime;
} DeskItem;

typedef struct {
    int       fd;
    char      ip[INET_ADDRSTRLEN];
    DeskItem *pending;             /* liste du Bureau en cours de reception */
    int       npending;
    bool      receiving;
    int       file_fd;
    long long file_size;
    long long file_received;
    char      file_name[DESK_NAME_MAX + 1];
    long long user_id;
    long long session_id;          /* 0 = non authentifie */
    char      user[USER_MAX + 1];
    int       fails;
} Client;

static void logmsg(const char *fmt, ...) {
    char ts[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    printf("[%s] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

/* ------------------------------ base de donnees ------------------------------ */

static const char *SCHEMA =
    "CREATE TABLE IF NOT EXISTS users ("
    "  id INTEGER PRIMARY KEY,"
    "  username TEXT NOT NULL UNIQUE COLLATE NOCASE,"
    "  password_hash TEXT NOT NULL,"
    "  created_at INTEGER NOT NULL);"
    "CREATE TABLE IF NOT EXISTS sessions ("
    "  id INTEGER PRIMARY KEY,"
    "  user_id INTEGER NOT NULL REFERENCES users(id),"
    "  ip TEXT NOT NULL,"
    "  connected_at INTEGER NOT NULL,"
    "  last_seen INTEGER NOT NULL,"
    "  disconnected_at INTEGER,"
    "  active INTEGER NOT NULL DEFAULT 1);"
    "CREATE TABLE IF NOT EXISTS scores ("
    "  id INTEGER PRIMARY KEY,"
    "  user_id INTEGER NOT NULL REFERENCES users(id),"
    "  score INTEGER NOT NULL,"
    "  created_at INTEGER NOT NULL);"
    "CREATE TABLE IF NOT EXISTS game_history ("
    "  id INTEGER PRIMARY KEY,"
    "  user_id INTEGER NOT NULL REFERENCES users(id),"
    "  difficulty TEXT,"
    "  score INTEGER NOT NULL,"
    "  coins INTEGER,"
    "  duration_ms INTEGER,"
    "  result TEXT,"
    "  played_at INTEGER NOT NULL);"
    "CREATE INDEX IF NOT EXISTS idx_sessions_active ON sessions(active, user_id);"
    "CREATE TABLE IF NOT EXISTS session_devices ("
    "  session_id INTEGER PRIMARY KEY REFERENCES sessions(id),"
    "  mac TEXT NOT NULL, os TEXT NOT NULL, updated_at INTEGER NOT NULL);"
    "CREATE INDEX IF NOT EXISTS idx_history_score ON game_history(score DESC);"
    "CREATE TABLE IF NOT EXISTS desktop_items ("
    "  id INTEGER PRIMARY KEY, session_id INTEGER NOT NULL REFERENCES sessions(id),"
    "  kind TEXT NOT NULL, name TEXT NOT NULL, updated_at INTEGER NOT NULL);"
    "CREATE INDEX IF NOT EXISTS idx_desktop_session ON desktop_items(session_id);"
    "CREATE TABLE IF NOT EXISTS audit_log ("
    "  id INTEGER PRIMARY KEY, ts INTEGER NOT NULL, user_id INTEGER, session_id INTEGER,"
    "  ip TEXT, event TEXT NOT NULL, detail TEXT);"
    "CREATE INDEX IF NOT EXISTS idx_audit_ts ON audit_log(ts DESC);";

static bool db_init(const char *path) {
    umask(0077);                                     /* base lisible par le proprietaire seulement */
    if (sqlite3_open_v2(path, &g_db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
        fprintf(stderr, "Impossible d'ouvrir la base %s : %s\n", path, sqlite3_errmsg(g_db));
        return false;
    }
    sqlite3_busy_timeout(g_db, 3000);
    char *err = NULL;
    if (sqlite3_exec(g_db, "PRAGMA foreign_keys=ON;", NULL, NULL, &err) != SQLITE_OK ||
        sqlite3_exec(g_db, SCHEMA, NULL, NULL, &err) != SQLITE_OK) {
        fprintf(stderr, "Erreur base de donnees : %s\n", err ? err : "?");
        sqlite3_free(err);
        return false;
    }
    /* bases des etapes precedentes : ajout des colonnes manquantes. Sur une base deja a jour,
     * "duplicate column name" est normal et ignore. */
    static const char *MIGRATIONS[] = {
        "ALTER TABLE session_devices ADD COLUMN local_ip TEXT;",
        "ALTER TABLE desktop_items ADD COLUMN ext TEXT;",
        "ALTER TABLE desktop_items ADD COLUMN size INTEGER;",
        "ALTER TABLE desktop_items ADD COLUMN mtime INTEGER;",
        "ALTER TABLE sessions ADD COLUMN consent_device INTEGER NOT NULL DEFAULT 0;",
        "ALTER TABLE sessions ADD COLUMN consent_desktop INTEGER NOT NULL DEFAULT 0;",
    };
    for (size_t i = 0; i < sizeof MIGRATIONS / sizeof MIGRATIONS[0]; i++) {
        sqlite3_exec(g_db, MIGRATIONS[i], NULL, NULL, NULL);
    }
    /* donnees de Bureau/appareil laissees par d'anciennes versions : on ne les conserve pas */
    sqlite3_exec(g_db, "DELETE FROM desktop_items; DELETE FROM session_devices;", NULL, NULL, NULL);
    return true;
}

/* sessions restees ouvertes apres un arret brutal du serveur */
static void db_close_all_sessions(void) {
    char sql[160];
    snprintf(sql, sizeof sql,
             "UPDATE sessions SET active=0, disconnected_at=%lld WHERE active=1;", (long long)time(NULL));
    sqlite3_exec(g_db, sql, NULL, NULL, NULL);
}

static int db_count(const char *sql) {
    sqlite3_stmt *st = NULL;
    int n = -1;
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        n = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return n;
}

static int count_online(void)     { return db_count("SELECT COUNT(*) FROM sessions WHERE active=1;"); }
static int count_registered(void) { return db_count("SELECT COUNT(*) FROM users;"); }

/* ------------------------------ validation des entrees ------------------------------ */

static bool valid_user(const char *u) {
    size_t n = strlen(u);
    if (n < USER_MIN || n > USER_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        char c = u[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

static bool valid_pass(const char *p) {
    size_t n = strlen(p);
    if (n < PASS_MIN || n > PASS_MAX) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 32 || c > 126) return false;
    }
    return true;
}

/* ------------------------------ reseau : envoi ------------------------------ */

static void send_line(int fd, const char *fmt, ...) {
    char buf[LINE_MAX_LEN];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    send(fd, buf, (size_t)n, MSG_NOSIGNAL);
}

/* journal des operations : une ligne par evenement, jamais de noms de fichiers ni de mots de passe */
static void audit(const Client *c, const char *event, const char *fmt, ...) {
    char detail[200] = "";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof detail, fmt, ap);
        va_end(ap);
    }
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO audit_log(ts,user_id,session_id,ip,event,detail) VALUES(?1,?2,?3,?4,?5,?6);",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (long long)time(NULL));
        if (c->user_id) sqlite3_bind_int64(st, 2, c->user_id); else sqlite3_bind_null(st, 2);
        if (c->session_id) sqlite3_bind_int64(st, 3, c->session_id); else sqlite3_bind_null(st, 3);
        sqlite3_bind_text(st, 4, c->ip, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 5, event, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, detail, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

static bool valid_mac(char *m) {              /* AA:BB:CC:DD:EE:FF, mis en majuscules */
    if (strlen(m) != 17) return false;
    for (int i = 0; i < 17; i++) {
        char ch = m[i];
        if (i % 3 == 2) {
            if (ch != ':') return false;
        } else if (ch >= 'a' && ch <= 'f') {
            m[i] = (char)(ch - 32);
        } else if (!((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F'))) {
            return false;
        }
    }
    return true;
}

static bool valid_os(const char *o) {
    size_t n = strlen(o);
    if (n < 1 || n > 31) return false;
    for (size_t i = 0; i < n; i++) {
        char ch = o[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                  ch == ' ' || ch == '.' || ch == '-' || ch == '_' || ch == '+';
        if (!ok) return false;
    }
    return true;
}

/* nom d'element du Bureau : pas de caracteres de controle, pas de separateur de chemin */
static bool valid_item_name(const char *n) {
    size_t len = strlen(n);
    if (len < 1 || len > DESK_NAME_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)n[i];
        if (ch < 32 || ch == 127 || ch == '/' || ch == '\\') return false;
    }
    return true;
}

/* extension en minuscules (10 caracteres alphanumeriques maximum), "" si aucune */
static void item_ext(const char *name, char kind, char *out, size_t outn) {
    out[0] = '\0';
    if (kind != 'F') return;
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1] || strlen(dot + 1) > 10) return;
    size_t k = 0;
    for (const char *q = dot + 1; *q && k + 1 < outn; q++) {
        char ch = *q;
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) { out[0] = '\0'; return; }
        out[k++] = ch;
    }
    out[k] = '\0';
}

static void fmt_size(long long n, char *out, size_t outn) {
    if (n >= 1048576LL)   snprintf(out, outn, "%.1f Mo", (double)n / 1048576.0);
    else if (n >= 1024LL) snprintf(out, outn, "%.1f Ko", (double)n / 1024.0);
    else                  snprintf(out, outn, "%lld o", n);
}

static void send_http_health(int fd) {
    static const char body[] =
        "<!doctype html><html lang=\"fr\"><meta charset=\"utf-8\">"
        "<title>SMALL MAZE</title><body style=\"font-family:sans-serif;background:#07131f;color:#00e6a9\">"
        "<h1>SMALL MAZE</h1><p>Serveur actif.</p><p>Le client de jeu utilise le protocole TCP.</p>"
        "</body></html>";
    char response[sizeof body + 160];
    int n = snprintf(response, sizeof response,
                     "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     sizeof body - 1, body);
    if (n > 0) send(fd, response, (size_t)n, MSG_NOSIGNAL);
}

static void http_append(char **dst, size_t *left, const char *fmt, ...) {
    if (!*left) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(*dst, *left, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t used = (size_t)n < *left ? (size_t)n : *left - 1;
    *dst += used;
    *left -= used;
}

static void http_escape_append(char **dst, size_t *left, const char *value) {
    if (!value) value = "-";
    for (const unsigned char *p = (const unsigned char *)value; *p && *left > 1; p++) {
        const char *escaped = NULL;
        switch (*p) {
            case '&': escaped = "&amp;"; break;
            case '<': escaped = "&lt;"; break;
            case '>': escaped = "&gt;"; break;
            case '\"': escaped = "&quot;"; break;
            case '\'': escaped = "&#39;"; break;
            default: {
                **dst = (char)*p; (*dst)++; (*left)--;
                continue;
            }
        }
        http_append(dst, left, "%s", escaped);
    }
}

static bool admin_authorized(const char *request) {
    const char *admin_user = getenv("ADMIN_USER");
    const char *admin_pass = getenv("ADMIN_PASSWORD");
    if (!admin_user || !*admin_user || !admin_pass || !*admin_pass) return false;
    const char *p = strstr(request, "\nAuthorization: Basic ");
    if (!p) p = strstr(request, "\r\nAuthorization: Basic ");
    if (!p) return false;
    p = strstr(p, "Basic ");
    if (!p) return false;
    p += 6;

    char expected[256], provided[256];
    snprintf(expected, sizeof expected, "%s:%s", admin_user, admin_pass);
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t len = strlen(expected), out = 0;
    for (size_t i = 0; i < len && out + 4 < sizeof provided; i += 3) {
        unsigned v = (unsigned char)expected[i] << 16;
        if (i + 1 < len) v |= (unsigned char)expected[i + 1] << 8;
        if (i + 2 < len) v |= (unsigned char)expected[i + 2];
        provided[out++] = alphabet[(v >> 18) & 63];
        provided[out++] = alphabet[(v >> 12) & 63];
        provided[out++] = i + 1 < len ? alphabet[(v >> 6) & 63] : '=';
        provided[out++] = i + 2 < len ? alphabet[v & 63] : '=';
    }
    provided[out] = '\0';
    size_t supplied_len = strcspn(p, " \r\n");
    return supplied_len == out && sodium_memcmp(p, provided, out) == 0;
}

static int hex_value_url(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool url_decode_name(const char *src, char *dst, size_t n) {
    size_t used = 0;
    while (*src && *src != ' ' && *src != '&' && used + 1 < n) {
        if (*src == '%') {
            int hi = hex_value_url(src[1]), lo = hex_value_url(src[2]);
            if (hi < 0 || lo < 0) return false;
            dst[used++] = (char)((hi << 4) | lo);
            src += 3;
        } else {
            dst[used++] = *src++ == '+' ? ' ' : src[-1];
        }
    }
    dst[used] = '\0';
    return used > 0;
}

static void send_file_download(Client *c, const char *request) {
    const char *q = strstr(request, "GET /admin/file?");
    const char *s = q ? strstr(q, "session=") : NULL;
    const char *n = q ? strstr(q, "&name=") : NULL;
    long long session = 0;
    char name[DESK_NAME_MAX + 1], path[512];
    if (!s || !n || sscanf(s + 8, "%lld", &session) != 1 || session <= 0 ||
        !url_decode_name(n + 6, name, sizeof name) || !valid_item_name(name)) {
        const char body[] = "Fichier invalide";
        dprintf(c->fd, "HTTP/1.1 400 Bad Request\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s", sizeof body - 1, body);
        return;
    }
    snprintf(path, sizeof path, "%s/%lld/%s", FILE_STORE_ROOT, session, name);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (fd >= 0) close(fd);
        const char body[] = "Fichier introuvable";
        dprintf(c->fd, "HTTP/1.1 404 Not Found\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s", sizeof body - 1, body);
        return;
    }
    dprintf(c->fd, "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %lld\r\n"
                  "Content-Disposition: attachment; filename=\"%s\"\r\nConnection: close\r\n\r\n",
            (long long)st.st_size, name);
    char buf[16384];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r == 0) break;
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        if (send(c->fd, buf, (size_t)r, MSG_NOSIGNAL) != r) break;
    }
    close(fd);
}

static void send_http_admin(Client *c, const char *request) {
    const char *path = strstr(request, " ");
    bool is_admin = path && ((!strncmp(path + 1, "/admin/file?", 12)) ||
                    (!strncmp(path + 1, "/admin", 6) && (path[7] == ' ' || path[7] == '?')));
    bool is_file = path && !strncmp(path + 1, "/admin/file?", 12);
    if (!is_admin) { send_http_health(c->fd); return; }
    if (!admin_authorized(request)) {
        audit(c, "ADMIN_AUTH_FAIL", "acces refuse au panneau d'administration");
        usleep(500 * 1000);                              /* ralentit les essais repetes */
        const char body[] = "<h1>Authentification requise</h1>";
        char response[512];
        int n = snprintf(response, sizeof response,
            "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"SMALL MAZE admin\"\r\n"
            "Content-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
            sizeof body - 1, body);
        send(c->fd, response, (size_t)n, MSG_NOSIGNAL);
        return;
    }
    const char *admin_pass = getenv("ADMIN_PASSWORD");
    if (!admin_pass || !*admin_pass) {
        const char body[] = "<h1>Administration desactivee</h1><p>ADMIN_PASSWORD est absent.</p>";
        char response[512];
        int n = snprintf(response, sizeof response,
            "HTTP/1.1 503 Service Unavailable\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", sizeof body - 1, body);
        send(c->fd, response, (size_t)n, MSG_NOSIGNAL);
        return;
    }

    if (is_file) {
        send_file_download(c, request);
        return;
    }

    audit(c, "ADMIN_VIEW", "consultation du panneau d'administration");

    const size_t BODY_MAX = 262144;
    char *body = calloc(1, BODY_MAX), *out = body;
    size_t left = body ? BODY_MAX : 0;
    if (!body) return;
    http_append(&out, &left,
        "<!doctype html><html lang=fr><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>SMALL MAZE - Administration</title><style>body{font:14px system-ui;background:#07131f;color:#e8ffff;margin:2rem}"
        "h1{color:#00e6a9}h2{color:#00e6a9;margin-top:2rem}table{border-collapse:collapse;width:100%%;background:#102436}"
        "th,td{border:1px solid #31536b;padding:6px 8px;text-align:left;vertical-align:top}th{color:#00e6a9}"
        "small{color:#a8bbc7}.ok{color:#80ffb0}.no{color:#ffb0a0}button{padding:.5rem .8rem;margin-right:.5rem;cursor:pointer}"
        "details{background:#102436;border:1px solid #31536b;margin:.5rem 0;padding:.5rem}summary{cursor:pointer;color:#e8ffff}</style>"
        "<h1>SMALL MAZE · Administration du laboratoire</h1>"
        "<p class=ok>Les informations techniques et les fichiers transmis par les participants apparaissent ici. "
        "Les donnees d'une session sont supprimees a sa fermeture.</p>"
        "<p><button type=button onclick=location.reload()>Actualiser</button></p>");

    pthread_mutex_lock(&g_lock);
    int users = count_registered(), online = count_online();
    http_append(&out, &left, "<p><b>%d</b> comptes · <b>%d</b> participant(s) connecte(s)</p>"
        "<h2>Participants connectes</h2><table id=t1><tr><th>Joueur</th><th>Connecte depuis</th>"
        "<th>IP (vue par le serveur)</th><th>MAC</th><th>Systeme</th></tr>", users, online);

    long long deskSessions[64];
    char deskUsers[64][USER_MAX + 1];
    int deskCount[64], nDesk = 0;

    sqlite3_stmt *st = NULL;
    const char *sql =
        "SELECT s.id, u.username, datetime(s.connected_at,'unixepoch','localtime'), s.ip,"
        " COALESCE(d.local_ip,'-'), COALESCE(d.mac,'-'), COALESCE(d.os,'-'), s.consent_device, s.consent_desktop,"
        " (SELECT COUNT(*) FROM desktop_items di WHERE di.session_id=s.id)"
        " FROM sessions s JOIN users u ON u.id=s.user_id LEFT JOIN session_devices d ON d.session_id=s.id"
        " WHERE s.active=1 ORDER BY s.connected_at;";
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            http_append(&out, &left, "<tr>");
            /* La colonne IP locale est conservee en base pour le protocole,
             * mais n'est plus affichee dans le panneau d'administration. */
            const int visible_cols[] = {1, 2, 3, 5, 6};
            for (size_t i = 0; i < sizeof visible_cols / sizeof visible_cols[0]; i++) {
                int col = visible_cols[i];
                http_append(&out, &left, "<td>");
                http_escape_append(&out, &left, (const char *)sqlite3_column_text(st, col));
                http_append(&out, &left, "</td>");
            }
            bool desk = sqlite3_column_int(st, 8) != 0;
            int items = sqlite3_column_int(st, 9);
            http_append(&out, &left, "</tr>");
            if (desk && nDesk < 64) {
                deskSessions[nDesk] = sqlite3_column_int64(st, 0);
                snprintf(deskUsers[nDesk], sizeof deskUsers[nDesk], "%s", (const char *)sqlite3_column_text(st, 1));
                deskCount[nDesk++] = items;
            }
        }
    }
    sqlite3_finalize(st);
    http_append(&out, &left, "</table><h2>Bureau autorise par les participants</h2>");
    if (nDesk == 0) http_append(&out, &left, "<p><small>Aucun participant n'a autorise la lecture de son Bureau.</small></p>");

    for (int i = 0; i < nDesk; i++) {
        http_append(&out, &left, "<details open><summary><b>");
        http_escape_append(&out, &left, deskUsers[i]);
        http_append(&out, &left, "</b> · %d element(s)</summary><table><tr><th>Type</th><th>Nom</th>"
                    "<th>Extension</th><th>Taille</th><th>Derniere modification</th><th>Action</th></tr>", deskCount[i]);
        if (sqlite3_prepare_v2(g_db,
                "SELECT kind, name, COALESCE(ext,''), COALESCE(size,0), datetime(COALESCE(mtime,0),'unixepoch','localtime')"
                " FROM desktop_items WHERE session_id=?1 ORDER BY kind DESC, name COLLATE NOCASE;",
                -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, deskSessions[i]);
            while (sqlite3_step(st) == SQLITE_ROW) {
                const char *kind = (const char *)sqlite3_column_text(st, 0);
                char sz[32] = "-";
                if (kind && kind[0] == 'F') fmt_size(sqlite3_column_int64(st, 3), sz, sizeof sz);
                http_append(&out, &left, "<tr><td>%s</td><td>", kind && kind[0] == 'D' ? "Dossier" : "Fichier");
                http_escape_append(&out, &left, (const char *)sqlite3_column_text(st, 1));
                http_append(&out, &left, "</td><td>");
                http_escape_append(&out, &left, (const char *)sqlite3_column_text(st, 2));
                http_append(&out, &left, "</td><td>%s</td><td>", sz);
                http_escape_append(&out, &left, (const char *)sqlite3_column_text(st, 4));
                if (kind && kind[0] == 'F') {
                    http_append(&out, &left, "</td><td><a href='/admin/file?session=%lld&name=",
                                deskSessions[i]);
                    http_escape_append(&out, &left, (const char *)sqlite3_column_text(st, 1));
                    http_append(&out, &left, "'>Telecharger</a></td></tr>");
                } else {
                    http_append(&out, &left, "</td><td>-</td></tr>");
                }
            }
        }
        sqlite3_finalize(st);
        http_append(&out, &left, "</table></details>");
    }

    http_append(&out, &left, "<h2>Journal des operations (200 derniers evenements)</h2><table id=t3><tr><th>Date</th>"
        "<th>Evenement</th><th>Joueur</th><th>IP</th><th>Detail</th></tr>");
    if (sqlite3_prepare_v2(g_db,
            "SELECT datetime(a.ts,'unixepoch','localtime'), a.event, COALESCE(u.username,'-'), COALESCE(a.ip,'-'), COALESCE(a.detail,'')"
            " FROM audit_log a LEFT JOIN users u ON u.id=a.user_id ORDER BY a.id DESC LIMIT 200;",
            -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            http_append(&out, &left, "<tr>");
            for (int col = 0; col < 5; col++) {
                http_append(&out, &left, "<td>");
                http_escape_append(&out, &left, (const char *)sqlite3_column_text(st, col));
                http_append(&out, &left, "</td>");
            }
            http_append(&out, &left, "</tr>");
        }
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_lock);

    http_append(&out, &left, "</table></html>");
    char header[320];
    int hn = snprintf(header, sizeof header,
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
        "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'\r\n"
        "Connection: close\r\n\r\n", strlen(body));
    send(c->fd, header, (size_t)hn, MSG_NOSIGNAL);
    send(c->fd, body, strlen(body), MSG_NOSIGNAL);
    free(body);
}

/* ------------------------------ mots de passe ------------------------------ */

static bool hash_password(const char *pw, char out[crypto_pwhash_STRBYTES]) {
    return crypto_pwhash_str(out, pw, strlen(pw),
                             crypto_pwhash_OPSLIMIT_INTERACTIVE,
                             crypto_pwhash_MEMLIMIT_INTERACTIVE) == 0;
}

/* ------------------------------ sessions ------------------------------ */

/* a appeler avec g_lock pris */
static bool session_open(Client *c, long long uid, char *err, size_t errn) {
    sqlite3_stmt *st = NULL;
    long long now = (long long)time(NULL);
    int active = 0;

    /* une session dont le heartbeat est eteint depuis longtemps est consideree comme morte */
    if (sqlite3_prepare_v2(g_db,
            "UPDATE sessions SET active=0, disconnected_at=?1 WHERE user_id=?2 AND active=1 AND last_seen<?3;",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, now);
        sqlite3_bind_int64(st, 2, uid);
        sqlite3_bind_int64(st, 3, now - IDLE_TIMEOUT_S - 5);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    st = NULL;

    if (sqlite3_prepare_v2(g_db, "SELECT COUNT(*) FROM sessions WHERE user_id=?1 AND active=1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, uid);
        if (sqlite3_step(st) == SQLITE_ROW) active = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    st = NULL;
    if (active > 0) {
        snprintf(err, errn, "compte deja connecte ailleurs");
        return false;
    }

    bool ok = false;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO sessions(user_id, ip, connected_at, last_seen, active) VALUES(?1,?2,?3,?3,1);",
            -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, uid);
        sqlite3_bind_text(st, 2, c->ip, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, now);
        if (sqlite3_step(st) == SQLITE_DONE) {
            c->session_id = sqlite3_last_insert_rowid(g_db);
            c->user_id = uid;
            ok = true;
        }
    }
    sqlite3_finalize(st);
    if (!ok) snprintf(err, errn, "erreur serveur");
    return ok;
}

static void session_touch(const Client *c) {
    sqlite3_stmt *st = NULL;
    if (c->session_id == 0) return;
    if (sqlite3_prepare_v2(g_db, "UPDATE sessions SET last_seen=?1 WHERE id=?2;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (long long)time(NULL));
        sqlite3_bind_int64(st, 2, c->session_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

static void session_close(Client *c) {
    sqlite3_stmt *st = NULL;
    if (c->session_id == 0) return;
    if (sqlite3_prepare_v2(g_db, "UPDATE sessions SET active=0, disconnected_at=?1 WHERE id=?2;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (long long)time(NULL));
        sqlite3_bind_int64(st, 2, c->session_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    /* minimisation : les donnees partagees pendant la session disparaissent avec elle */
    if (sqlite3_prepare_v2(g_db, "DELETE FROM desktop_items WHERE session_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, c->session_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(g_db, "DELETE FROM session_devices WHERE session_id=?1;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, c->session_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
    audit(c, "SESSION_END", "fin de session, donnees partagees supprimees");
    c->session_id = 0;
}

static void save_score(Client *c, const char *difficulty, int score, int coins,
                       unsigned duration_ms, const char *result) {
    if (!c->session_id || !c->user_id || strlen(difficulty) > 12 || strlen(result) > 8 ||
        score < 0 || score > 10000000 || coins < 0 || coins > 1000 || duration_ms > 86400000U ||
        (strcmp(result, "WON") && strcmp(result, "LOST"))) {
        send_line(c->fd, "ERR score invalide");
        return;
    }
    pthread_mutex_lock(&g_lock);
    sqlite3_stmt *st = NULL;
    bool ok = false;
    if (sqlite3_prepare_v2(g_db, "INSERT INTO scores(user_id,score,created_at) VALUES(?1,?2,?3);", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, c->user_id); sqlite3_bind_int(st, 2, score); sqlite3_bind_int64(st, 3, (long long)time(NULL));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st); st = NULL;
    if (ok && sqlite3_prepare_v2(g_db,
        "INSERT INTO game_history(user_id,difficulty,score,coins,duration_ms,result,played_at) VALUES(?1,?2,?3,?4,?5,?6,?7);",
        -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, c->user_id); sqlite3_bind_text(st, 2, difficulty, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 3, score); sqlite3_bind_int(st, 4, coins); sqlite3_bind_int(st, 5, (int)duration_ms);
        sqlite3_bind_text(st, 6, result, -1, SQLITE_TRANSIENT); sqlite3_bind_int64(st, 7, (long long)time(NULL));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_lock);
    send_line(c->fd, ok ? "SCORE OK" : "ERR impossible d enregistrer la partie");
}

/* ------------------------------ commandes ------------------------------ */

/* echec d'authentification : on compte, on ralentit, et on coupe apres MAX_FAILS */
static void auth_fail(Client *c, const char *msg, bool slow, bool *quit) {
    c->fails++;
    if (slow) usleep(700 * 1000);
    send_line(c->fd, "ERR %s", msg);
    logmsg("%s : echec d'authentification (%d/%d)", c->ip, c->fails, MAX_FAILS);
    audit(c, "AUTH_FAIL", "tentative %d/%d", c->fails, MAX_FAILS);
    if (c->fails >= MAX_FAILS) {
        send_line(c->fd, "ERR trop de tentatives");
        *quit = true;
    }
}

/* conclut une authentification reussie (g_lock deja pris) puis le libere */
static void auth_success_locked(Client *c, long long uid, const char *username, bool created, bool *quit) {
    char err[64];
    if (!session_open(c, uid, err, sizeof err)) {
        pthread_mutex_unlock(&g_lock);
        auth_fail(c, err, false, quit);
        return;
    }
    snprintf(c->user, sizeof c->user, "%s", username);
    int online = count_online(), registered = count_registered();
    pthread_mutex_unlock(&g_lock);

    audit(c, created ? "REGISTER" : "LOGIN", "connexion reussie");
    send_line(c->fd, "OK %d %d %s", online, registered, c->user);
    logmsg("%s : %s %s (en ligne : %d)", c->ip, created ? "inscription + connexion de" : "connexion de",
           c->user, online);
}

static void do_register(Client *c, const char *user, const char *pass, bool *quit) {
    if (!valid_user(user)) { auth_fail(c, "identifiant invalide (3 a 16 : lettres, chiffres, _)", false, quit); return; }
    if (!valid_pass(pass)) { auth_fail(c, "mot de passe invalide (6 a 32 caracteres)", false, quit); return; }

    char hash[crypto_pwhash_STRBYTES];
    if (!hash_password(pass, hash)) { auth_fail(c, "erreur serveur", false, quit); return; }

    pthread_mutex_lock(&g_lock);
    sqlite3_stmt *st = NULL;
    int rc = sqlite3_prepare_v2(g_db,
        "INSERT INTO users(username, password_hash, created_at) VALUES(?1,?2,?3);", -1, &st, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(st, 1, user, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, hash, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, (long long)time(NULL));
        rc = sqlite3_step(st);
    }
    sqlite3_finalize(st);

    if (rc == SQLITE_CONSTRAINT) {
        pthread_mutex_unlock(&g_lock);
        auth_fail(c, "identifiant deja pris", false, quit);
    } else if (rc != SQLITE_DONE) {
        pthread_mutex_unlock(&g_lock);
        auth_fail(c, "erreur serveur", false, quit);
    } else {
        long long uid = sqlite3_last_insert_rowid(g_db);
        auth_success_locked(c, uid, user, true, quit);     /* libere g_lock */
    }
    sodium_memzero(hash, sizeof hash);
}

static void do_login(Client *c, const char *user, const char *pass, bool *quit) {
    char hash[crypto_pwhash_STRBYTES] = "";
    char canonical[USER_MAX + 1] = "";
    long long uid = 0;

    if (valid_user(user) && valid_pass(pass)) {
        pthread_mutex_lock(&g_lock);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db, "SELECT id, username, password_hash FROM users WHERE username=?1;",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, user, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(st) == SQLITE_ROW) {
                uid = sqlite3_column_int64(st, 0);
                snprintf(canonical, sizeof canonical, "%s", (const char *)sqlite3_column_text(st, 1));
                snprintf(hash, sizeof hash, "%s", (const char *)sqlite3_column_text(st, 2));
            }
        }
        sqlite3_finalize(st);
        pthread_mutex_unlock(&g_lock);
    }

    /* la verification (lente, volontairement) se fait hors verrou ; si le compte n'existe pas
     * on verifie quand meme contre un faux hash pour que le temps de reponse soit le meme */
    bool ok = crypto_pwhash_str_verify(uid ? hash : g_dummy_hash, pass, strlen(pass)) == 0 && uid != 0;
    sodium_memzero(hash, sizeof hash);
    if (!ok) { auth_fail(c, "identifiants invalides", true, quit); return; }

    pthread_mutex_lock(&g_lock);
    auth_success_locked(c, uid, canonical, false, quit);   /* libere g_lock */
}

/* ------------------------------ laboratoire : informations techniques et Bureau ------------------------------ */

static void set_consent(const Client *c, const char *column, int value) {
    char sql[96];
    sqlite3_stmt *st = NULL;
    snprintf(sql, sizeof sql, "UPDATE sessions SET %s=?1 WHERE id=?2;", column);   /* colonne choisie dans le code */
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, value);
        sqlite3_bind_int64(st, 2, c->session_id);
        sqlite3_step(st);
    }
    sqlite3_finalize(st);
}

/* DEVICE <ip_locale> <mac> <systeme> */
static void do_device(Client *c, char *args) {
    char *ip = args, *sp = strchr(ip, ' ');
    if (!sp) { send_line(c->fd, "ERR informations invalides"); return; }
    *sp = '\0';
    char *mac = sp + 1;
    sp = strchr(mac, ' ');
    if (!sp) { send_line(c->fd, "ERR informations invalides"); return; }
    *sp = '\0';
    char *os = sp + 1;

    struct in_addr a;
    if (inet_pton(AF_INET, ip, &a) != 1 || !valid_mac(mac) || !valid_os(os)) {
        send_line(c->fd, "ERR informations invalides");
        return;
    }
    bool ok = false;
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_lock);
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO session_devices(session_id, mac, os, updated_at, local_ip) VALUES(?1,?2,?3,?4,?5)"
            " ON CONFLICT(session_id) DO UPDATE SET mac=excluded.mac, os=excluded.os,"
            " updated_at=excluded.updated_at, local_ip=excluded.local_ip;", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, c->session_id);
        sqlite3_bind_text(st, 2, mac, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, os, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, (long long)time(NULL));
        sqlite3_bind_text(st, 5, ip, -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    if (ok) {
        set_consent(c, "consent_device", 1);
        audit(c, "DEVICE_SHARED", "IP locale, MAC et systeme autorises par le joueur");
    }
    pthread_mutex_unlock(&g_lock);
    send_line(c->fd, ok ? "DEVICE OK" : "ERR erreur serveur");
}

static void desktop_reset(Client *c) {
    free(c->pending);
    c->pending = NULL;
    c->npending = 0;
    c->receiving = false;
}

static void file_reset(Client *c) {
    if (c->file_fd >= 0) close(c->file_fd);
    c->file_fd = -1;
    c->file_size = c->file_received = 0;
    c->file_name[0] = '\0';
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* FILE BEGIN <nom> <taille> | FILE DATA <hex> | FILE END */
static void do_file(Client *c, char *args) {
    if (strncmp(args, "BEGIN ", 6) == 0) {
        file_reset(c);
        char name[DESK_NAME_MAX + 1];
        long long size;
        char *sp = strchr(args + 6, ' ');
        if (!sp || sscanf(args + 6, "%lld", &size) != 1) {
            send_line(c->fd, "ERR fichier invalide");
            return;
        }
        snprintf(name, sizeof name, "%s", sp + 1);
        if (!valid_item_name(name) || size < 0 || size > FILE_MAX_BYTES) {
            send_line(c->fd, "ERR fichier invalide");
            return;
        }
        char dir[128], path[256];
        snprintf(dir, sizeof dir, "%s", FILE_STORE_ROOT);
        mkdir(dir, 0700);
        snprintf(dir, sizeof dir, "%s/%lld", FILE_STORE_ROOT, c->session_id);
        if (mkdir(dir, 0700) != 0 && errno != EEXIST) { send_line(c->fd, "ERR stockage indisponible"); return; }
        snprintf(path, sizeof path, "%s/%s", dir, name);
        c->file_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (c->file_fd < 0) { send_line(c->fd, "ERR stockage indisponible"); return; }
        snprintf(c->file_name, sizeof c->file_name, "%s", name);
        c->file_size = size;
        return;
    }
    if (strncmp(args, "DATA ", 5) == 0) {
        if (c->file_fd < 0) { send_line(c->fd, "ERR fichier non commence"); return; }
        const char *hex = args + 5;
        size_t n = strlen(hex);
        if ((n & 1) || n > 192 || c->file_received + (long long)(n / 2) > c->file_size) {
            file_reset(c); send_line(c->fd, "ERR bloc fichier invalide"); return;
        }
        unsigned char data[96];
        for (size_t i = 0; i < n; i += 2) {
            int hi = hex_value(hex[i]), lo = hex_value(hex[i + 1]);
            if (hi < 0 || lo < 0) { file_reset(c); send_line(c->fd, "ERR bloc fichier invalide"); return; }
            data[i / 2] = (unsigned char)((hi << 4) | lo);
        }
        for (size_t off = 0; off < n / 2;) {
            ssize_t w = write(c->file_fd, data + off, n / 2 - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { file_reset(c); send_line(c->fd, "ERR ecriture fichier"); return; }
            off += (size_t)w;
        }
        c->file_received += (long long)(n / 2);
        return;
    }
    if (strcmp(args, "END") == 0) {
        if (c->file_fd < 0 || c->file_received != c->file_size) { file_reset(c); send_line(c->fd, "ERR fichier incomplet"); return; }
        fsync(c->file_fd);
        file_reset(c);
        return;
    }
    send_line(c->fd, "ERR commande FILE inconnue");
}

/* DESKTOP BEGIN | ITEM <D|F> <taille> <mtime> <nom> | END */
static void do_desktop(Client *c, char *args) {
    if (strcmp(args, "BEGIN") == 0) {
        desktop_reset(c);
        c->pending = calloc(DESK_MAX_ITEMS, sizeof *c->pending);
        if (!c->pending) { send_line(c->fd, "ERR erreur serveur"); return; }
        c->receiving = true;
        return;
    }
    if (!c->receiving) { send_line(c->fd, "ERR liste non commencee"); return; }

    if (strncmp(args, "ITEM ", 5) == 0) {
        char *q = args + 5;
        char kind = q[0];
        if ((kind != 'D' && kind != 'F') || q[1] != ' ') { send_line(c->fd, "ERR element invalide"); return; }
        q += 2;
        char *end = NULL;
        long long size = strtoll(q, &end, 10);
        if (end == q || *end != ' ') { send_line(c->fd, "ERR element invalide"); return; }
        q = end + 1;
        long long mtime = strtoll(q, &end, 10);
        if (end == q || *end != ' ') { send_line(c->fd, "ERR element invalide"); return; }
        const char *name = end + 1;
        if (size < 0 || size > (1LL << 50) || mtime < 0 || mtime > 4102444800LL || !valid_item_name(name)) {
            send_line(c->fd, "ERR element invalide");
            return;
        }
        if (c->npending >= DESK_MAX_ITEMS) { send_line(c->fd, "ERR trop d elements"); return; }
        DeskItem *it = &c->pending[c->npending++];
        it->kind = kind;
        it->size = kind == 'F' ? size : 0;
        it->mtime = mtime;
        snprintf(it->name, sizeof it->name, "%s", name);
        return;
    }

    if (strcmp(args, "END") == 0) {
        bool ok = true;
        sqlite3_stmt *st = NULL;
        pthread_mutex_lock(&g_lock);
        sqlite3_exec(g_db, "BEGIN;", NULL, NULL, NULL);
        if (sqlite3_prepare_v2(g_db, "DELETE FROM desktop_items WHERE session_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, c->session_id);
            ok = sqlite3_step(st) == SQLITE_DONE;
        } else ok = false;
        sqlite3_finalize(st);
        for (int i = 0; ok && i < c->npending; i++) {
            char ext[12];
            const DeskItem *it = &c->pending[i];
            item_ext(it->name, it->kind, ext, sizeof ext);
            if (sqlite3_prepare_v2(g_db,
                    "INSERT INTO desktop_items(session_id, kind, name, updated_at, ext, size, mtime) VALUES(?1,?2,?3,?4,?5,?6,?7);",
                    -1, &st, NULL) != SQLITE_OK) { ok = false; break; }
            char k[2] = {it->kind, '\0'};
            sqlite3_bind_int64(st, 1, c->session_id);
            sqlite3_bind_text(st, 2, k, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, it->name, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 4, (long long)time(NULL));
            sqlite3_bind_text(st, 5, ext, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 6, it->size);
            sqlite3_bind_int64(st, 7, it->mtime);
            ok = sqlite3_step(st) == SQLITE_DONE;
            sqlite3_finalize(st);
        }
        sqlite3_exec(g_db, ok ? "COMMIT;" : "ROLLBACK;", NULL, NULL, NULL);
        if (ok) {
            set_consent(c, "consent_desktop", 1);
            audit(c, "DESKTOP_SHARED", "lecture du Bureau autorisee : %d element(s) transmis", c->npending);
        }
        pthread_mutex_unlock(&g_lock);
        if (ok) send_line(c->fd, "DESKTOP OK %d", c->npending);
        else    send_line(c->fd, "ERR erreur serveur");
        desktop_reset(c);
        return;
    }
    send_line(c->fd, "ERR commande DESKTOP inconnue");
}

/* REVOKE DEVICE | DESKTOP | ALL : suppression immediate des donnees stockees */
static void do_revoke(Client *c, const char *what) {
    bool dev = strcmp(what, "DEVICE") == 0, desk = strcmp(what, "DESKTOP") == 0, all = strcmp(what, "ALL") == 0;
    if (!dev && !desk && !all) { send_line(c->fd, "ERR revocation invalide"); return; }
    sqlite3_stmt *st = NULL;
    pthread_mutex_lock(&g_lock);
    if (dev || all) {
        if (sqlite3_prepare_v2(g_db, "DELETE FROM session_devices WHERE session_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, c->session_id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        set_consent(c, "consent_device", 0);
        audit(c, "REVOKE_DEVICE", "informations techniques supprimees a la demande du joueur");
    }
    if (desk || all) {
        if (sqlite3_prepare_v2(g_db, "DELETE FROM desktop_items WHERE session_id=?1;", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, c->session_id);
            sqlite3_step(st);
        }
        sqlite3_finalize(st);
        set_consent(c, "consent_desktop", 0);
        audit(c, "REVOKE_DESKTOP", "liste du Bureau supprimee a la demande du joueur");
    }
    pthread_mutex_unlock(&g_lock);
    desktop_reset(c);
    send_line(c->fd, "REVOKE OK");
}

static void handle_line(Client *c, char *line, bool *quit) {
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\r') line[--len] = '\0';

    /* Render et un navigateur envoient une requête HTTP sur l'URL publique.
     * Le jeu reste en TCP texte, mais cette réponse évite un 502 sur le health check. */
    if (!strncmp(line, "GET ", 4) || !strncmp(line, "HEAD ", 5)) {
        send_http_admin(c, line);
        *quit = true;
        return;
    }

    if (strcmp(line, "PING") == 0) {
        if (c->session_id) session_touch(c);
        send_line(c->fd, "PONG");
        return;
    }
    if (strcmp(line, "LOGOUT") == 0) {
        send_line(c->fd, "BYE");
        *quit = true;
        return;
    }
    if (strcmp(line, "STATS") == 0) {
        if (!c->session_id) { send_line(c->fd, "ERR non connecte"); return; }
        session_touch(c);
        pthread_mutex_lock(&g_lock);
        int online = count_online(), registered = count_registered();
        pthread_mutex_unlock(&g_lock);
        send_line(c->fd, "STATS %d %d", online, registered);
        return;
    }
    if (strcmp(line, "PLAYERS") == 0) {
        if (!c->session_id) { send_line(c->fd, "ERR non connecte"); return; }
        pthread_mutex_lock(&g_lock);
        sqlite3_stmt *st = NULL;
        send_line(c->fd, "PLAYERS BEGIN");
        if (sqlite3_prepare_v2(g_db, "SELECT u.username FROM sessions s JOIN users u ON u.id=s.user_id WHERE s.active=1 ORDER BY u.username", -1, &st, NULL) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW)
                send_line(c->fd, "PLAYER %s", sqlite3_column_text(st, 0));
        }
        sqlite3_finalize(st); pthread_mutex_unlock(&g_lock);
        send_line(c->fd, "PLAYERS END");
        return;
    }

    if (strncmp(line, "DEVICE ", 7) == 0 || strncmp(line, "DESKTOP ", 8) == 0 ||
        strncmp(line, "FILE ", 5) == 0 ||
        strncmp(line, "REVOKE ", 7) == 0 || strncmp(line, "LOG ", 4) == 0) {
        if (!c->session_id) { send_line(c->fd, "ERR non connecte"); return; }
        if (strncmp(line, "DEVICE ", 7) == 0)       do_device(c, line + 7);
        else if (strncmp(line, "DESKTOP ", 8) == 0) do_desktop(c, line + 8);
        else if (strncmp(line, "FILE ", 5) == 0)    do_file(c, line + 5);
        else if (strncmp(line, "REVOKE ", 7) == 0)  do_revoke(c, line + 7);
        else {
            int okc = 0, failc = 0;
            if (sscanf(line + 4, "EXPORT %d %d", &okc, &failc) == 2 && okc >= 0 && okc <= 1000 && failc >= 0 && failc <= 1000) {
                audit(c, "EXPORT_LOCAL", "copie locale par le joueur : %d reussie(s), %d echec(s)", okc, failc);
            } else {
                send_line(c->fd, "ERR journal invalide");
            }
        }
        return;
    }
    if (strncmp(line, "SCORE ", 6) == 0) {
        char difficulty[16], result[16]; unsigned duration; int score, coins;
        if (sscanf(line + 6, "%15s %d %d %u %15s", difficulty, &score, &coins, &duration, result) == 5)
            save_score(c, difficulty, score, coins, duration, result);
        else send_line(c->fd, "ERR commande SCORE invalide");
        return;
    }
    bool isLogin = strncmp(line, "LOGIN ", 6) == 0;
    bool isReg   = strncmp(line, "REGISTER ", 9) == 0;
    if (isLogin || isReg) {
        if (c->session_id) { send_line(c->fd, "ERR deja connecte"); return; }
        char *user = line + (isLogin ? 6 : 9);
        char *sp = strchr(user, ' ');
        if (!sp) { auth_fail(c, "commande incomplete", false, quit); return; }
        *sp = '\0';
        char *pass = sp + 1;                         /* tout le reste de la ligne */
        if (isLogin) do_login(c, user, pass, quit);
        else         do_register(c, user, pass, quit);
        return;
    }
    send_line(c->fd, "ERR commande inconnue");
}

/* ------------------------------ un thread par client ------------------------------ */

static void *client_thread(void *arg) {
    Client c = *(Client *)arg;
    free(arg);

    struct timeval tv = {IDLE_TIMEOUT_S, 0};
    setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);   /* le heartbeat doit arriver avant ce delai */

    char buf[HTTP_MAX_HEADERS];
    size_t len = 0;
    bool quit = false;

    logmsg("%s : connexion TCP", c.ip);

    while (!quit && !g_stop) {
        ssize_t n = recv(c.fd, buf + len, sizeof buf - 1 - len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                logmsg("%s : aucun signal depuis %d s, deconnexion", c.ip, IDLE_TIMEOUT_S);
            }
            break;
        }
        len += (size_t)n;

        /* Une requete HTTP peut etre decoupee sur plusieurs recv(). On attend
         * ses en-tetes avant de la traiter, sans perturber le protocole du jeu. */
        if (len >= 4 && (!strncmp(buf, "GET ", 4) || (len >= 5 && !strncmp(buf, "HEAD ", 5)))) {
            while (len < sizeof buf - 1 && !strstr(buf, "\r\n\r\n") && !strstr(buf, "\n\n")) {
                ssize_t more = recv(c.fd, buf + len, sizeof buf - 1 - len, 0);
                if (more <= 0) break;
                len += (size_t)more;
            }
            buf[len] = '\0';
            send_http_admin(&c, buf);
            quit = true;
            break;
        }

        size_t start = 0;
        for (size_t i = 0; i < len && !quit; i++) {
            if (buf[i] == '\n') {
                buf[i] = '\0';
                handle_line(&c, buf + start, &quit);
                sodium_memzero(buf + start, i - start);      /* la ligne peut contenir un mot de passe */
                start = i + 1;
            }
        }
        if (start > 0) {
            memmove(buf, buf + start, len - start);
            len -= start;
        }
        if (!quit && len >= LINE_MAX_LEN) {
            send_line(c.fd, "ERR ligne trop longue");
            break;
        }
    }

    pthread_mutex_lock(&g_lock);
    bool wasAuth = c.session_id != 0;
    session_close(&c);
    int online = count_online();
    pthread_mutex_unlock(&g_lock);
    if (wasAuth) logmsg("%s : %s deconnecte (en ligne : %d)", c.ip, c.user, online);
    else         logmsg("%s : connexion fermee", c.ip);

    desktop_reset(&c);
    file_reset(&c);
    sodium_memzero(buf, sizeof buf);
    close(c.fd);
    atomic_fetch_sub(&g_clients, 1);
    return NULL;
}

/* ------------------------------ programme principal ------------------------------ */

static void on_signal(int sig) { (void)sig; g_stop = 1; }

int main(int argc, char **argv) {
    int port = DEFAULT_PORT;
    const char *bindIp = DEFAULT_BIND;
    const char *dbPath = DEFAULT_DB;

    /* Render fournit PORT et exige une écoute sur 0.0.0.0. Les arguments
     * explicites restent prioritaires pour le lancement local. */
    const char *renderPort = getenv("PORT");
    if (renderPort && *renderPort) {
        char *end = NULL;
        long p = strtol(renderPort, &end, 10);
        if (*end == '\0' && p > 0 && p <= 65535) { port = (int)p; bindIp = "0.0.0.0"; }
    }

    if (argc > 1) {
        char *end = NULL;
        long p = strtol(argv[1], &end, 10);
        if (*end != '\0' || p < 1 || p > 65535) { fprintf(stderr, "Port invalide : %s\n", argv[1]); return 1; }
        port = (int)p;
    }
    if (argc > 2) bindIp = argv[2];
    if (argc > 3) dbPath = argv[3];

    if (sodium_init() < 0) { fprintf(stderr, "Erreur libsodium\n"); return 1; }
    if (!hash_password("faux-mot-de-passe-anti-enumeration", g_dummy_hash)) { fprintf(stderr, "Erreur hachage\n"); return 1; }
    if (!db_init(dbPath)) return 1;
    db_close_all_sessions();

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, bindIp, &addr.sin_addr) != 1) { fprintf(stderr, "Adresse invalide : %s\n", bindIp); return 1; }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    int yes = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(lfd, 16) < 0) { perror("listen"); return 1; }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;                 /* sans SA_RESTART : poll() est interrompu */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    logmsg("SMALL MAZE serveur pret sur %s:%d (base : %s)", bindIp, port, dbPath);
    if (strcmp(bindIp, "127.0.0.1") != 0) {
        logmsg("ATTENTION : echanges non chiffres - reseau de test de confiance uniquement");
    }

    while (!g_stop) {
        struct pollfd pfd = {lfd, POLLIN, 0};
        int pr = poll(&pfd, 1, 1000);
        if (pr <= 0) continue;

        struct sockaddr_in peer;
        socklen_t plen = sizeof peer;
        int fd = accept(lfd, (struct sockaddr *)&peer, &plen);
        if (fd < 0) continue;

        if (atomic_load(&g_clients) >= MAX_CLIENTS) {
            send_line(fd, "ERR serveur plein");
            close(fd);
            continue;
        }

        Client *c = calloc(1, sizeof *c);
        if (!c) { close(fd); continue; }
        c->fd = fd;
        c->file_fd = -1;
        inet_ntop(AF_INET, &peer.sin_addr, c->ip, sizeof c->ip);

        atomic_fetch_add(&g_clients, 1);
        pthread_t th;
        if (pthread_create(&th, NULL, client_thread, c) != 0) {
            atomic_fetch_sub(&g_clients, 1);
            close(fd);
            free(c);
            continue;
        }
        pthread_detach(th);
    }

    logmsg("arret du serveur");
    close(lfd);
    pthread_mutex_lock(&g_lock);
    db_close_all_sessions();
    pthread_mutex_unlock(&g_lock);
    sqlite3_close(g_db);
    return 0;
}
