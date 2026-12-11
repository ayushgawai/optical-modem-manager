/* Unit tests for the register model, the user-space modem backend and the
 * command dispatcher. No framework: CHECK prints the failing line and counts. */
#include "ipc.h"
#include "modem.h"
#include "om_model.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
    ++failures; } } while (0)

static void test_constraints(void)
{
    struct { struct om_config c; int ok; } cases[] = {
        {{100, 4, 0, 4}, 1}, {{200, 4, 8, 8}, 1}, {{400, 16, 0, 16}, 1},
        {{400, 4, 0, 16}, 0},   /* QPSK cannot carry 400G */
        {{300, 16, 0, 12}, 0},  /* unsupported rate */
        {{100, 8, 0, 4}, 0},    /* unsupported modulation */
        {{200, 16, 0, 4}, 0},   /* slot count must match rate */
        {{200, 16, 12, 8}, 0},  /* runs past slot 15 */
        {{100, 4, 16, 4}, 0},   /* first slot out of range */
        {{100, 4, 12, 4}, 1},   /* exactly fills the last slots */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i)
        CHECK(om_valid(&cases[i].c) == cases[i].ok);
}

static void test_model_faults(void)
{
    struct om_bank b;
    om_reset(&b);
    CHECK(b.reg[OM_GENERATION] == 1 && b.reg[OM_RATE] == 100);
    struct om_config good = {400, 16, 0, 16}, bad = {400, 4, 0, 16};
    CHECK(om_fault_set(&b, OM_FAIL_NEXT) == 0);
    CHECK(om_commit(&b, &bad) == -EINVAL);       /* validation does not eat the fault */
    CHECK(om_commit(&b, &good) == -EIO);
    CHECK(b.reg[OM_ALARMS] & OM_IO_ERROR);
    CHECK(b.reg[OM_GENERATION] == 1 && b.reg[OM_RATE] == 100);
    CHECK(om_commit(&b, &good) == 0);
    CHECK(!(b.reg[OM_ALARMS] & OM_IO_ERROR) && b.reg[OM_RATE] == 400);
    om_word events = b.reg[OM_EVENTS];
    CHECK(om_fault_set(&b, OM_LINK_DOWN) == 0 && b.reg[OM_EVENTS] == events + 1);
    CHECK(om_fault_set(&b, OM_LINK_DOWN) == 0 && b.reg[OM_EVENTS] == events + 1);
    CHECK(om_fault_set(&b, OM_LINK_UP) == 0 && !(b.reg[OM_ALARMS] & OM_LOS));
    CHECK(om_fault_set(&b, 99) == -EINVAL);
}

/* Waits for the interrupt thread to acknowledge every alarm transition. */
static int irq_caught_up(struct modem *m)
{
    for (int i = 0; i < 2000; ++i) {
        struct om_bank b;
        om_word observed;
        if (modem_read(m, &b, &observed)) return 0;
        if (observed == b.reg[OM_EVENTS]) return 1;
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    return 0;
}

static void test_modem(void)
{
    struct modem m;
    CHECK(modem_open(&m, NULL) == 0);
    struct om_config c = {200, 0, 4, 8};
    struct om_bank b;
    om_word observed;
    CHECK(modem_patch(&m, &c, 1 | 4 | 8) == 0);   /* keeps current QPSK */
    CHECK(modem_read(&m, &b, &observed) == 0);
    CHECK(b.reg[OM_RATE] == 200 && b.reg[OM_MOD] == 4 && b.reg[OM_FIRST] == 4);
    c.rate = 400;
    CHECK(modem_patch(&m, &c, 1) == -EINVAL);
    CHECK(modem_read(&m, &b, &observed) == 0 && b.reg[OM_RATE] == 200);

    CHECK(modem_fault(&m, OM_LINK_DOWN) == 0);
    CHECK(irq_caught_up(&m));
    CHECK(modem_read(&m, &b, &observed) == 0 && (b.reg[OM_ALARMS] & OM_LOS));
    CHECK(modem_fault(&m, OM_FAIL_NEXT) == 0);
    CHECK(modem_patch(&m, &c, 0) == -EIO);
    CHECK(irq_caught_up(&m));
    CHECK(modem_read(&m, &b, &observed) == 0 && (b.reg[OM_ALARMS] & OM_IO_ERROR));
    CHECK(modem_fault(&m, OM_LINK_UP) == 0);
    CHECK(modem_patch(&m, &c, 0) == 0);
    CHECK(irq_caught_up(&m));
    CHECK(modem_read(&m, &b, &observed) == 0 && b.reg[OM_ALARMS] == 0);
    CHECK(modem_fault(&m, 0) == -EINVAL);
    modem_close(&m);
}

struct worker { struct modem *m; int id, ok, torn; };

static void *hammer(void *arg)
{
    struct worker *w = arg;
    for (int i = 0; i < 5000; ++i) {
        struct om_config c = (i + w->id) & 1 ? (struct om_config){400, 16, 0, 16}
                                             : (struct om_config){100, 4, (om_word)(i % 13), 4};
        if (modem_patch(w->m, &c, 15) == 0) ++w->ok;
        if (i % 7 == 0) modem_fault(w->m, i & 8 ? OM_LINK_DOWN : OM_LINK_UP);
        struct om_bank b;
        om_word observed;
        if (modem_read(w->m, &b, &observed) == 0) {
            struct om_config seen = {b.reg[OM_RATE], b.reg[OM_MOD], b.reg[OM_FIRST], b.reg[OM_SLOTS]};
            if (!om_valid(&seen)) ++w->torn;
        }
    }
    return NULL;
}

static void test_concurrency(void)
{
    struct modem m;
    CHECK(modem_open(&m, NULL) == 0);
    struct worker w[4];
    pthread_t t[4];
    for (int i = 0; i < 4; ++i) {
        w[i] = (struct worker){&m, i, 0, 0};
        CHECK(pthread_create(&t[i], NULL, hammer, &w[i]) == 0);
    }
    int ok = 0, torn = 0;
    for (int i = 0; i < 4; ++i) {
        pthread_join(t[i], NULL);
        ok += w[i].ok;
        torn += w[i].torn;
    }
    struct om_bank b;
    om_word observed;
    CHECK(torn == 0);
    CHECK(ok == 4 * 5000);
    CHECK(modem_read(&m, &b, &observed) == 0 && b.reg[OM_GENERATION] == (om_word)ok + 1);
    CHECK(irq_caught_up(&m));
    modem_close(&m);
}

static int prefix(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

static void test_dispatch(void)
{
    struct modem m;
    char r[OM_LINE];
    CHECK(modem_open(&m, NULL) == 0);
    dispatch(&m, "show", r, sizeof(r));
    CHECK(prefix(r, "OK rate=100 modulation=4 first=0 slots=4 generation=1 "));
    dispatch(&m, "set 400 qam16 0 16", r, sizeof(r));
    CHECK(!strcmp(r, "OK"));
    dispatch(&m, "set - qpsk - -", r, sizeof(r));
    CHECK(!strcmp(r, "ERR invalid-value"));
    dispatch(&m, "set 400 qam64 0 16", r, sizeof(r));
    CHECK(!strcmp(r, "ERR invalid-value"));
    dispatch(&m, "set 4294967296 - - -", r, sizeof(r));
    CHECK(!strcmp(r, "ERR invalid-value"));
    dispatch(&m, "set - - - - extra", r, sizeof(r));
    CHECK(!strcmp(r, "ERR invalid-value"));
    dispatch(&m, "fault register-error", r, sizeof(r));
    CHECK(!strcmp(r, "OK"));
    dispatch(&m, "set 100 qpsk 0 4", r, sizeof(r));
    CHECK(!strcmp(r, "ERR operation-failed"));
    dispatch(&m, "fault link-down", r, sizeof(r));
    CHECK(irq_caught_up(&m));
    dispatch(&m, "alarms", r, sizeof(r));
    CHECK(prefix(r, "OK link-loss=1 register-error=1 "));
    dispatch(&m, "fault meteor", r, sizeof(r));
    CHECK(!strcmp(r, "ERR invalid-value"));
    dispatch(&m, "", r, sizeof(r));
    CHECK(!strcmp(r, "ERR invalid-value"));
    char huge[OM_LINE + 8];
    memset(huge, 'x', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = 0;
    dispatch(&m, huge, r, sizeof(r));
    CHECK(!strcmp(r, "ERR invalid-value"));
    modem_close(&m);
}

static void test_parse(void)
{
    om_word v;
    CHECK(parse_word("4294967295", &v) == 0 && v == 4294967295u);
    CHECK(parse_word("4294967296", &v) == -1);
    CHECK(parse_word("", &v) == -1 && parse_word("-1", &v) == -1 && parse_word("1x", &v) == -1);
    CHECK(parse_fd("2147483648") == -1 && parse_fd("7") == 7);
}

int main(void)
{
    test_constraints();
    test_model_faults();
    test_modem();
    test_concurrency();
    test_dispatch();
    test_parse();
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    puts("test_core: all checks passed");
    return 0;
}
