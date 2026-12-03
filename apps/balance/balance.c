/*
 * balance: the client application. A 1 kHz control loop that reads
 * /dev/imu0 and commands /dev/motor0, and counts its own missed deadlines.
 * It knows nothing about Baton: it opens both devices once at start and
 * keeps the same file descriptors through every upgrade and rollback.
 *
 * A cycle is "on time" when its motor command has been accepted before the
 * next cycle is due. Every count printed or sent is about this program.
 *
 * usage: balance [-t HOST:PORT] [-n SECONDS] [-p PRIORITY] [-r HZ]
 *   -r  loop rate (default 1000); lower it on slow emulated targets
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <devctl.h>
#include <netinet/in.h>
#include <sys/neutrino.h>
#include <sys/socket.h>
#include <sys/syspage.h>

#include "../../sim/model.h"
#include "../../drivers/imu/imu.h"
#include "../../drivers/motor/motor.h"

static long PERIOD_US = 1000;

static volatile sig_atomic_t stop;
static void on_signal(int s) { (void)s; stop = 1; }

int main(int argc, char **argv)
{
    int udp = -1, opt, prio = 50;
    long seconds = 0;
    struct sockaddr_in to;
    while ((opt = getopt(argc, argv, "t:n:p:r:")) != -1) {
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
        } else if (opt == 'n') {
            seconds = atol(optarg);
        } else if (opt == 'p') {
            prio = atoi(optarg);
        } else if (opt == 'r' && atoi(optarg) >= 10 && atoi(optarg) <= 10000) {
            PERIOD_US = 1000000L / atoi(optarg);
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    int imu = open("/dev/imu0", O_RDONLY);
    int motor = open("/dev/motor0", O_RDWR);
    if (imu < 0 || motor < 0) {
        perror("balance: open /dev/imu0 or /dev/motor0");
        return 1;
    }
    int32_t one = 1;
    int err = devctl(motor, DCMD_MOTOR_ENABLE, &one, sizeof one, NULL);
    if (err != EOK) {
        fprintf(stderr, "balance: enable motor: %s\n", strerror(err));
        return 1;
    }

    struct sched_param sp = { .sched_priority = prio };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, _PULSE_CODE_MINAVAIL, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { { 0, PERIOD_US * 1000 }, { 0, PERIOD_US * 1000 } };
    timer_settime(tid, 0, &its, NULL);

    const uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    const uint64_t period = cps * PERIOD_US / 1000000ull;
    uint64_t cycles = 0, misses = 0, io_errors = 0, last_report = 0;
    uint64_t imu_err = 0, motor_err = 0;
    int last_errno = 0;
    uint64_t release = 0;
    int32_t force = 0;

    printf("balance: running at %ld Hz, priority %d\n", 1000000L / PERIOD_US, prio);
    fflush(stdout);

    while (!stop) {
        struct _pulse p;
        if (MsgReceivePulse(chid, &p, sizeof p, NULL) < 0)
            continue;
        uint64_t now = ClockCycles();
        release = release ? release + period : now;
        if (now > release + period)     /* we fell a whole period behind */
            release = now;

        imu_sample_t s;
        if (read(imu, &s, sizeof s) == (ssize_t)sizeof s) {
            force = balance_law(s.pos_um, s.vel_um_s, s.angle_urad, s.angvel_urad_s);
            if (write(motor, &force, sizeof force) != (ssize_t)sizeof force) {
                io_errors++;
                motor_err++;
                last_errno = errno;
            }
        } else {
            io_errors++;
            imu_err++;
            last_errno = errno;
        }
        cycles++;
        if (ClockCycles() > release + period)
            misses++;

        if (udp >= 0 && cycles - last_report >= (uint64_t)(20000 / PERIOD_US + 1)) {
            last_report = cycles;
            char line[200];
            int n = snprintf(line, sizeof line,
                             "{\"src\":\"balance\",\"cycles\":%llu,\"misses\":%llu,\"errors\":%llu,"
                             "\"imu_err\":%llu,\"motor_err\":%llu,\"errno\":%d,\"force_mN\":%d}\n",
                             (unsigned long long)cycles, (unsigned long long)misses,
                             (unsigned long long)io_errors, (unsigned long long)imu_err,
                             (unsigned long long)motor_err, last_errno, force);
            sendto(udp, line, (size_t)n, 0, (struct sockaddr *)&to, sizeof to);
        }
        if (seconds && cycles >= (uint64_t)seconds * (1000000 / PERIOD_US))
            break;
    }

    int32_t zero = 0;
    devctl(motor, DCMD_MOTOR_ENABLE, &zero, sizeof zero, NULL);
    printf("balance: %llu cycles, %llu late, %llu I/O errors\n",
           (unsigned long long)cycles, (unsigned long long)misses, (unsigned long long)io_errors);
    return 0;
}
