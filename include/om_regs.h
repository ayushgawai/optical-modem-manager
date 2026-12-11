#ifndef OM_REGS_H
#define OM_REGS_H

/* Fixed-width ioctl ABI and the simulated 32-bit register offsets. */
#ifdef __linux__
#include <linux/types.h>
#include <linux/ioctl.h>
typedef __u32 om_word;
#else
#include <stdint.h>
typedef uint32_t om_word;
#endif

enum om_offset {
    OM_RATE, OM_MOD, OM_FIRST, OM_SLOTS, OM_GENERATION,
    OM_ALARMS, OM_EVENTS, OM_PENDING_ERROR, OM_REG_COUNT
};
enum { OM_LOS = 1, OM_IO_ERROR = 2 };
enum om_fault { OM_LINK_DOWN = 1, OM_LINK_UP, OM_FAIL_NEXT };
struct om_config { om_word rate, modulation, first, slots; };
struct om_bank { om_word reg[OM_REG_COUNT]; };

#ifdef __linux__
#define OM_READ   _IOR('O', 0x10, struct om_bank)
#define OM_APPLY  _IOW('O', 0x11, struct om_config)
#define OM_INJECT _IOW('O', 0x12, om_word)
#define OM_ACK    _IO('O', 0x13)
#endif
#endif
