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
    BM_QUIESCE,             /* reply: bm_quiesce_reply_t */
    /* outgoing driver -> incoming driver (while handling BM_QUIESCE) */
    BM_STATE,               /* bm_state_t + snapshot */
    /* batond -> drivers */
    BM_TAKEBACK,            /* standby pulls everything back from the owner */
    BM_RESUME,              /* owner died: standby resumes from its snapshot */
    BM_RETIRE,              /* push committed: give up hardware, exit when idle */
    BM_WATCH_END,           /* push committed: stop budget checks */
    /* cli -> batond */
    BM_PUSH,
    BM_WAIT,
    BM_LIST,
    BM_LAST
};

/* pulses */
#define BP_VIOLATION  (_PULSE_CODE_MINAVAIL + 1)   /* value: handler time in us */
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
} bm_shadow_report_t;

enum { DECIDE_CONTINUE = 0, DECIDE_GO, DECIDE_ABORT };

typedef struct bm_decision {
    uint32_t decision;
    uint32_t budget_us;
    char     reason[200];
} bm_decision_t;

typedef struct bm_cutover {
    bm_hdr_t hdr;
    uint32_t push_id;
    uint32_t handoff_us;        /* QUIESCE sent .. reply received */
    uint32_t ocbs;              /* connections that moved */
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
} bm_quiesce_t;

typedef struct bm_quiesce_reply {
    int32_t  status;
    uint32_t hold_us;           /* time the outgoing held its clients */
    uint32_t ocbs;
} bm_quiesce_reply_t;

typedef struct bm_state {
    bm_hdr_t hdr;
    int32_t  from_pid;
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
} bm_push_t;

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

typedef struct bm_list_entry {
    char     path[BATON_MAX_PATH];
    char     driver[32];
    char     version[32];
    int32_t  pid;
    uint32_t role;              /* LIST_* */
} bm_list_entry_t;

enum { LIST_OWNER = 1, LIST_STANDBY, LIST_INCOMING, LIST_RELAY };

typedef struct bm_list_reply {
    int32_t         status;
    uint32_t        n;
    bm_list_entry_t e[16];
} bm_list_reply_t;

#endif /* BATON_PROTO_H */
