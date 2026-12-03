# Live-upgrade a QNX resource manager

**Duration:** 40 minutes · **QNX:** SDP 8.0 · **Target:** QEMU x86_64 or Raspberry Pi 5

On most operating systems, replacing a device driver means stopping everything
that uses it. On QNX a driver is a process that owns a name in the pathname
space, and that changes the rules. In this codelab you'll write a tiny
resource manager, `/dev/counter`, and replace it with a new build while a
client keeps reading from it, without losing the count.

You'll learn:

- how two resource managers can register the **same path**, and which one
  new `open()` calls reach (and why `_RESMGR_FLAG_BEFORE` is the wrong tool)
- how to give a resource manager a private message channel with
  `name_attach()` and `message_attach()` on the same dispatch handle
- how to move state between two processes with `MsgSend()` and `MsgRead()`
- why a client that opened the **old** build can keep using its fd

## 1. Set up

You need QNX SDP 8.0 (free through QNX Everywhere) and a target. Create a
working directory and source the SDP environment:

```sh
source ~/qnx800/qnxsdp-env.sh
mkdir counter && cd counter
```

## 2. A resource manager with state

`counter.c` serves `/dev/counter`. Every `read()` returns the next number.
The number is the state we must not lose.

```c
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>

static resmgr_connect_funcs_t cf;
static resmgr_io_funcs_t      io;
static iofunc_attr_t          attr;
static dispatch_t            *dpp;
static resmgr_attr_t          rattr;
static unsigned               count;      /* the state */
static int                    path_id = -1;

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK)
        return st;
    char line[32];
    int n = snprintf(line, sizeof line, "%u (pid %d)\n", ++count, getpid());
    MsgReply(ctp->rcvid, n, line, n);
    return _RESMGR_NOREPLY;
}
```

Run it and read from it twice:

```sh
./counter &
cat /dev/counter; cat /dev/counter
```

## 3. Two owners of one path

A resource manager attaches a path with `resmgr_attach()`. If two processes
attach the same path, the process manager decides which one an `open()`
reaches. The QNX 8.0 `resmgr_attach()` reference gives the order:
`_RESMGR_FLAG_BEFORE` registrations first in **FIFO** order, then plain
registrations in **LIFO** order, then `_RESMGR_FLAG_AFTER` ones.

`_RESMGR_FLAG_BEFORE` sounds like what a newer build should use, but it is
FIFO: the *oldest* BEFORE registration wins, so a second upgrade would keep
reaching the first build. Plain registrations are LIFO: the newest one wins
every time. Use flags `0`:

```c
static int attach_path(void)
{
    path_id = resmgr_attach(dpp, &rattr, "/dev/counter", _FTYPE_ANY,
                            0, &cf, &io, &attr);
    return path_id < 0 ? -1 : 0;
}
```

Start a second copy and `cat /dev/counter` again. New opens now reach the
newer process. Nothing told the first one to stop. **This is the hook that
makes a live upgrade possible.** It's also the trap: the new copy started
from zero. Next, we move the state across.

## 4. A private channel for the handoff

Each build attaches a name, `/dev/name/local/counter.PID`, on the **same
dispatch handle** as the resource manager. Messages to it arrive in the same
receive loop as the client I/O, so the handoff is serialized with
`read()` calls and can't race them.

```c
#define MSG_HANDOFF 0x5B00          /* above _IO_MAX: not an I/O message */

typedef struct { uint16_t type, sub; pid_t from; unsigned count; } handoff_t;

static int on_handoff(message_context_t *ctp, int code, unsigned flags, void *h)
{
    handoff_t m;
    MsgRead(ctp->rcvid, &m, sizeof m, 0);
    count = m.count;                     /* take the state */
    int rc = attach_path();              /* then take the path: newest wins */
    MsgReply(ctp->rcvid, rc, NULL, 0);
    printf("pid %d took over from pid %d at %u\n", getpid(), m.from, count);
    return 0;
}

/* in main(), after dispatch_create(): */
char me[32];
snprintf(me, sizeof me, "counter.%d", getpid());
name_attach(dpp, me, 0);
message_attach(dpp, NULL, MSG_HANDOFF, MSG_HANDOFF, on_handoff, NULL);
```

## 5. Hand over, then step aside

The **new** build asks the old build for its state with a message. The old
build answers from its own dispatch thread, so no client `read()` can run
between exporting the count and stepping aside:

```c
/* old build, handling "give me your state" from the new build */
static int on_request(message_context_t *ctp, int code, unsigned flags, void *h)
{
    pid_t newpid;
    MsgRead(ctp->rcvid, &newpid, sizeof newpid, sizeof(uint16_t) * 2);
    char peer[32];
    snprintf(peer, sizeof peer, "counter.%d", newpid);
    int coid = name_open(peer, 0);
    handoff_t m = { MSG_HANDOFF, 0, getpid(), count };
    int rc = MsgSend(coid, &m, sizeof m, NULL, 0);    /* new build attaches */
    name_close(coid);
    if (rc == 0)
        resmgr_detach(dpp, path_id, _RESMGR_DETACH_PATHNAME);   /* step aside */
    MsgReply(ctp->rcvid, rc, NULL, 0);
    return 0;
}
```

`_RESMGR_DETACH_PATHNAME` removes only the name. Connections that are
already open stay with the old process, so a client that opened `/dev/counter`
before the handoff still has a valid fd.

## 6. Try it

```sh
./counter &                                  # build 1
(while true; do cat /dev/counter; sleep 1; done) &
./counter --takeover $(pidin -p counter -f a | tail -1) &   # build 2
```

The numbers keep counting up, and the pid in each line changes. The count
moved with the driver.

## 7. Where to go from here

You've built the core of a live upgrade. A production version also needs:

- **Clients that stay connected.** A `while read` loop on one fd stays on
  build 1. Build 1 can forward its remaining connections to build 2: it
  `open()`s the path (which now resolves to build 2) and relays each message.
  Priority inheritance carries through the hop.
- **Proof before handoff.** Record live requests in build 1 and replay them
  in build 2 before trusting it.
- **A way back.** Keep build 1's state until build 2 has proved itself.

[Baton](../../README.md) does all three on top of exactly these primitives.
