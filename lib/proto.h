/*
 * Messages between batond, the baton CLI and libbaton drivers. All of them
 * travel over QNX native message passing (MsgSend/MsgReceive/MsgReply);
 * notifications that must never block the sender are pulses.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BATON_PROTO_H
#define BATON_PROTO_H

#include <stdint.h>
#include "baton/baton.h"
#include "cover.h"

#define BATOND_NAME "batond"

/* Above every _IO_* message type, so resource managers route them to
 * message_attach() handlers instead of the I/O layer. */
#define BM_BASE 0x5B00
enum bm_type {
    /* driver -> batond */
    BM_HELLO = BM_BASE,
    BM_SHADOW_REPORT,       /* reply: bm_decision_t */
    BM_CUTOVER,
    /* incoming driver -> outgoing driver */
    BM_SHADOW_BEGIN,        /* reply: bm_shadow_begin_reply_t + snapshot */
    BM_SHADOW_END,
    BM_QUIESCE,             /* reply at once: bm_status_reply_t (accepted) */
    /* outgoing driver -> incoming driver (while handling BM_QUIESCE) */
    BM_STATE,               /* bm_state_t + snapshot */
    BM_DONE,                /* bm_done_t: how the handoff ended */
    BM_PING,                /* bm_hdr_t; reply bm_status_reply_t */
    /* batond -> drivers */
    BM_TAKEBACK,            /* standby pulls everything back from the owner */
    BM_RESUME,              /* owner died: standby resumes from its snapshot */
    BM_RETIRE,              /* push committed: give up hardware, exit when idle */
    BM_WATCH_END,           /* push committed: stop budget checks */
    /* cli -> batond */
    BM_PUSH,
    BM_WAIT,
    BM_LIST,
    BM_NOTE,                /* cli -> batond: put a line in the audit log */
    /* batond -> driver, chaos tests only (batond -F) */
    BM_FAULT,               /* bm_simple_t, name = fault spec ("" disarms) */
    /* cli -> batond */
    BM_AUDIT,               /* bm_hdr_t; reply bm_audit_reply_t */
    /* driver -> batond */
    BM_VIOLATION,           /* bm_violation_t; reply bm_status_reply_t */
    /* incoming driver -> batond, after a refusal or a rollback */
    BM_INCIDENT,            /* bm_incident_t + flight recording; reply bm_status_reply_t */
    BM_LAST
};

/* pulses (batond to itself) */
#define BP_CHILD      (_PULSE_CODE_MINAVAIL + 2)   /* value: pid that exited */
#define BP_TICK       (_PULSE_CODE_MINAVAIL + 3)   /* batond's 10 ms timer */

typedef struct bm_hdr {
    uint16_t type;
    uint16_t subtype;
    uint32_t len;           /* bytes following this message's fixed part */
} bm_hdr_t;

/* ------------------------------------------------------------ batond */

enum { HELLO_TAKEOVER = 1u << 0 };

typedef struct bm_hello {
    bm_hdr_t hdr;
    int32_t  pid;
    uint32_t abi;
    uint32_t flags;
    uint32_t push_id;
    char     path[BATON_MAX_PATH];
    char     name[BATON_MAX_NAME];      /* this driver's baton channel */
    char     driver[32];
    char     version[32];
    char     devargs[256];              /* device options, reused to spawn */
} bm_hello_t;

typedef struct bm_shadow_report {
    bm_hdr_t hdr;
    uint32_t push_id;
    uint32_t overflow;
    uint64_t replayed, diverged, skipped, gaps;
    char     first_div[160];
    /* the longest busy-wait one op asked for, new build and live build */
    uint32_t wait_new_us, wait_live_us, wait_new_op;
    baton_cover_t cover;        /* what the replayed traffic exercised */
    /* the quiet rule batond sent in its last decision: 0 not told yet,
     * 1 tracking, -1 this driver has no such register */
    int32_t  quiet_armed;
    uint32_t quiet_ms;          /* how long the register has stayed quiet */
    uint32_t quiet_nloud;       /* writes past the limit since armed */
    double   quiet_last;        /* the last one, in units */
} bm_shadow_report_t;

/* PROMOTE: the running build died while we shadowed it; become the owner
 * from the state rebuilt by replay */
enum { DECIDE_CONTINUE = 0, DECIDE_GO, DECIDE_ABORT, DECIDE_PROMOTE };

typedef struct bm_decision {
    uint32_t decision;
    uint32_t budget_us;
    char     reason[200];
    /* the policy's quiet rule for this path ("" = none): the incoming build
     * tracks it and reports how long the register has been quiet */
    char     quiet_reg[12];
    double   quiet_limit;
} bm_decision_t;

/* Where the clients-held time goes, measured by the outgoing build while it
 * holds its lock. */
typedef struct bm_hold {
    uint32_t hold_us;           /* total: lock taken .. lock released */
    uint32_t snap_us;           /* export state + connections */
    uint32_t state_us;          /* BM_STATE round trip: import + path attach */
    uint32_t detach_us;         /* give up the pathname */
    uint32_t rebind_us;         /* re-bind our clients' connections */
    uint32_t prebound;          /* connections re-bound over pre-opened fds */
} bm_hold_t;

enum { CUTOVER_PROMOTED = 1u << 0 };

/* A budget miss in the watch window. A message from a reporter thread, not
 * a pulse: a driver that dropped root may not send pulses to batond (root),
 * and the client's op must never wait for batond. */
typedef struct bm_violation {
    bm_hdr_t hdr;
    uint32_t us;                /* the slowest op since the last report */
    uint32_t count;             /* misses since the last report */
} bm_violation_t;

/* The new build's flight recording and its explanation of the first
 * divergence, sent once batond has refused it or rolled it back. batond
 * writes the incident; drivers need no file system rights for it. */
enum { INC_REFUSED = 1, INC_ROLLED_BACK };

typedef struct bm_incident {
    bm_hdr_t hdr;               /* len: bytes of recording that follow */
    uint32_t push_id;
    uint32_t why;               /* INC_* */
    uint32_t nrec;              /* ops in the recording */
    uint64_t replayed;
    uint32_t wait_new_us, wait_live_us, wait_new_op;
    /* the first divergence (have == 0: none) */
    uint32_t have, has_values, has_input;
    uint64_t seq;
    uint64_t t_us;              /* when the live build ran that op */
    double   live, nev, input;
    char     op[12], reg[12], unit[8];
    char     text[200];
} bm_incident_t;

typedef struct bm_cutover {
    bm_hdr_t  hdr;
    uint32_t  push_id;
    uint32_t  handoff_us;       /* QUIESCE sent .. reply received */
    uint32_t  ocbs;             /* connections that moved */
    uint32_t  flags;            /* CUTOVER_* */
    bm_hold_t hold;
} bm_cutover_t;

/* --------------------------------------------------- driver <-> driver */

typedef struct bm_shadow_begin {
    bm_hdr_t hdr;
    uint32_t ring_cap;
} bm_shadow_begin_t;

typedef struct bm_shadow_begin_reply {
    int32_t  status;
    uint32_t snap_len;
    char     shm[BATON_MAX_NAME];
    uint64_t ring_bytes;
} bm_shadow_begin_reply_t;

typedef struct bm_quiesce {
    bm_hdr_t hdr;
    int32_t  pid;
    char     name[BATON_MAX_NAME];      /* incoming's channel, for BM_STATE */
    char     stage[BATON_MAX_PATH];     /* incoming's staging path, or "" */
} bm_quiesce_t;

/* BM_QUIESCE is answered at once, and the result follows as BM_DONE, so no
 * thread of the incoming build is ever reply-blocked on the outgoing one
 * while the outgoing one is reply-blocked on it (BM_STATE): either side can
 * then be killed at any point without wedging the other. */
typedef struct bm_done {
    bm_hdr_t  hdr;
    int32_t   status;
    uint32_t  ocbs;
    bm_hold_t hold;
} bm_done_t;

typedef struct bm_state {
    bm_hdr_t hdr;
    int32_t  from_pid;
    uint64_t sent_cc;           /* ClockCycles() at send, for latency logs */
    /* followed by hdr.len bytes of snapshot */
} bm_state_t;

typedef struct bm_simple {
    bm_hdr_t hdr;
    char     name[BATON_MAX_NAME];      /* TAKEBACK: current owner's channel */
} bm_simple_t;

typedef struct bm_status_reply {
    int32_t  status;
    uint32_t value;
} bm_status_reply_t;

/* --------------------------------------------------------------- cli */

enum {
    PUSH_NO_SHADOW    = 1u << 0,
    PUSH_RELAX_OUTPUT = 1u << 1,
};

typedef struct bm_push {
    bm_hdr_t hdr;
    char     path[BATON_MAX_PATH];
    char     binary[BATON_MAX_PATH];
    uint32_t flags;
    uint32_t shadow_min;        /* ops that must replay cleanly */
    uint32_t shadow_ms;         /* give up after this long */
    uint32_t watch_ms;
    uint32_t budget_us;
    uint32_t max_violations;
    char     fault[BATON_MAX_NAME];     /* chaos tests: fault spec, or "" */
    char     cover[64];         /* "REG=LO..HI": shadow must see at least this, or "" */
} bm_push_t;

typedef struct bm_note {
    bm_hdr_t hdr;
    char     kind[16];
    char     text[200];
} bm_note_t;

typedef struct bm_push_reply {
    int32_t  status;
    uint32_t push_id;
    char     error[320];
} bm_push_reply_t;

typedef struct bm_wait {
    bm_hdr_t hdr;
    uint32_t push_id;
    uint32_t since;             /* first event sequence wanted */
} bm_wait_t;

#define BM_EVENT_TEXT 120
typedef struct bm_event {
    uint32_t seq;
    uint32_t push_id;
    uint32_t t_ms;              /* since batond start */
    char     text[BM_EVENT_TEXT];
} bm_event_t;

enum { PUSH_RUNNING = 0, PUSH_COMMITTED, PUSH_REFUSED, PUSH_ROLLED_BACK, PUSH_FAILED };

typedef struct bm_wait_reply {
    int32_t    status;
    uint32_t   next;            /* pass as `since` next time */
    uint32_t   outcome;         /* PUSH_* */
    uint32_t   nevents;
    bm_event_t ev[8];
} bm_wait_reply_t;

typedef struct bm_audit_reply {
    int32_t  status;
    uint32_t seq;               /* last record written */
    uint8_t  head[32];          /* its hash */
    char     path[BATON_MAX_PATH];
    char     opened[160];       /* what batond found in the log at start */
} bm_audit_reply_t;

typedef struct bm_list_entry {
    char     path[BATON_MAX_PATH];
    char     driver[32];
    char     version[32];
    int32_t  pid;
    uint32_t role;              /* LIST_* */
    int32_t  uid;               /* the driver's effective uid */
} bm_list_entry_t;

enum { LIST_OWNER = 1, LIST_STANDBY, LIST_INCOMING, LIST_RELAY };

typedef struct bm_list_reply {
    int32_t         status;
    uint32_t        n;
    bm_list_entry_t e[16];
} bm_list_reply_t;

#endif /* BATON_PROTO_H */
