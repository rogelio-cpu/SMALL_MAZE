/*
 * SMALL MAZE - explorateur du Bureau (etape 4, laboratoire)
 *
 * Tout est LOCAL et declenche par le joueur : ce module ne parle jamais au reseau.
 *  - desk_locate()  : trouve le dossier Bureau (sans le lister)
 *  - desk_scan()    : liste les elements du Bureau, SANS recursion (nom, type, taille, date),
 *                     uniquement apres consentement explicite ; ne suit pas les liens symboliques
 *  - desk_export_selected() : copie les fichiers coches vers un dossier choisi par le joueur
 */
#ifndef DESKTOP_EXPLORER_H
#define DESKTOP_EXPLORER_H

#include <stdbool.h>
#include <stddef.h>

#define DESK_MAX_ITEMS 100
#define DESK_NAME_MAX  100
#define DESK_EXPORT_MAX_BYTES (256LL * 1024 * 1024)   /* au-dela, on refuse (l'interface ne doit pas se figer) */

typedef struct {
    bool      is_dir;
    char      name[DESK_NAME_MAX + 1];
    long long size;          /* 0 pour un dossier */
    long long mtime;         /* secondes Unix */
    bool      selected;      /* coche pour l'export (fichiers seulement) */
} DeskEntry;

typedef struct {
    char      dir[512];      /* chemin reel du Bureau */
    DeskEntry items[DESK_MAX_ITEMS];
    int       count;
    int       skipped;       /* caches, liens symboliques, noms non sûrs... non listes */
    bool      truncated;     /* plus de DESK_MAX_ITEMS elements */
} DeskListing;

/* chemin du Bureau de l'utilisateur ; false si introuvable */
bool desk_locate(char *out, size_t outn);

/* remplit l->items depuis l->dir (deja renseigne) */
bool desk_scan(DeskListing *l);

/* texte du protocole : "DESKTOP BEGIN", une ligne ITEM par element, "DESKTOP END" ; retourne la longueur */
size_t desk_build_payload(const DeskListing *l, char *out, size_t outn);

int desk_selected_count(const DeskListing *l);

/* cree (au besoin) et valide le dossier de destination choisi par le joueur */
bool desk_prepare_destination(const char *input, char *out, size_t outn, char *err, size_t errn);

/* copie les fichiers coches ; retourne le nombre de reussites dans *ok et d'echecs dans *fail */
void desk_export_selected(const DeskListing *l, const char *dest, int *ok, int *fail);

#endif
