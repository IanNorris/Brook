#define _GNU_SOURCE 1

#include "debug_pairing_local_prompt.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], "enable")) {
        fputs("Usage: debug enable\n", stderr);
        return 2;
    }
    if (BrookRequestLocalPairingPrompt()) {
        fputs("The protected pairing confirmation is unavailable. Open Remote debugging in Settings.\n", stderr);
        return 1;
    }
    puts("Confirm on the local desktop to start pairing.");
    return 0;
}
