#include <stdio.h>
#include <string.h>

int hg_driver_main(int argc, char **argv);

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--version") == 0) {
        printf("heng 0.1.0 (stage0 seed, SPEC v0.1)\n");
        return 0;
    }
    return hg_driver_main(argc, argv);
}
