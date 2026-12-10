#include "file_export.h"

#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s SOURCE_DIR DESTINATION_DIR FICHIER\n", argv[0]);
        return 2;
    }
    return copy_one_file(argv[1], argv[2], argv[3]) == 0 ? 0 : 1;
}
