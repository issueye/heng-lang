#include <stdio.h>
#include <string.h>

int hg_driver_main(int argc, char **argv);

#if defined(__SANITIZE_ADDRESS__)
/* The compiler arena-allocates and exits; exit-time leak reports are
   noise for a short-lived compiler process. ASan/UBSan still abort on
   invalid accesses. Unit tests and generated programs keep leak
   detection (they do not link main.o). */
const char *__asan_default_options(void) { return "detect_leaks=0"; }
#endif

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--version") == 0) {
        printf("heng 0.1.0 (stage0 seed, SPEC v0.1)\n");
        return 0;
    }
    return hg_driver_main(argc, argv);
}
