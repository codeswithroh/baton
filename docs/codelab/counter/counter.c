/*
 * counter: a resource manager on /dev/counter that a newer build can take
 * over while it runs, keeping its count. The complete program behind
 * docs/codelab/live-upgrade-a-resource-manager.md; every C snippet in the
 * codelab is copied from this file (docs/codelab/check.sh checks that).
 *
 *   ./counter &                  build 1 serves /dev/counter
 *   ./counter --takeover PID &   build 2 takes the count and the path from PID
 *
 * Build: qcc -Vgcc_ntoaarch64le -Wall -Wextra -Werror counter.c -o counter
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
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
    if (ocb->offset > 0) {                /* one line per open, then EOF */
        MsgReply(ctp->rcvid, 0, NULL, 0);
        return _RESMGR_NOREPLY;
    }
    char line[32];
    int n = snprintf(line, sizeof line, "%u (pid %d)\n", ++count, getpid());
    if ((size_t)n > msg->i.nbytes)
        n = (int)msg->i.nbytes;
    ocb->offset += n;
    MsgReply(ctp->rcvid, n, line, n);
    return _RESMGR_NOREPLY;
}

static int attach_path(void)
{
    path_id = resmgr_attach(dpp, &rattr, "/dev/counter", _FTYPE_ANY,
                            0, &cf, &io, &attr);
    return path_id < 0 ? -1 : 0;
}

#define MSG_HANDOFF 0x5B00          /* above _IO_MAX: not an I/O message */
#define MSG_REQUEST 0x5B01          /* "give me your state", new -> old */

typedef struct { uint16_t type, sub; pid_t from; unsigned count; } handoff_t;
typedef struct { uint16_t type, sub; pid_t newpid; } request_t;

static int on_handoff(message_context_t *ctp, int code, unsigned flags, void *h)
{
    (void)code; (void)flags; (void)h;
    handoff_t m;
    MsgRead(ctp->rcvid, &m, sizeof m, 0);
    count = m.count;                     /* take the state */
    int rc = attach_path();              /* then take the path: newest wins */
    MsgReply(ctp->rcvid, rc, NULL, 0);
    printf("pid %d took over from pid %d at %u\n", getpid(), m.from, count);
    return 0;
}

/* old build, handling "give me your state" from the new build */
static int on_request(message_context_t *ctp, int code, unsigned flags, void *h)
{
    (void)code; (void)flags; (void)h;
    request_t req;
    MsgRead(ctp->rcvid, &req, sizeof req, 0);
    char peer[32];
    snprintf(peer, sizeof peer, "counter.%d", req.newpid);
    int coid = name_open(peer, 0);
    if (coid == -1) {
        MsgError(ctp->rcvid, errno);
        return 0;
    }
    handoff_t m = { MSG_HANDOFF, 0, getpid(), count };
    int rc = MsgSend(coid, &m, sizeof m, NULL, 0);    /* new build attaches */
    name_close(coid);
    if (rc == 0) {
        resmgr_detach(dpp, path_id, _RESMGR_DETACH_PATHNAME);   /* step aside */
        printf("pid %d handed %u to pid %d; serving open fds only\n",
               getpid(), count, req.newpid);
    }
    MsgReply(ctp->rcvid, rc, NULL, 0);
    return 0;
}

/* new build: ask the old build for its state. Runs in its own thread, so the
 * main thread is free to receive the MSG_HANDOFF that the old build sends
 * back while this MsgSend() is still blocked. Only the new build ever waits
 * on the old one's reply; the old build's MsgSend() goes to a thread that is
 * already receiving, so neither can deadlock. */
static void *request_state(void *arg)
{
    pid_t old = (pid_t)(intptr_t)arg;
    char peer[32];
    snprintf(peer, sizeof peer, "counter.%d", old);
    int coid = name_open(peer, 0);
    if (coid == -1) {
        fprintf(stderr, "counter: name_open(%s): %s\n", peer, strerror(errno));
        exit(1);
    }
    request_t req = { MSG_REQUEST, 0, getpid() };
    if (MsgSend(coid, &req, sizeof req, NULL, 0) != 0) {
        fprintf(stderr, "counter: takeover from pid %d failed: %s\n",
                old, strerror(errno));
        exit(1);
    }
    name_close(coid);
    return NULL;
}

int main(int argc, char **argv)
{
    pid_t old = 0;
    if (argc == 3 && strcmp(argv[1], "--takeover") == 0)
        old = (pid_t)atoi(argv[2]);
    else if (argc != 1) {
        fprintf(stderr, "usage: %s [--takeover PID]\n", argv[0]);
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);

    dpp = dispatch_create();
    if (!dpp) {
        perror("dispatch_create");
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &io);
    io.read = io_read;
    iofunc_attr_init(&attr, S_IFCHR | 0444, NULL, NULL);

    char me[32];
    snprintf(me, sizeof me, "counter.%d", getpid());
    if (!name_attach(dpp, me, 0)) {
        perror("name_attach");
        return 1;
    }
    if (message_attach(dpp, NULL, MSG_HANDOFF, MSG_HANDOFF, on_handoff, NULL) == -1 ||
        message_attach(dpp, NULL, MSG_REQUEST, MSG_REQUEST, on_request, NULL) == -1) {
        perror("message_attach");
        return 1;
    }

    if (old == 0 && attach_path() == -1) {     /* build 1 owns the path now */
        perror("resmgr_attach");
        return 1;
    }
    if (old != 0) {                            /* build 2 asks for it */
        pthread_t t;
        pthread_create(&t, NULL, request_state, (void *)(intptr_t)old);
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if (dispatch_block(ctp) == NULL)
            continue;
        dispatch_handler(ctp);
    }
}
