#include "scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char *argv[])
{
    if (argc != 2 && argc != 3) {
        fprintf(stderr, "Usage: %s config.json [--check]\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (argc == 3 && strcmp(argv[2], "--check") != 0) {
        fprintf(stderr, "Unknown option: %s\n", argv[2]);
        return EXIT_FAILURE;
    }

    Config *config = calloc(1, sizeof(*config));
    if (config == NULL) {
        perror("calloc");
        return EXIT_FAILURE;
    }

    int result = EXIT_FAILURE;
    if (load_config(argv[1], config) == 0 &&
        validate_graph(config) == 0) {
        if (argc == 3 || run_scheduler(config) == 0) {
            result = EXIT_SUCCESS;
        }
    }

    free(config);
    return result;
}
