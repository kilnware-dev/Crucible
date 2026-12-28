#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "signal")) {
        raise(SIGTERM);
        return 99;
    }
    if (argc == 2 && !strcmp(argv[1], "streams")) {
        char text[64];
        if (!fgets(text, sizeof(text), stdin)) return 3;
        printf("out:%s", text);
        fprintf(stderr, "stderr inherited\n");
    } else {
        for (int i = 1; i < argc; ++i) {
            const unsigned char *p = (const unsigned char *)argv[i];
            printf("%zu:", strlen(argv[i]));
            for (; *p; ++p) printf("%02x", *p);
            putchar('\n');
        }
    }
    return 42;
}
