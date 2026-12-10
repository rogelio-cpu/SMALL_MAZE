#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "desktop_explorer.h"
#include "file_export.h"

#ifdef _WIN32
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool desk_locate(char *out, size_t outn) {
    const char *home = getenv("USERPROFILE");
    char path[512];
    if (!home) return false;
    snprintf(path, sizeof path, "%s\\Desktop", home);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return false;
    snprintf(out, outn, "%s", path);
    return true;
}

/* Le client Windows peut se connecter et jouer ; l'exploration du Bureau
 * reste desactivee tant que son implementation native n'est pas activee. */
bool desk_scan(DeskListing *l) { (void)l; return false; }
size_t desk_build_payload(const DeskListing *l, char *out, size_t outn) { (void)l; (void)out; (void)outn; return 0; }
int desk_selected_count(const DeskListing *l) { (void)l; return 0; }
bool desk_prepare_destination(const char *input, char *out, size_t outn, char *err, size_t errn) {
    (void)input; (void)out; (void)outn;
    snprintf(err, errn, "EXPORT WINDOWS NON DISPONIBLE");
    return false;
}
void desk_export_selected(const DeskListing *l, const char *dest, int *ok, int *fail) {
    (void)l; (void)dest; *ok = 0; *fail = 0;
}

#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *home_dir(void) {
    const char *h = getenv("HOME");
    if (h && *h) return h;
    struct passwd *pw = getpwuid(getuid());
    return pw ? pw->pw_dir : NULL;
}

/* dossier existant, appartenant a l'utilisateur courant ; on garde le chemin reel */
static bool dir_ok(const char *path, char *out, size_t outn) {
    char real[PATH_MAX];
    struct stat st;
    if (!realpath(path, real)) return false;
    if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) return false;
    snprintf(out, outn, "%s", real);
    return true;
}

bool desk_locate(char *out, size_t outn) {
    const char *home = home_dir();
    char cand[PATH_MAX];
    if (!home) return false;

    /* 1. configuration XDG (XDG_DESKTOP_DIR="$HOME/Bureau") */
    snprintf(cand, sizeof cand, "%s/.config/user-dirs.dirs", home);
    FILE *f = fopen(cand, "r");
    if (f) {
        char line[PATH_MAX];
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, "XDG_DESKTOP_DIR=", 16) != 0) continue;
            char *v = line + 16;
            v[strcspn(v, "\r\n")] = '\0';
            size_t l = strlen(v);
            if (l >= 2 && v[0] == '"' && v[l - 1] == '"') { v[l - 1] = '\0'; v++; }
            int w = strncmp(v, "$HOME", 5) == 0 ? snprintf(cand, sizeof cand, "%s%s", home, v + 5)
                                                : snprintf(cand, sizeof cand, "%s", v);
            if (w > 0 && (size_t)w < sizeof cand && dir_ok(cand, out, outn)) { fclose(f); return true; }
        }
        fclose(f);
    }
    /* 2. emplacements usuels */
    static const char *names[] = {"Desktop", "Bureau"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        snprintf(cand, sizeof cand, "%s/%s", home, names[i]);
        if (dir_ok(cand, out, outn)) return true;
    }
    return false;
}

/* un nom est "sur" s'il ne peut pas casser le protocole (pas de caracteres de controle) */
static bool safe_name(const char *n) {
    size_t len = strlen(n);
    if (len < 1 || len > DESK_NAME_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)n[i];
        if (c < 32 || c == 127 || c == '/' || c == '\\') return false;
    }
    return true;
}

static int cmp_entries(const void *a, const void *b) {
    const DeskEntry *x = a, *y = b;
    if (x->is_dir != y->is_dir) return x->is_dir ? -1 : 1;     /* dossiers d'abord */
    return strcasecmp(x->name, y->name);
}

bool desk_scan(DeskListing *l) {
    l->count = 0;
    l->skipped = 0;
    l->truncated = false;

    DIR *d = opendir(l->dir);
    if (!d) return false;
    int dfd = dirfd(d);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *name = e->d_name;
        if (name[0] == '.') continue;                              /* ., .., fichiers caches */
        if (!safe_name(name)) { l->skipped++; continue; }
        struct stat st;
        if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) { l->skipped++; continue; }
        bool isdir = S_ISDIR(st.st_mode), isreg = S_ISREG(st.st_mode);
        if (!isdir && !isreg) { l->skipped++; continue; }          /* liens, sockets, peripheriques */
        if (l->count >= DESK_MAX_ITEMS) { l->truncated = true; break; }
        DeskEntry *it = &l->items[l->count++];
        memset(it, 0, sizeof *it);
        it->is_dir = isdir;
        snprintf(it->name, sizeof it->name, "%.*s", DESK_NAME_MAX, name);
        it->size = isreg ? (long long)st.st_size : 0;
        it->mtime = (long long)st.st_mtime;
    }
    closedir(d);
    qsort(l->items, (size_t)l->count, sizeof l->items[0], cmp_entries);
    return true;
}

size_t desk_build_payload(const DeskListing *l, char *out, size_t outn) {
    size_t used = 0;
    int n = snprintf(out, outn, "DESKTOP BEGIN\n");
    if (n < 0 || (size_t)n >= outn) return 0;
    used = (size_t)n;
    for (int i = 0; i < l->count; i++) {
        const DeskEntry *it = &l->items[i];
        n = snprintf(out + used, outn - used, "DESKTOP ITEM %c %lld %lld %s\n",
                     it->is_dir ? 'D' : 'F', it->size, it->mtime, it->name);
        if (n < 0 || (size_t)n >= outn - used) return 0;
        used += (size_t)n;
    }
    n = snprintf(out + used, outn - used, "DESKTOP END\n");
    if (n < 0 || (size_t)n >= outn - used) return 0;
    return used + (size_t)n;
}

int desk_selected_count(const DeskListing *l) {
    int c = 0;
    for (int i = 0; i < l->count; i++) if (l->items[i].selected && !l->items[i].is_dir) c++;
    return c;
}

bool desk_prepare_destination(const char *input, char *out, size_t outn, char *err, size_t errn) {
    char path[PATH_MAX];
    const char *home = home_dir();

    if (!input || !*input) { snprintf(err, errn, "DESTINATION VIDE"); return false; }
    if (input[0] == '~' && (input[1] == '/' || input[1] == '\0') && home) snprintf(path, sizeof path, "%s%s", home, input + 1);
    else                                                                   snprintf(path, sizeof path, "%s", input);
    if (path[0] != '/') { snprintf(err, errn, "CHEMIN ABSOLU REQUIS"); return false; }
    if (strstr(path, "/../") || (strlen(path) >= 3 && !strcmp(path + strlen(path) - 3, "/.."))) {
        snprintf(err, errn, "CHEMIN INVALIDE");
        return false;
    }

    /* creation de chaque composant manquant, droits 0700 */
    char partial[PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof partial) { snprintf(err, errn, "CHEMIN TROP LONG"); return false; }
    for (size_t i = 1; i <= len; i++) {
        if (path[i] == '/' || path[i] == '\0') {
            memcpy(partial, path, i);
            partial[i] = '\0';
            if (mkdir(partial, 0700) != 0 && errno != EEXIST) {
                snprintf(err, errn, "CREATION IMPOSSIBLE");
                return false;
            }
        }
    }
    if (!dir_ok(path, out, outn)) { snprintf(err, errn, "DOSSIER NON VALIDE"); return false; }
    return true;
}

void desk_export_selected(const DeskListing *l, const char *dest, int *ok, int *fail) {
    *ok = 0;
    *fail = 0;
    for (int i = 0; i < l->count; i++) {
        const DeskEntry *it = &l->items[i];
        if (!it->selected || it->is_dir) continue;

        char full[PATH_MAX + DESK_NAME_MAX + 2];
        struct stat st;
        snprintf(full, sizeof full, "%s/%s", l->dir, it->name);
        if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > DESK_EXPORT_MAX_BYTES) {
            (*fail)++;
            continue;
        }
        /* copy_one_file : fichier ordinaire, pas de lien suivi, jamais d'ecrasement (O_EXCL) */
        if (copy_one_file(l->dir, dest, it->name) == 0) (*ok)++;
        else (*fail)++;
    }
}
#endif
