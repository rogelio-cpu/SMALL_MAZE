#ifndef SMALL_MAZE_FILE_EXPORT_H
#define SMALL_MAZE_FILE_EXPORT_H

/* Copie un fichier ordinaire entre deux répertoires locaux.
 * Retourne 0 en cas de succès, -1 sinon. Aucun accès réseau. */
int copy_one_file(const char *source_dir,
                  const char *destination_dir,
                  const char *filename);

#endif
