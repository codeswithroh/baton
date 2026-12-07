/*
 * plant: the physical world for the demo. Simulates a cart-pole at 4 kHz and
 * exposes it as device registers in shared memory, exactly where a board
 * would expose MMIO:
 *
 *   /baton_plant + 0x00   pole 0 IMU block   (see drivers/imu/imu.h)
 *   /baton_plant + 0x40   pole 0 motor block (see drivers/motor/motor.h)
 *   /baton_plant + 0x80   pole 1 IMU block   (with -n 2)
 *   /baton_plant + 0xC0   pole 1 motor block
 *
 * The drivers map this object the same way they would map_device_memory()
 * real registers, so nothing above the driver knows it is simulated.
 *
 * usage: plant [-t HOST:PORT] [-l LISTEN_PORT] [-r HZ] [-g SECONDS] [-n POLES]
 *   -n  independent cart-poles, 1 or 2 (default 1); each has its own
 *       register blocks, 0x80 bytes apart
 *   -r  physics update rate (default 1000, 4 integration sub-steps each)
 *   -g  a wind gust every SECONDS (alternating direction), so the control
 *       loop, and therefore any shadowed driver, sees realistic large commands
 *   -t  send the pendulum pose as UDP JSON lines (dashboard)
 *   -l  accept "nudge <rad/s>" (pole 0), "nudge1 <rad/s>" (pole 1) and
 *       "reset" (every pole) on this UDP port; SIGUSR1 also resets every
 *       pole (for scripts on the target, e.g. chaos.sh after a fall)
 *
 * For scripts it keeps /dev/shmem/plant.stat (pole 0) and plant1.stat
 * (pole 1) current:
 *   fallen angle_rad cart_m worst_angle_rad falls
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/socket.h>

#include "../../sim/model.h"
#include "../../drivers/imu/imu.h"
#include "../../drivers/motor/motor.h"

#define SHM_NAME   "/baton_plant"
#define IMU_BASE   0x00
#define MOTOR_BASE 0x40
#define POLE_STRIDE 0x80
#define MAX_POLES  2

/* each pole starts leaning a different way, so the two loops' traffic differs */
static const cartpole_t start_pose[MAX_POLES] = { { 0, 0, 0.05, 0 }, { 0, 0, -0.04, 0 } };

static volatile uint32_t *regs;
static pthread_mutex_t pose_lock = PTHREAD_MUTEX_INITIALIZER;
static cartpole_t pole[MAX_POLES];
static double pending_nudge[MAX_POLES];
static int pending_reset;
static volatile sig_atomic_t signalled_reset;

static void on_usr1(int sig)
{
    (void)sig;
    signalled_reset = 1;
}

static volatile uint32_t *pole_regs(int k, uint32_t base)
{
    return regs + (k * POLE_STRIDE + base) / 4;
}

static void publish(int k, uint32_t *seq, const cartpole_t *c)
{
    imu_publish(pole_regs(k, IMU_BASE), ++*seq, (int32_t)lrint(c->th * 1e6),
                (int32_t)lrint(c->thd * 1e6), (int32_t)lrint(c->x * 1e6),
                (int32_t)lrint(c->xd * 1e6));
}

static void *commands(void *arg)
{
    int port = *(int *)arg;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) {
        perror("plant: command socket");
        return NULL;
    }
    char buf[64];
    for (;;) {
        ssize_t n = recv(s, buf, sizeof buf - 1, 0);
        if (n <= 0)
            continue;
        buf[n] = 0;
        pthread_mutex_lock(&pose_lock);
        if (!strncmp(buf, "nudge1", 6))
            pending_nudge[1] += strtod(buf + 6, NULL);
        else if (!strncmp(buf, "nudge", 5))
            pending_nudge[0] += strtod(buf + 5, NULL);
        else if (!strncmp(buf, "reset", 5))
            pending_reset = 1;
        pthread_mutex_unlock(&pose_lock);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int udp = -1, listen_port = 0, opt, npoles = 1;
    long period_ns = 1000000;
    double gust_s = 0;
    struct sockaddr_in to;
    while ((opt = getopt(argc, argv, "t:l:r:g:n:")) != -1) {
        if (opt == 't') {
            char host[64];
            strncpy(host, optarg, sizeof host - 1);
            host[sizeof host - 1] = 0;
            char *c = strchr(host, ':');
            if (!c)
                continue;
            *c = 0;
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET;
            to.sin_port = htons((uint16_t)atoi(c + 1));
            if (inet_pton(AF_INET, host, &to.sin_addr) == 1)
                udp = socket(AF_INET, SOCK_DGRAM, 0);
        } else if (opt == 'l') {
            listen_port = atoi(optarg);
        } else if (opt == 'r' && atoi(optarg) >= 10 && atoi(optarg) <= 10000) {
            period_ns = 1000000000L / atoi(optarg);
        } else if (opt == 'g') {
            gust_s = atof(optarg);
        } else if (opt == 'n') {
            npoles = atoi(optarg);
            if (npoles < 1 || npoles > MAX_POLES) {
                fprintf(stderr, "plant: -n must be 1 or %d\n", MAX_POLES);
                return 1;
            }
        }
    }

    shm_unlink(SHM_NAME);
    int fd = shm_open(SHM_NAME, O_RDWR | O_CREAT, 0666);
    if (fd < 0 || ftruncate(fd, 4096) < 0) {
        perror("plant: shm");
        return 1;
    }
    regs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (regs == MAP_FAILED) {
        perror("plant: mmap");
        return 1;
    }
    memset((void *)regs, 0, 4096);
    for (int k = 0; k < npoles; k++) {
        pole[k] = start_pose[k];
        pole_regs(k, MOTOR_BASE)[MOTOR_REG_STATUS / 4] = 1;     /* ready */
    }

    signal(SIGUSR1, on_usr1);
    if (listen_port) {
        pthread_t t;
        pthread_create(&t, NULL, commands, &listen_port);
    }

    /* the physical world runs above everything else */
    struct sched_param sp = { .sched_priority = 60 };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, 60, _PULSE_CODE_MINAVAIL, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { { 0, period_ns }, { 0, period_ns } };
    const double dt = period_ns / 4e9;
    timer_settime(tid, 0, &its, NULL);

    uint32_t seq[MAX_POLES] = { 0 };
    uint64_t ticks = 0;
    static const char *stat_name[MAX_POLES] = { "/dev/shmem/plant.stat", "/dev/shmem/plant1.stat" };
    int stat_fd[MAX_POLES];
    double worst_th[MAX_POLES] = { 0 };
    int falls[MAX_POLES] = { 0 }, was_fallen[MAX_POLES] = { 0 };
    for (int k = 0; k < npoles; k++) {
        stat_fd[k] = open(stat_name[k], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        publish(k, &seq[k], &pole[k]);
    }
    printf("plant: %d cart-pole(s) running; registers in %s\n", npoles, SHM_NAME);
    fflush(stdout);

    const uint64_t report_every = (uint64_t)(20000000 / period_ns + 1);
    for (;;) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) < 0)
            continue;
        ticks++;

        pthread_mutex_lock(&pose_lock);
        int reset = pending_reset || signalled_reset;
        pending_reset = 0;
        signalled_reset = 0;
        pthread_mutex_unlock(&pose_lock);

        for (int k = 0; k < npoles; k++) {
            volatile uint32_t *mot = pole_regs(k, MOTOR_BASE);
            int on = mot[MOTOR_REG_CTRL / 4] & 1;
            double f = on ? (int32_t)mot[MOTOR_REG_FORCE / 4] / 1000.0 : 0.0;

            pthread_mutex_lock(&pose_lock);
            cartpole_t *c = &pole[k];
            if (reset)
                *c = start_pose[k];
            if (gust_s > 0 && on) {
                /* pole 1's gusts come half a period after pole 0's */
                uint64_t every = (uint64_t)(gust_s * 1e9 / period_ns);
                uint64_t t = ticks + (uint64_t)k * (every / 2);
                if (every && t % every == 0)
                    pending_nudge[k] += ((t / every) & 1) ? 0.5 : -0.5;
            }
            c->thd += pending_nudge[k];
            pending_nudge[k] = 0;
            /* until a controller enables the motor, a "hand" holds the pole
             * where it is; it is let go the moment the motor is enabled */
            if (on) {
                for (int i = 0; i < 4; i++)
                    cartpole_step(c, f, dt);
            } else {
                c->xd = c->thd = 0;
            }
            cartpole_t snap = *c;
            pthread_mutex_unlock(&pose_lock);

            publish(k, &seq[k], &snap);

            if (fabs(snap.th) > worst_th[k])
                worst_th[k] = fabs(snap.th);
            if (cartpole_fallen(&snap) && !was_fallen[k])
                falls[k]++;
            was_fallen[k] = cartpole_fallen(&snap);
            if (ticks % report_every != 0)
                continue;
            if (stat_fd[k] >= 0) {
                /* for scripts: fallen angle_rad cart_m worst_angle_rad falls */
                char st[96];
                int n = snprintf(st, sizeof st, "%d %.4f %.4f %.4f %d\n", cartpole_fallen(&snap),
                                 snap.th, snap.x, worst_th[k], falls[k]);
                pwrite(stat_fd[k], st, (size_t)n, 0);
                ftruncate(stat_fd[k], n);
            }
            if (udp >= 0) {
                char line[200];
                int n = snprintf(line, sizeof line,
                                 "{\"src\":\"plant\",\"pole\":%d,\"x\":%.4f,\"th\":%.4f,\"f\":%.3f,"
                                 "\"fallen\":%d}\n",
                                 k, snap.x, snap.th, f, cartpole_fallen(&snap));
                sendto(udp, line, (size_t)n, 0, (struct sockaddr *)&to, sizeof to);
            }
        }
    }
}
