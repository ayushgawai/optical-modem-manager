#ifndef OM_IPC_H
#define OM_IPC_H
#include "om_regs.h"
#include <stddef.h>
#define OM_LINE 512
#define OM_DEFAULT_SOCKET "modem.sock"
int parse_word(const char *s, om_word *v);
int parse_fd(const char *s);
int write_all(int fd, const void *data, size_t len);
int ipc_request(const char *line, char reply[OM_LINE]);
struct sample {
    unsigned rate, modulation, first, slots, generation, alarms, events, observed;
    int rx_mdbm, osnr_mdb;
};
int ipc_sample(struct sample *s);
#endif
