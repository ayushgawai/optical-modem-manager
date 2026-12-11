#include "ipc.h"
#include <signal.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fputs("usage: modemctl show | alarms | set RATE MOD FIRST SLOTS | fault link-down|link-up|register-error\n", stderr);
        return 2;
    }
    char line[OM_LINE] = "", reply[OM_LINE];
    for (int i = 1; i < argc; ++i) {
        if (strpbrk(argv[i], "\r\n") ||
            strlen(line) + strlen(argv[i]) + 2 > sizeof(line)) return 2;
        if (i > 1) strcat(line, " ");
        strcat(line, argv[i]);
    }
    if (ipc_request(line, reply)) { perror("control IPC"); return 1; }
    puts(reply);
    return strncmp(reply, "OK", 2) != 0;
}
