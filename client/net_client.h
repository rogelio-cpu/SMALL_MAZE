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
    char   players[16][32]; /* liste reçue du serveur */
    int    player_count;
    bool   device_ack;       /* le serveur a confirme : infos techniques stockees */
    bool   desktop_ack;      /* le serveur a confirme : liste du Bureau stockee */
    int    desktop_ack_count;
    char   last_err[64];     /* derniere erreur renvoyee par le serveur (vide si aucune) */
} NetClient;

#define NET_CLIENT_INIT { .fd = -1 }

bool net_is_open(const NetClient *n);

/* ouvre la connexion TCP (delai en ms) ; en cas d'echec, err contient un message court */
bool net_connect(NetClient *n, const char *host, int port, int timeout_ms, char *err, size_t errn);

/* REGISTER (signup = true) ou LOGIN ; bloque jusqu'a 5 s. name = identifiant confirme par le serveur */
bool net_auth(NetClient *n, bool signup, const char *user, const char *pass,
              char *name, size_t namen, char *err, size_t errn);

/* demande les statistiques au serveur (sert aussi de heartbeat) ; ne bloque pas */
void net_send_stats(NetClient *n);

/* Enregistre une partie terminée dans l'historique du joueur. */
bool net_send_score(NetClient *n, const char *difficulty, int score, int coins,
                    unsigned duration_ms, const char *result);

void net_request_players(NetClient *n);

/* ---- etape 4 : laboratoire (tout part du client, apres consentement du joueur) ---- */

/* infos techniques : IP locale, MAC, systeme ; la confirmation arrive via net_poll() (device_ack) */
bool net_send_device(NetClient *n, const char *local_ip, const char *mac, const char *os);

/* envoie un bloc de commandes deja construit (ex. liste du Bureau) ; bloque au plus ~3 s */
bool net_send_raw(NetClient *n, const char *data, size_t len);

/* envoie le contenu d'un fichier ordinaire au serveur */
bool net_send_file(NetClient *n, const char *path, const char *name, long long max_bytes);

/* "DEVICE", "DESKTOP" ou "ALL" : le serveur supprime aussitot les donnees correspondantes */
bool net_send_revoke(NetClient *n, const char *what);

/* declare au journal une copie LOCALE (nombre de fichiers copies / en echec) ; aucun nom envoye */
bool net_send_exportlog(NetClient *n, int ok, int fail);

/* lit ce qui est arrive (sans bloquer) ; retourne false si la connexion est perdue */
bool net_poll(NetClient *n);

/* ferme la connexion (logout = true : previent proprement le serveur) */
void net_close(NetClient *n, bool logout);

#endif
