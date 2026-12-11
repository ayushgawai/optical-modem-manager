#include "modem.h"
#include "ipc.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

void dispatch(struct modem *m, const char *line, char *reply, size_t capacity)
{
    char copy[OM_LINE], *tokens[5], *save = NULL;
    size_t n = 0;
    int rc = -EINVAL;
    if (strlen(line) >= sizeof(copy)) goto done;
    strcpy(copy, line);
    for (char *s = strtok_r(copy, " \t", &save); s; s = strtok_r(NULL, " \t", &save)) {
        if (n == 5) goto done;
        tokens[n++] = s;
    }
    if (n == 1 && (!strcmp(tokens[0], "show") || !strcmp(tokens[0], "alarms"))) {
        struct om_bank b;
        om_word observed;
        rc = modem_read(m, &b, &observed);
        if (rc) goto done;
        om_word *r = b.reg;
        if (!strcmp(tokens[0], "alarms"))
            snprintf(reply, capacity, "OK link-loss=%u register-error=%u events=%u observed=%u",
                !!(r[OM_ALARMS] & OM_LOS), !!(r[OM_ALARMS] & OM_IO_ERROR),
                r[OM_EVENTS], observed);
        else
            snprintf(reply, capacity, "OK rate=%u modulation=%u first=%u slots=%u generation=%u alarms=%u events=%u observed=%u rx_mdbm=%d osnr_mdb=%d",
                r[OM_RATE], r[OM_MOD], r[OM_FIRST], r[OM_SLOTS], r[OM_GENERATION],
                r[OM_ALARMS], r[OM_EVENTS], observed,
                (r[OM_ALARMS] & OM_LOS) ? -60000 : -8500,
                (r[OM_ALARMS] & OM_LOS) ? 0 : (r[OM_MOD] == 4 ? 21000 : 27000));
        return;
    }
    if (n == 2 && !strcmp(tokens[0], "fault")) {
        om_word f = !strcmp(tokens[1], "link-down") ? OM_LINK_DOWN :
                    !strcmp(tokens[1], "link-up") ? OM_LINK_UP :
                    !strcmp(tokens[1], "register-error") ? OM_FAIL_NEXT : 0;
        rc = modem_fault(m, f);
    }
    if (n == 5 && !strcmp(tokens[0], "set")) {
        struct om_config c = {0};
        om_word *words[] = {&c.rate, &c.modulation, &c.first, &c.slots};
        unsigned fields = 0;
        for (size_t i = 0; i < 4; ++i) {
            const char *s = tokens[i + 1];
            if (!strcmp(s, "-")) continue;
            fields |= 1u << i;
            if (i == 1) {
                if (!strcmp(s, "qpsk")) c.modulation = 4;
                else if (!strcmp(s, "qam16")) c.modulation = 16;
                else goto done;
            } else if (parse_word(s, words[i])) goto done;
        }
        if (fields) rc = modem_patch(m, &c, fields);
    }
done:
    snprintf(reply, capacity, "%s", rc == 0 ? "OK" :
             rc == -EINVAL ? "ERR invalid-value" : "ERR operation-failed");
}
