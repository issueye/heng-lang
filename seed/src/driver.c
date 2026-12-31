#include <stdio.h>

int hg_driver_main(int argc, char **argv) {
    (void)argc; (void)argv;
    fprintf(stderr, "usage: heng <check|build|run> <file.heng>\n");
    return 2;
}
