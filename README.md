# optical-modem-manager

A Linux control plane for a **simulated** coherent DWDM optical modem, written in C.
A daemon owns the modem's register bank through a driver (a Linux misc character
device, or an in-process user-space simulator so everything runs without root).
It accepts line-rate / modulation / OTN tributary-slot changes, checks them against
data-path constraints, and tracks alarms raised by interrupt-style events.
There are three front ends on top: a CLI, a minimal NETCONF server backed by a YANG
model, and a gRPC server-streaming telemetry endpoint.

There is no real optics here. The "hardware" is 8 × 32-bit registers.

## Design

```
                 modemctl (CLI)      modem-netconf (NETCONF 1.0 over SSH subsystem / stdio)
                       \                 /          modem-telemetry (gRPC over HTTP/2, :50051)
                        \               /          /
                   line protocol over AF_UNIX socket ("show", "set ...", "fault ...")
                                     |
   +---------------------------------v----------------------------------+
   | modemd   poll() loop, 32 clients, nonblocking sockets                |
   |   dispatch()  -> modem_patch / modem_fault / modem_read              |
   |                  all under one pthread mutex (struct modem.lock)     |
   |   irq thread  <- poll(wake pipe | /dev/om-sim), ACK, latch events   |
   +-----------------+----------------------------------------+---------+
                     | user-space fallback (default)          | --device /dev/om-sim (Linux)
          +----------v-----------+                 +----------v--------------------+
          | struct om_bank sim   |                 | kernel/om_sim.ko misc device  |
          | om_commit() etc.     |                 | ioctl READ/APPLY/INJECT/ACK   |
          | wake pipe = "IRQ"    |                 | wait queue + poll() = "IRQ"   |
          +----------------------+                 +-------------------------------+
                both run the same register model: include/om_model.h
```

| Piece | File(s) | What it does | Choice / trade-off |
|---|---|---|---|
| Register model | `include/om_model.h`, `include/om_regs.h` | Validation, commit, alarm latch, fault injection | A single header compiled into both the kernel module and user space, so both backends behave the same |
| Constraints | `om_valid()` | rate ∈ {100,200,400} G; QPSK ≤ 200 G; 16-QAM any; `slots = rate/25`; slots fit in 16 × 25 G tributary slots | The YANG `must` statements state the same rules. The register model enforces them, NETCONF does not re-check |
| Kernel driver | `kernel/om_sim.c` | misc device `/dev/om-sim`: ioctl ABI, kernel mutex, wait queue, `poll()` readiness on alarm change | Single-open (`-EBUSY`). It simulates registers and drives no real hardware |
| User-space fallback | `src/modem.c` (`device == NULL`) | Same bank in-process; a self-pipe stands in for the interrupt line | Lets tests run as a normal user, on Linux or macOS |
| Shared state | `struct modem` | One `pthread_mutex_t` around every read-modify-write and the IRQ acknowledge | One global lock on purpose. Contention is negligible at control-plane rates |
| Interrupts | `interrupts()` thread | Waits on the pipe or device, ACKs, latches `observed = events` | Shows the interrupt-to-acknowledge path. Alarm state lives in the register, not the event |
| IPC | `src/daemon.c`, `src/ipc.c`, `src/commands.c` | Newline text protocol over a Unix socket (mode 0600 via umask). `--fd` mode accepts inherited socketpairs | Text so you can debug it with `nc -U`. A peer that stops reading is dropped |
| NETCONF | `src/netconf.c`, `models/optical-modem.yang` | `hello`, `get`, `get-config`, `edit-config` (merge on `running`), `close-session`, end-of-message `]]>]]>` framing | A minimal subset. You get SSH by running it as an sshd `netconf` subsystem (below). It is not sysrepo/netopeer2 |
| Telemetry | `src/telemetry.c`, `models/telemetry.proto` | `optical.Telemetry/Subscribe` streams 5 `Sample`s at 100 ms over HTTP/2 (nghttp2) with hand-encoded protobuf | No gRPC++ or protoc dependency. Plaintext, one stream per connection |
| Fault injection | `fault link-down|link-up|register-error` | LOS alarm on/off; `register-error` fails the next commit with `-EIO` and raises a register-error alarm | The fault is consumed only by a valid commit. The next good commit clears the alarm |

Optical readings are computed from register state, not modelled physics:
Rx −8.5 dBm (−60 dBm under LOS), OSNR 21 dB QPSK / 27 dB 16-QAM (0 under LOS).

## Build

You need a C11 compiler, CMake ≥ 3.16 and pthreads. Optional: libxml2 (NETCONF) and
libnghttp2 + pkg-config (telemetry). On Debian/Ubuntu:
`apt install build-essential cmake libxml2-dev libnghttp2-dev pkg-config valgrind gdb`.

```sh
cmake -S . -B build
cmake --build build -j
```

Kernel module (Linux, needs headers for the running kernel; optional):

```sh
make -C /lib/modules/$(uname -r)/build M=$PWD/kernel modules
sudo insmod kernel/om_sim.ko          # creates /dev/om-sim (0600)
sudo ./build/modemd --device /dev/om-sim --socket /run/modem.sock
```

## Run

```sh
./build/modemd --socket /tmp/modem.sock &      # user-space simulator, no root
export OM_SOCKET=/tmp/modem.sock
./build/modemctl show
# OK rate=100 modulation=4 first=0 slots=4 generation=1 alarms=0 events=0 observed=0 rx_mdbm=-8500 osnr_mdb=21000
./build/modemctl set 400 qam16 0 16             # RATE MOD FIRST SLOTS, "-" keeps a field
./build/modemctl set - qpsk - -                 # ERR invalid-value  (QPSK cannot carry 400G)
./build/modemctl fault link-down && ./build/modemctl alarms
# OK link-loss=1 register-error=0 events=1 observed=1
./build/modemctl fault register-error && ./build/modemctl set 200 - 0 8
# ERR operation-failed
```

NETCONF over SSH: add this to `sshd_config`, then connect with any NETCONF 1.0 client
(`ssh -s host netconf`). sshd does not pass arbitrary environment variables through, so
point the subsystem at a small wrapper that sets the daemon socket:

```
Subsystem netconf /usr/local/bin/modem-netconf-ssh
# /usr/local/bin/modem-netconf-ssh:
#   #!/bin/sh
#   OM_SOCKET=/run/modem.sock exec /usr/local/bin/modem-netconf
```

Or drive it over stdio: `./build/modem-netconf < session.xml`, where each message ends
with `]]>]]>`. `tests/test_e2e.c` builds a full session you can copy.

Telemetry: `./build/modem-telemetry --port 50051`, then
`grpcurl -plaintext -import-path models -proto telemetry.proto -d '{}' 127.0.0.1:50051 optical.Telemetry/Subscribe`.

## Test

```sh
ctest --test-dir build --output-on-failure      # core unit tests + end-to-end
cmake --build build --target memcheck           # Valgrind on test_core and on modemd/modem-netconf during e2e
```

- `test_core`: constraint table, fault semantics, the user-space backend, IRQ
  acknowledgement, 4 threads × 5000 mixed patch/fault/read with no torn reads and an exact
  generation count, dispatcher parsing, integer overflow.
- `test_e2e BUILD_DIR MODELS_DIR`: starts a real `modemd`, runs 19 CLI checks covering
  constraints, link loss, register errors and IRQ catch-up, then 6 NETCONF checks and a gRPC
  check if `grpcurl` exists. It also checks that SIGTERM gives a clean exit and unlinks the
  socket. `OM_WRAP="valgrind ..."` wraps the daemon and the NETCONF server.

## Bench

```sh
cmake --build build --target bench              # = ./build/modem-bench ./build/modemd
```

Sanity run on an Apple-silicon laptop (macOS, user-space simulator, `-O2`). These numbers
measure lock and IPC overhead on a simulated register bank. They say nothing about real
modem hardware:

```
locked commits    : 4 threads x 250000 commit+read  0.06 s  32834792 ops/s
alarm irq latency : 1000 link transitions  p50 24.0 us  p99 309.0 us
ipc round trips   : 2000 requests  p50 25.0 us  p99 38.0 us
```

The IRQ latency measures the time from fault injection until the interrupt thread has
acknowledged it. The measuring loop busy-polls the same mutex, so the number includes that
contention.

## GDB notes

```sh
gdb --args ./build/modemd --socket /tmp/modem.sock
(gdb) break modem_patch            # every config change, CLI or NETCONF
(gdb) break om_commit if c->rate == 400
(gdb) info threads                 # main poll loop + "interrupts" worker
(gdb) thread apply all bt          # check nobody is parked on m->lock
(gdb) p/x m->sim.reg               # whole register bank (user-space mode)
(gdb) p m->sim.reg[OM_EVENTS] - m->observed   # unacknowledged alarm transitions
(gdb) watch -l m->sim.reg[OM_ALARMS]           # catches the exact fault/commit that flips an alarm
(gdb) p m->irq_failure             # nonzero = IRQ thread died; reads now fail with it
```

- Deadlocks: `thread apply all bt`. Any frame in `pthread_mutex_lock` whose caller is
  already inside `modem_*` is a re-entrancy bug. No `modem_*` function calls another while
  holding the lock.
- `handle SIGPIPE nostop noprint`. The daemon ignores SIGPIPE, and a vanished client then
  shows up as a write error.
- RelWithDebInfo is the default build type, so symbols are present. Use
  `-DCMAKE_BUILD_TYPE=Debug` for `-O0` stepping.
- Kernel side: `dmesg` for oopses. `cat /proc/$(pidof modemd)/stack` shows a daemon blocked
  in the driver.

## Limitations (honest)

- **Verified here:** macOS arm64 with Apple clang, using direct `cc` builds that match the
  CMake targets. `test_core` and `test_e2e` (25 checks, CLI + NETCONF) pass normally, under
  ASan+UBSan, and `test_core` passes under TSan. The benchmark output above is real.
- **Verified in CI (ubuntu-latest):** the CMake build with libxml2 and nghttp2, `ctest`, the
  Valgrind `memcheck` target, the benchmark, and the kernel module compiled against the
  runner's kernel headers through Kbuild. The module is compiled, not loaded: CI never
  `insmod`s it, so its runtime behavior is untested. The gRPC end-to-end check needs `grpcurl`
  and is skipped in CI, so `modem-telemetry` is compiled but not exercised.
- NETCONF is a subset: base:1.0 framing only (no `:base:1.1` chunked framing), `running`
  datastore only, merge semantics only, no `lock`, `validate`, subtree filters,
  notifications or NACM. SSH comes from sshd, not from an embedded SSH library.
- YANG is documentation plus the contract. Nothing loads it at runtime (no libyang). The C
  constraint check mirrors its `must` statements by hand.
- Telemetry reports derived constants, not measurements. It is plaintext, uses one stream
  per connection, and serves connections serially.
- The single global mutex and the per-request Unix-socket connections from the front ends
  are deliberate simplifications for a control plane, not a data plane.
- The register bank, ioctl ABI and slot model are invented for this simulation. They do not
  follow any vendor's modem or any standard register layout.

## License

MIT, see [LICENSE](LICENSE).
