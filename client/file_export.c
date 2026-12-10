#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "file_export.h"

#ifdef _WIN32
#include <windows.h>
#include <stdio.h>
#include <string.h>

int copy_one_file(const char *source_dir, const char *destination_dir, const char *filename) {
    char src[MAX_PATH * 2], dst[MAX_PATH * 2];
    if (!filename || !*filename || strchr(filename, '\\') || strchr(filename, '/') ||
        !strcmp(filename, ".") || !strcmp(filename, "..")) return -1;
    snprintf(src, sizeof src, "%s\\%s", source_dir, filename);
    snprintf(dst, sizeof dst, "%s\\%s", destination_dir, filename);
    DWORD attrs = GetFileAttributesA(src);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return -1;
    if (!CopyFileA(src, dst, TRUE)) return -1;
    printf("[OK] Fichier exporté : %s\n", filename);
    return 0;
}

#else
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define COPY_BUFFER_SIZE 16384

static int valid_filename(const char *filename) {
    return filename && *filename &&
           !strchr(filename, '/') &&
           strcmp(filename, ".") != 0 &&
           strcmp(filename, "..") != 0;
}

int copy_one_file(const char *source_dir,
                  const char *destination_dir,
                  const char *filename) {
    int src_dir = -1, dst_dir = -1, src = -1, dst = -1;
    int destination_created = 0;
    int result = -1;
    char buffer[COPY_BUFFER_SIZE];
    struct stat st;

    if (!valid_filename(filename)) {
        fprintf(stderr, "Nom de fichier invalide.\n");
        return -1;
    }

    src_dir = open(source_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    dst_dir = open(destination_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (src_dir < 0 || dst_dir < 0) {
        perror("Ouverture du répertoire");
        goto cleanup;
    }

    src = openat(src_dir, filename, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (src < 0) {
        perror("Ouverture du fichier source");
        goto cleanup;
    }

    if (fstat(src, &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "Fichier ordinaire requis.\n");
        goto cleanup;
    }

    dst = openat(dst_dir, filename,
                 O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                 0600);
    if (dst < 0) {
        perror("Création du fichier destination");
        goto cleanup;
    }
    destination_created = 1;

    for (;;) {
        ssize_t n = read(src, buffer, sizeof buffer);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("Lecture");
            goto cleanup;
        }

        for (ssize_t offset = 0; offset < n;) {
            ssize_t written = write(dst, buffer + offset, (size_t)(n - offset));
            if (written < 0) {
                if (errno == EINTR) continue;
                perror("Écriture");
                goto cleanup;
            }
            if (written == 0) {
                fprintf(stderr, "Écriture interrompue.\n");
                goto cleanup;
            }
            offset += written;
        }
    }

    if (fsync(dst) != 0) {
        perror("Synchronisation");
        goto cleanup;
    }
    result = 0;

cleanup:
    if (src >= 0) close(src);
    if (dst >= 0) {
        close(dst);
        dst = -1;
    }
    if (result != 0 && destination_created && dst_dir >= 0)
        unlinkat(dst_dir, filename, 0);
    if (src_dir >= 0) close(src_dir);
    if (dst_dir >= 0) close(dst_dir);

    if (result == 0)
        printf("[OK] Fichier exporté : %s\n", filename);
    return result;
}
#endif
