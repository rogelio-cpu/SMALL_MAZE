/*
 * SMALL MAZE - module reseau du client (etape 2)
 * Parle au serveur en TCP, protocole texte (voir server/server.c).
 */
#ifndef NET_CLIENT_H
#define NET_CLIENT_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    int    fd;              /* -1 = pas de connexion */
    char   buf[512];        /* octets recus, pas encore decoupes en lignes */
    size_t len;
    int    online;          /* joueurs connectes (derniere valeur recue du serveur) */
    int    registered;      /* comptes inscrits */
    char   mac[18];         /* adresse MAC locale, uniquement si consentie */
    char   os[64];          /* système déclaré par le client */
    char   ip[46];          /* adresse IP vue par le serveur */
    char   players[16][32]; /* liste reçue du serveur */
    int    player_count;
} NetClient;

#define NET_CLIENT_INIT {-1, {0}, 0, 0, 0, "", "", "", {{0}}, 0}

bool net_is_open(const NetClient *n);

/* ouvre la connexion TCP (delai en ms) ; en cas d'echec, err contient un message court */
bool net_connect(NetClient *n, const char *host, int port, int timeout_ms, char *err, size_t errn);

/* REGISTER (signup = true) ou LOGIN ; bloque jusqu'a 5 s. name = identifiant confirme par le serveur */
bool net_auth(NetClient *n, bool signup, const char *user, const char *pass,
              char *name, size_t namen, char *err, size_t errn);

/* demande les statistiques au serveur (sert aussi de heartbeat) ; ne bloque pas */
void net_send_stats(NetClient *n);

/* Envoie les informations locales uniquement après consentement utilisateur. */
bool net_send_device_info(NetClient *n, const char *mac, const char *os);

/* Enregistre une partie terminée dans l'historique du joueur. */
bool net_send_score(NetClient *n, const char *difficulty, int score, int coins,
                    unsigned duration_ms, const char *result);

void net_request_info(NetClient *n);
void net_request_players(NetClient *n);

/* lit ce qui est arrive (sans bloquer) ; retourne false si la connexion est perdue */
bool net_poll(NetClient *n);

/* ferme la connexion (logout = true : previent proprement le serveur) */
void net_close(NetClient *n, bool logout);

#endif
