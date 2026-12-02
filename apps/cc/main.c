/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: apps/cc/main.c
 * Purpose: Native C compiler driver (/System/Bin/cc) wrapping /System/Bin/tcc
 *          with default irisOS /System/Include and /System/Libraries sysroot flags.
 *
 * Licensing: MIT License. Permissive Zone 1 system utility.
 */

#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: cc [options] file... [-o output]\n");
        return 1;
    }

    bool compile_only = false;
    bool has_shared   = false;
    bool has_input    = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "-E") == 0 || strcmp(argv[i], "-S") == 0) {
            compile_only = true;
        } else if (strcmp(argv[i], "-lwayland-client") == 0 ||
                   strcmp(argv[i], "-lui") == 0 ||
                   strcmp(argv[i], "-lfreetype") == 0 ||
                   strcmp(argv[i], "-lpixman-1") == 0) {
            has_shared = true;
        } else if (argv[i][0] != '-') {
            if (i == 1 || (strcmp(argv[i - 1], "-o") != 0 && strcmp(argv[i - 1], "-I") != 0 &&
                           strcmp(argv[i - 1], "-L") != 0 && strcmp(argv[i - 1], "-D") != 0)) {
                has_input = true;
            }
        }
    }

    int cap = argc + 16;
    char** nargv = (char**)calloc((size_t)cap, sizeof(char*));
    if (!nargv) return 1;

    int n = 0;
    nargv[n++] = (char*)"tcc";
    if (!has_input) {
        /* Pass informational flags like -v / --version / -h straight through */
        for (int i = 1; i < argc; ++i) nargv[n++] = argv[i];
        nargv[n] = NULL;
    } else {
        nargv[n++] = (char*)"-I/System/Include";
        nargv[n++] = (char*)"-L/System/Libraries";
        if (!compile_only) {
            if (has_shared) {
                nargv[n++] = (char*)"-rdynamic";
            } else {
                nargv[n++] = (char*)"-static";
            }
        }
        for (int i = 1; i < argc; ++i) {
            nargv[n++] = argv[i];
        }
        if (!compile_only) {
            nargv[n++] = (char*)"-lc";
            nargv[n++] = (char*)"-liris";
            nargv[n++] = (char*)"-lc";
        }
        nargv[n] = NULL;
    }

    pid_t pid = -1;
    int rc = posix_spawn(&pid, "/System/Bin/tcc", NULL, NULL, nargv, environ);
    free(nargv);
    if (rc != 0 || pid <= 0) {
        fprintf(stderr, "cc: failed to launch /System/Bin/tcc\n");
        return 1;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return 1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
}
