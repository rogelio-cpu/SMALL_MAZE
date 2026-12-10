/*
 * SMALL MAZE - informations systeme du poste client (etape 3)
 * Lecture LOCALE uniquement : rien n'est envoye ici. L'envoi se fait dans net_send_info(),
 * apres que le joueur a vu les valeurs et clique sur AUTORISER.
 */
#ifndef SYSTEM_INFO_H
#define SYSTEM_INFO_H

#include <stdbool.h>

typedef struct {
    char local_ip[16];      /* IPv4 locale utilisee pour joindre le serveur ("" si inconnue) */
    char mac[18];           /* MAC de l'interface correspondante, AA:BB:CC:DD:EE:FF */
    char os[32];            /* ex. "Linux 6.8.11-amd64" */
    char iface[32];         /* nom de l'interface (ex. eth0), pour affichage local */
} SystemInfo;

/* sock_fd : socket deja connectee au serveur (sert a trouver l'interface reellement utilisee).
 * Retourne true si IP et MAC ont ete trouvees. */
bool sysinfo_collect(SystemInfo *s, int sock_fd);

#endif
