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
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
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
#define USER_MIN          3
#define USER_MAX          16
#define PASS_MIN          6
#define PASS_MAX          32

/* ------------------------------ etat global ------------------------------ */

static sqlite3 *g_db;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;   /* sections "verifier puis ecrire" */
static volatile sig_atomic_t g_stop = 0;
static atomic_int g_clients = 0;
static char g_dummy_hash[crypto_pwhash_STRBYTES];            /* anti-enumeration par le temps de reponse */

typedef struct {
    int       fd;
    char      ip[INET_ADDRSTRLEN];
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
    "CREATE INDEX IF NOT EXISTS idx_history_score ON game_history(score DESC);";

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
    c->session_id = 0;
}

static bool valid_mac(const char *mac) {
    if (strlen(mac) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2) { if (mac[i] != ':') return false; continue; }
        if (!((mac[i] >= '0' && mac[i] <= '9') ||
              (mac[i] >= 'a' && mac[i] <= 'f') ||
              (mac[i] >= 'A' && mac[i] <= 'F'))) return false;
    }
    return true;
}

static bool valid_os(const char *os) {
    size_t n = strlen(os);
    if (n == 0 || n >= 64) return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)os[i] < 32 || os[i] == ' ' || os[i] == '\t') return false;
    return true;
}

static void save_device(Client *c, const char *mac, const char *os) {
    if (!c->session_id || !valid_mac(mac) || !valid_os(os)) {
        send_line(c->fd, "ERR informations reseau invalides");
        return;
    }
    pthread_mutex_lock(&g_lock);
    sqlite3_stmt *st = NULL;
    bool ok = sqlite3_prepare_v2(g_db,
        "INSERT INTO session_devices(session_id,mac,os,updated_at) VALUES(?1,?2,?3,?4) "
        "ON CONFLICT(session_id) DO UPDATE SET mac=excluded.mac,os=excluded.os,updated_at=excluded.updated_at;",
        -1, &st, NULL) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_int64(st, 1, c->session_id);
        sqlite3_bind_text(st, 2, mac, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, os, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, (long long)time(NULL));
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    pthread_mutex_unlock(&g_lock);
    send_line(c->fd, ok ? "DEVICE OK" : "ERR impossible d enregistrer les informations");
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

static void handle_line(Client *c, char *line, bool *quit) {
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\r') line[--len] = '\0';

    /* Render et un navigateur envoient une requête HTTP sur l'URL publique.
     * Le jeu reste en TCP texte, mais cette réponse évite un 502 sur le health check. */
    if (!strncmp(line, "GET ", 4) || !strncmp(line, "HEAD ", 5)) {
        send_http_health(c->fd);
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
    if (strcmp(line, "INFO") == 0) {
        if (!c->session_id) { send_line(c->fd, "ERR non connecte"); return; }
        char mac[18] = "-", os[64] = "-";
        pthread_mutex_lock(&g_lock);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(g_db, "SELECT mac,os FROM session_devices WHERE session_id=?1", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, c->session_id);
            if (sqlite3_step(st) == SQLITE_ROW) {
                snprintf(mac, sizeof mac, "%s", (const char *)sqlite3_column_text(st, 0));
                snprintf(os, sizeof os, "%s", (const char *)sqlite3_column_text(st, 1));
            }
        }
        sqlite3_finalize(st); pthread_mutex_unlock(&g_lock);
        send_line(c->fd, "INFO %s %s %s", c->ip, mac, os);
        return;
    }
    if (strcmp(line, "PLAYERS") == 0) {
        if (!c->session_id) { send_line(c->fd, "ERR non connecte"); return; }
        pthread_mutex_lock(&g_lock);
        sqlite3_stmt *st = NULL;
        send_line(c->fd, "PLAYERS BEGIN");
        if (sqlite3_prepare_v2(g_db, "SELECT u.username,s.ip FROM sessions s JOIN users u ON u.id=s.user_id WHERE s.active=1 ORDER BY u.username", -1, &st, NULL) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW)
                send_line(c->fd, "PLAYER %s (%s)", sqlite3_column_text(st, 0), sqlite3_column_text(st, 1));
        }
        sqlite3_finalize(st); pthread_mutex_unlock(&g_lock);
        send_line(c->fd, "PLAYERS END");
        return;
    }

    if (strncmp(line, "DEVICE ", 7) == 0) {
        char mac[18], os[64];
        if (sscanf(line + 7, "%17s %63s", mac, os) == 2) save_device(c, mac, os);
        else send_line(c->fd, "ERR commande DEVICE invalide");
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

    char buf[LINE_MAX_LEN + 2];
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
