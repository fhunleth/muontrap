// SPDX-FileCopyrightText: 2026 Shawn McCool
//
// SPDX-License-Identifier: Apache-2.0

#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

int main()
{
    // Read stdin until EOF in a second process while printing, like programs
    // that consume their input concurrently with producing output.
    pid_t reader = fork();
    if (reader == 0) {
        char buffer[256];
        while (read(STDIN_FILENO, buffer, sizeof(buffer)) > 0)
            ;
        exit(0);
    }

    int i;
    for (i = 0; i < 1000; i++) {
        printf("%d-abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789\n", i);
    }
    fflush(stdout);

    waitpid(reader, NULL, 0);
    exit(0);
}
