// SPDX-License-Identifier: GPL-2.0
/*
 * sbtest - cac test chuc nang cho sbpipe.
 *   ./sbtest <ten_test> [-c capacity]
 * Moi test in tung buoc kiem tra ("ok:" / "FAIL:") va tra ve 0 neu dat, 1 neu khong dat.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/syscall.h>

static const char *DEV0 = "/dev/sbpipe0";
static const char *DEV1 = "/dev/sbpipe1";
static size_t CAP = 4096;

#define EXPECT(cond, ...) do {                                  \
        bool c_ = (cond);                                       \
        printf(c_ ? "  ok:   " : "  FAIL: ");                   \
        printf(__VA_ARGS__);                                    \
        printf("\n");                                           \
        fflush(stdout);                                         \
        if (!c_)                                                \
            return 1;                                           \
    } while (0)

/* ---------- tien ich ---------- */

static int xopen(const char *path, int flags)
{
    int fd = open(path, flags);

    if (fd < 0) {
        printf("  FAIL: open(%s): %s\n", path, strerror(errno));
        exit(1);
    }
    return fd;
}

static double now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void msleep(int ms)
{
    usleep(ms * 1000);
}

/* trang thai cua mot thread trong /proc (S = dang ngu, R = dang chay) */
static char task_state(pid_t tid)
{
    char path[64], line[512], *p;
    FILE *f;

    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    f = fopen(path, "r");
    if (!f)
        return '?';
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return '?';
    }
    fclose(f);
    p = strrchr(line, ')');
    return (p && p[1] && p[2]) ? p[2] : '?';
}

/* doc het du lieu con lai; khong co ai ghi nen read() tra ve 0 khi rong */
static size_t drain(const char *path)
{
    int fd = xopen(path, O_RDONLY | O_NONBLOCK);
    char b[4096];
    size_t total = 0;
    ssize_t r;

    while ((r = read(fd, b, sizeof(b))) > 0)
        total += r;
    close(fd);
    return total;
}

/* ghi khong chan cho den khi day; tra ve so byte da ghi */
static size_t fill_nb(int fd)
{
    char b[1000];
    size_t total = 0;
    ssize_t r;
    int fl = fcntl(fd, F_GETFL);

    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    memset(b, 'F', sizeof(b));
    while ((r = write(fd, b, sizeof(b))) > 0)
        total += r;
    fcntl(fd, F_SETFL, fl);
    return total;
}

/* doc khong chan toi da max byte vao buf */
static size_t read_all_nb(int fd, char *buf, size_t max)
{
    size_t total = 0;
    ssize_t r;
    int fl = fcntl(fd, F_GETFL);

    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    while (total < max && (r = read(fd, buf + total, max - total)) > 0)
        total += r;
    fcntl(fd, F_SETFL, fl);
    return total;
}

static short poll_now(int fd, short events)
{
    struct pollfd p = { .fd = fd, .events = events };

    if (poll(&p, 1, 0) < 0)
        return -1;
    return p.revents;
}

static const char *pstr(short ev)
{
    static char s[8][64];
    static int k;
    char *b = s[k++ & 7];

    b[0] = 0;
    if (ev & POLLIN)
        strcat(b, "IN|");
    if (ev & POLLOUT)
        strcat(b, "OUT|");
    if (ev & POLLHUP)
        strcat(b, "HUP|");
    if (ev & POLLERR)
        strcat(b, "ERR|");
    if (b[0])
        b[strlen(b) - 1] = 0;
    else
        strcpy(b, "0");
    return b;
}

/* ---------- thao tac chay trong thread rieng (de quan sat viec ngu) ---------- */

enum op_kind { OP_READ, OP_WRITE, OP_POLL };

struct op {
    enum op_kind kind;
    int fd;
    char *buf;
    size_t len;
    short events;
    int timeout;
    ssize_t ret;
    int err;
    pid_t tid;
    int done;
    double t_end;
    pthread_t th;
};

static void *op_main(void *arg)
{
    struct op *o = arg;
    struct pollfd p;
    ssize_t r;

    __atomic_store_n(&o->tid, (pid_t)syscall(SYS_gettid), __ATOMIC_SEQ_CST);
    if (o->kind == OP_READ) {
        r = read(o->fd, o->buf, o->len);
    } else if (o->kind == OP_WRITE) {
        r = write(o->fd, o->buf, o->len);
    } else {
        p.fd = o->fd;
        p.events = o->events;
        p.revents = 0;
        r = poll(&p, 1, o->timeout);
        if (r > 0)
            r = p.revents;
    }
    o->err = errno;
    o->ret = r;
    o->t_end = now_ms();
    __atomic_store_n(&o->done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static void op_start(struct op *o)
{
    o->done = 0;
    o->tid = 0;
    o->err = 0;
    pthread_create(&o->th, NULL, op_main, o);
    while (!__atomic_load_n(&o->tid, __ATOMIC_SEQ_CST))
        usleep(100);
}

static bool op_done(struct op *o)
{
    return __atomic_load_n(&o->done, __ATOMIC_SEQ_CST);
}

/* cho thao tac xong trong toi da ms mili giay */
static bool op_wait(struct op *o, int ms)
{
    double end = now_ms() + ms;

    while (!op_done(o)) {
        if (now_ms() > end)
            return false;
        usleep(200);
    }
    pthread_join(o->th, NULL);
    return true;
}

/* thread da vao read/write va dang ngu trong kernel? */
static bool op_sleeping(struct op *o)
{
    return !op_done(o) && task_state(o->tid) == 'S';
}

/* ---------- T02: capacity ---------- */

static int t_capacity(void)
{
    const char *devs[2] = { DEV0, DEV1 };
    char path[] = "/sys/module/sbpipe/parameters/capacity";
    unsigned long param = 0;
    FILE *f = fopen(path, "r");
    int i;

    if (f) {
        if (fscanf(f, "%lu", &param) != 1)
            param = 0;
        fclose(f);
    }
    EXPECT(param == CAP, "%s = %lu (mong doi %zu)", path, param, CAP);

    for (i = 0; i < 2; i++) {
        int fd;
        size_t n, d;
        int e;

        drain(devs[i]);
        fd = xopen(devs[i], O_WRONLY | O_NONBLOCK);
        n = fill_nb(fd);
        errno = 0;
        e = (write(fd, "x", 1) < 0) ? errno : 0;
        close(fd);
        EXPECT(n == CAP && e == EAGAIN,
               "%s: ghi khong chan duoc %zu byte thi day, ghi them 1 byte -> %s",
               devs[i], n, e ? strerror(e) : "thanh cong");
        d = drain(devs[i]);
        EXPECT(d == CAP, "%s: doc lai duoc %zu byte", devs[i], d);
    }
    return 0;
}

/* ---------- T03: hai thiet bi doc lap ---------- */

static int t_independent(void)
{
    int w0, r0, x1, r1;
    char b[64];
    struct op o = { 0 };
    char rbuf[16];
    size_t n;
    ssize_t r;

    drain(DEV0);
    drain(DEV1);
    w0 = xopen(DEV0, O_WRONLY | O_NONBLOCK);
    r0 = xopen(DEV0, O_RDONLY | O_NONBLOCK);
    x1 = xopen(DEV1, O_RDWR | O_NONBLOCK);
    r1 = xopen(DEV1, O_RDONLY);

    r = write(w0, "sbpipe0-data", 12);
    EXPECT(r == 12, "ghi 12 byte vao sbpipe0 -> %zd", r);
    errno = 0;
    r = read(x1, b, sizeof(b));
    EXPECT(r < 0 && errno == EAGAIN,
           "sbpipe1 van rong (read khong chan -> %s)", r < 0 ? strerror(errno) : "co du lieu");

    n = fill_nb(w0);
    EXPECT(poll_now(w0, POLLIN | POLLOUT) == POLLIN, "ghi tiep cho day sbpipe0 (them %zu byte, poll = IN)", n);
    r = write(x1, "y", 1);
    EXPECT(r == 1, "sbpipe0 day nhung ghi 1 byte vao sbpipe1 van thanh cong ngay (%zd)", r);
    r = read(x1, b, 1);
    EXPECT(r == 1 && b[0] == 'y', "doc lai dung byte 'y' tu sbpipe1");

    /* reader ngu tren sbpipe1, moi hoat dong tren sbpipe0 khong duoc danh thuc no */
    o.kind = OP_READ;
    o.fd = r1;
    o.buf = rbuf;
    o.len = sizeof(rbuf);
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "read() tren sbpipe1 rong dang ngu (state=%c)", task_state(o.tid));
    n = read_all_nb(r0, (char[8192]){0}, 8192);
    r = write(w0, "zzz", 3);
    msleep(300);
    EXPECT(op_sleeping(&o),
           "sau khi doc %zu byte va ghi 3 byte tren sbpipe0, reader sbpipe1 van ngu", n);
    r = write(x1, "s1", 2);
    EXPECT(op_wait(&o, 2000) && o.ret == 2 && !memcmp(rbuf, "s1", 2),
           "ghi 's1' vao sbpipe1 -> reader sbpipe1 thuc day, nhan %zd byte", o.ret);
    close(w0);
    close(r0);
    close(x1);
    close(r1);
    drain(DEV0);
    drain(DEV1);
    return 0;
}

/* ---------- T04: stream_open -> ESPIPE ---------- */

static int t_espipe(void)
{
    int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
    char c;
    off_t o;

    errno = 0;
    o = lseek(fd, 0, SEEK_SET);
    EXPECT(o == -1 && errno == ESPIPE, "lseek(fd, 0, SEEK_SET) = %ld, errno = %s", (long)o, strerror(errno));
    errno = 0;
    o = lseek(fd, 10, SEEK_CUR);
    EXPECT(o == -1 && errno == ESPIPE, "lseek(fd, 10, SEEK_CUR) = %ld, errno = %s", (long)o, strerror(errno));
    errno = 0;
    o = lseek(fd, 0, SEEK_END);
    EXPECT(o == -1 && errno == ESPIPE, "lseek(fd, 0, SEEK_END) = %ld, errno = %s", (long)o, strerror(errno));
    errno = 0;
    EXPECT(pwrite(fd, "a", 1, 0) == -1 && errno == ESPIPE, "pwrite(..., offset 0) -> %s", strerror(errno));
    errno = 0;
    EXPECT(pread(fd, &c, 1, 0) == -1 && errno == ESPIPE, "pread(..., offset 0) -> %s", strerror(errno));
    close(fd);
    return 0;
}

/* ---------- T05: read() khi co du lieu ---------- */

static int t_read_fifo(void)
{
    int fd;
    char b[128];
    ssize_t r;

    drain(DEV0);
    fd = xopen(DEV0, O_RDWR);
    r = write(fd, "ABCDEFGHIJ", 10);
    EXPECT(r == 10, "write(\"ABCDEFGHIJ\") = %zd", r);
    memset(b, 0, sizeof(b));
    r = read(fd, b, 4);
    EXPECT(r == 4 && !memcmp(b, "ABCD", 4), "read(4) = %zd \"%.*s\" (byte cu nhat truoc)", r, (int)(r > 0 ? r : 0), b);
    r = write(fd, "KLM", 3);
    EXPECT(r == 3, "write(\"KLM\") = %zd", r);
    memset(b, 0, sizeof(b));
    r = read(fd, b, 100);
    EXPECT(r == 9 && !memcmp(b, "EFGHIJKLM", 9),
           "read(100) = %zd \"%.*s\" (tra ve toi da so byte dang co)", r, (int)(r > 0 ? r : 0), b);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    errno = 0;
    r = read(fd, b, 1);
    EXPECT(r == -1 && errno == EAGAIN, "doc tiep -> EAGAIN: byte da doc bi xoa khoi buffer");
    close(fd);
    return 0;
}

/* ---------- T06: so sanh voi mo hinh ring buffer, ngau nhien ---------- */

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;

static uint64_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static int t_ring_model(void)
{
    const long OPS = 200000;
    char *model = malloc(CAP), wb[300], rb[300];
    size_t mhead = 0, mcount = 0, total_w = 0;
    long i, nw = 0, nr = 0, neagain = 0;
    int fd;

    drain(DEV0);
    fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
    for (i = 0; i < OPS; i++) {
        size_t len = 1 + rnd() % 300, k;
        ssize_t exp, r;
        short ev, eev;

        if (rnd() & 1) {
            size_t free_ = CAP - mcount;

            for (k = 0; k < len; k++)
                wb[k] = (char)rnd();
            if (len <= 64)
                exp = free_ >= len ? (ssize_t)len : -1;
            else
                exp = free_ > 0 ? (ssize_t)(len < free_ ? len : free_) : -1;
            errno = 0;
            r = write(fd, wb, len);
            if (r != exp || (r < 0 && errno != EAGAIN)) {
                printf("  FAIL: op %ld: write(%zu) khi trong %zu byte = %zd, mong doi %zd\n",
                       i, len, free_, r, exp);
                return 1;
            }
            for (k = 0; r > 0 && k < (size_t)r; k++)
                model[(mhead + mcount + k) % CAP] = wb[k];
            if (r > 0) {
                mcount += r;
                total_w += r;
                nw++;
            } else {
                neagain++;
            }
        } else {
            exp = mcount ? (ssize_t)(len < mcount ? len : mcount) : -1;
            errno = 0;
            r = read(fd, rb, len);
            if (r != exp || (r < 0 && errno != EAGAIN)) {
                printf("  FAIL: op %ld: read(%zu) khi co %zu byte = %zd, mong doi %zd\n",
                       i, len, mcount, r, exp);
                return 1;
            }
            for (k = 0; r > 0 && k < (size_t)r; k++) {
                if (rb[k] != model[(mhead + k) % CAP]) {
                    printf("  FAIL: op %ld: byte %zu doc ra khac mo hinh\n", i, k);
                    return 1;
                }
            }
            if (r > 0) {
                mhead = (mhead + r) % CAP;
                mcount -= r;
                nr++;
            } else {
                neagain++;
            }
        }
        ev = poll_now(fd, POLLIN | POLLOUT);
        eev = (mcount > 0 ? POLLIN : 0) | (mcount < CAP ? POLLOUT : 0);
        if (ev != eev) {
            printf("  FAIL: op %ld: poll = %s, mong doi %s (count=%zu)\n", i, pstr(ev), pstr(eev), mcount);
            return 1;
        }
    }
    close(fd);
    drain(DEV0);
    free(model);
    EXPECT(true, "%ld thao tac ngau nhien (%ld write, %ld read thanh cong, %ld EAGAIN dung du doan)",
           OPS, nw, nr, neagain);
    EXPECT(true, "tong %zu byte da ghi = %.0f vong ring buffer; noi dung, gia tri tra ve, poll deu khop mo hinh",
           total_w, (double)total_w / CAP);
    return 0;
}

/* ---------- T07: read() ngu khi rong va con writer ---------- */

static int t_read_block(void)
{
    int w, r;
    char b[100];
    struct op o = { .kind = OP_READ, .buf = b, .len = sizeof(b) };
    double t0;

    drain(DEV0);
    w = xopen(DEV0, O_WRONLY);
    r = xopen(DEV0, O_RDONLY);
    o.fd = r;
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "buffer rong, con 1 writer: read() chua tra ve sau 300 ms, thread state=%c",
           task_state(o.tid));
    t0 = now_ms();
    EXPECT(write(w, "wake", 4) == 4, "ghi \"wake\" tu tien trinh khac");
    EXPECT(op_wait(&o, 2000) && o.ret == 4 && !memcmp(b, "wake", 4),
           "read() thuc day sau %.1f ms, tra ve %zd byte \"%.4s\"", o.t_end - t0, o.ret, b);
    close(w);
    close(r);
    return 0;
}

/* ---------- T08: read() tra ve 0 khi rong va khong con writer ---------- */

static int t_read_eof(void)
{
    int w, r;
    char b[32];
    struct op o = { .kind = OP_READ, .buf = b, .len = sizeof(b) };
    ssize_t n;
    double t0;

    drain(DEV0);
    r = xopen(DEV0, O_RDONLY);
    t0 = now_ms();
    n = read(r, b, sizeof(b));
    EXPECT(n == 0, "chi co reader (khong ai mo de ghi): read() = %zd ngay (%.1f ms)", n, now_ms() - t0);

    w = xopen(DEV0, O_WRONLY);
    EXPECT(write(w, "tail", 4) == 4, "mo writer, ghi \"tail\" roi dong writer");
    close(w);
    n = read(r, b, sizeof(b));
    EXPECT(n == 4 && !memcmp(b, "tail", 4), "du lieu con lai van doc duoc: read() = %zd \"%.4s\"", n, b);
    n = read(r, b, sizeof(b));
    EXPECT(n == 0, "het du lieu, khong con writer: read() = %zd (EOF)", n);

    w = xopen(DEV0, O_WRONLY);
    o.fd = r;
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "mo lai writer: read() ngu (state=%c)", task_state(o.tid));
    t0 = now_ms();
    close(w);
    EXPECT(op_wait(&o, 2000) && o.ret == 0,
           "dong writer cuoi cung -> read() dang ngu thuc day, tra ve %zd sau %.1f ms", o.ret, o.t_end - t0);
    close(r);
    return 0;
}

/* ---------- T09: write() luu nhieu nhat co the ---------- */

static int t_write_partial(void)
{
    char *a = malloc(CAP), b[1000], *out = malloc(CAP + 16);
    int fd;
    ssize_t r;
    size_t n;
    double t0;

    drain(DEV0);
    memset(a, 'A', CAP);
    memset(b, 'B', sizeof(b));
    fd = xopen(DEV0, O_RDWR);           /* fd chan (blocking) */
    r = write(fd, a, CAP - 100);
    EXPECT(r == (ssize_t)(CAP - 100), "buffer rong: write(%zu) = %zd (luu het)", CAP - 100, r);
    t0 = now_ms();
    r = write(fd, b, sizeof(b));
    EXPECT(r == 100, "con trong 100 byte: write(1000) = %zd sau %.1f ms (luu 100 byte, khong ngu)", r, now_ms() - t0);
    EXPECT(poll_now(fd, POLLIN | POLLOUT) == POLLIN, "buffer day (poll = %s)", pstr(poll_now(fd, POLLIN | POLLOUT)));
    n = read_all_nb(fd, out, CAP + 16);
    EXPECT(n == CAP && !memcmp(out, a, CAP - 100) && !memcmp(out + CAP - 100, b, 100),
           "doc lai %zu byte: %zu 'A' roi 100 'B' dung thu tu", n, CAP - 100);
    close(fd);
    free(a);
    free(out);
    return 0;
}

/* ---------- T10: write() ngu khi day ---------- */

static int t_write_block(void)
{
    int w, r;
    char *out = malloc(CAP + 16);
    struct op o = { .kind = OP_WRITE, .buf = "0123456789", .len = 10 };
    size_t n;
    double t0;

    drain(DEV0);
    w = xopen(DEV0, O_WRONLY);
    r = xopen(DEV0, O_RDONLY);
    n = fill_nb(w);
    EXPECT(n == CAP, "ghi day buffer (%zu byte)", n);
    o.fd = w;
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "buffer day: write(10) chua tra ve sau 300 ms, state=%c", task_state(o.tid));
    t0 = now_ms();
    EXPECT(read(r, out, 10) == 10, "tien trinh khac doc 10 byte");
    EXPECT(op_wait(&o, 2000) && o.ret == 10, "write() thuc day sau %.1f ms, tra ve %zd", o.t_end - t0, o.ret);
    n = read_all_nb(r, out, CAP + 16);
    EXPECT(n == CAP && !memcmp(out + CAP - 10, "0123456789", 10), "10 byte moi nam cuoi buffer");
    close(w);
    close(r);
    free(out);
    return 0;
}

/* ---------- T11: write() <= 64 byte luu tron mot lan ---------- */

static int t_atomic64(void)
{
    char *pad = malloc(CAP), x[65], *out = malloc(CAP + 16), tmp[64];
    int fd, w;
    ssize_t r;
    size_t n, i;
    struct op o = { .kind = OP_WRITE, .buf = x, .len = 64 };

    memset(pad, 'p', CAP);
    memset(x, 'X', sizeof(x));

    drain(DEV0);
    fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
    EXPECT(write(fd, pad, CAP - 30) == (ssize_t)(CAP - 30), "con trong 30 byte");
    errno = 0;
    r = write(fd, x, 64);
    EXPECT(r == -1 && errno == EAGAIN, "write(64) khong chan -> %s (khong ghi mot phan)", r < 0 ? strerror(errno) : "ghi mot phan");
    errno = 0;
    r = write(fd, x, 31);
    EXPECT(r == -1 && errno == EAGAIN, "write(31) khong chan -> %s", r < 0 ? strerror(errno) : "ghi mot phan");
    r = write(fd, x, 65);
    EXPECT(r == 30, "write(65) (> 64 byte) = %zd: duoc phep ghi mot phan", r);
    n = read_all_nb(fd, out, CAP + 16);
    EXPECT(n == CAP, "buffer chi tang dung 30 byte (doc lai %zu)", n);

    /* che do chan: write(64) phai cho du 64 byte trong roi moi ghi */
    w = xopen(DEV0, O_WRONLY);
    EXPECT(write(fd, pad, CAP - 30) == (ssize_t)(CAP - 30), "lai de trong 30 byte, writer chan goi write(64)");
    o.fd = w;
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "write(64) ngu (state=%c)", task_state(o.tid));
    EXPECT(read(fd, tmp, 20) == 20, "doc 20 byte -> trong 50");
    msleep(300);
    EXPECT(op_sleeping(&o), "trong 50 < 64: write(64) van ngu, khong ghi mot phan");
    EXPECT(read(fd, tmp, 14) == 14, "doc them 14 byte -> trong 64");
    EXPECT(op_wait(&o, 2000) && o.ret == 64, "write(64) tra ve %zd", o.ret);
    n = read_all_nb(fd, out, CAP + 16);
    for (i = 0; i < 64 && out[n - 64 + i] == 'X'; i++)
        ;
    EXPECT(n == CAP && i == 64 && out[n - 65] == 'p', "64 byte 'X' nam lien nhau o cuoi buffer");

    /* bien: dung 64 byte trong */
    EXPECT(write(fd, pad, CAP - 64) == (ssize_t)(CAP - 64), "de trong dung 64 byte");
    r = write(fd, x, 64);
    EXPECT(r == 64, "write(64) khong chan = %zd", r);
    drain(DEV0);
    close(w);
    close(fd);
    free(pad);
    free(out);
    return 0;
}

/* ---------- T12: O_NONBLOCK ---------- */

static int t_nonblock(void)
{
    int r, w, wb;
    char b[1000];
    ssize_t n;
    double t0;

    drain(DEV0);
    r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
    w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
    t0 = now_ms();
    errno = 0;
    n = read(r, b, 10);
    EXPECT(n == -1 && errno == EAGAIN, "rong, con writer: read() = %zd, errno=%s (%.2f ms)", n, strerror(errno), now_ms() - t0);
    fill_nb(w);
    t0 = now_ms();
    errno = 0;
    n = write(w, "x", 1);
    EXPECT(n == -1 && errno == EAGAIN, "day: write(1) = %zd, errno=%s (%.2f ms)", n, strerror(errno), now_ms() - t0);
    errno = 0;
    n = write(w, b, sizeof(b));
    EXPECT(n == -1 && errno == EAGAIN, "day: write(1000) = %zd, errno=%s", n, strerror(errno));

    /* O_NONBLOCK dat bang fcntl sau khi mo cung co tac dung */
    wb = xopen(DEV0, O_WRONLY);
    fcntl(wb, F_SETFL, O_NONBLOCK);
    errno = 0;
    n = write(wb, "x", 1);
    EXPECT(n == -1 && errno == EAGAIN, "fd mo chan, fcntl(F_SETFL, O_NONBLOCK): write = %s", strerror(errno));
    close(wb);
    drain(DEV0);
    close(r);
    close(w);
    return 0;
}

/* ---------- T13: tin hieu khi dang ngu ---------- */

static volatile int sig_hits;

static void on_sig(int s)
{
    (void)s;
    sig_hits++;
}

static void set_handler(bool restart)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sa.sa_flags = restart ? SA_RESTART : 0;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
}

static int t_signal(void)
{
    int w, r;
    char b[16], *out = malloc(CAP + 16);
    struct op o = { 0 };
    size_t n;

    drain(DEV0);
    w = xopen(DEV0, O_WRONLY);
    r = xopen(DEV0, O_RDONLY);

    /* (a) read, handler khong SA_RESTART -> EINTR */
    set_handler(false);
    sig_hits = 0;
    o = (struct op){ .kind = OP_READ, .fd = r, .buf = b, .len = sizeof(b) };
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "read() ngu tren buffer rong");
    pthread_kill(o.th, SIGUSR1);
    EXPECT(op_wait(&o, 2000) && o.ret == -1 && o.err == EINTR && sig_hits == 1,
           "SIGUSR1 (khong SA_RESTART): read() = %zd, errno=%s", o.ret, strerror(o.err));

    /* (b) read, SA_RESTART -> kernel tra -ERESTARTSYS nen syscall tu chay lai */
    set_handler(true);
    sig_hits = 0;
    o = (struct op){ .kind = OP_READ, .fd = r, .buf = b, .len = sizeof(b) };
    op_start(&o);
    msleep(300);
    pthread_kill(o.th, SIGUSR1);
    msleep(300);
    EXPECT(sig_hits == 1 && op_sleeping(&o),
           "SIGUSR1 (SA_RESTART): handler da chay, read() tu khoi dong lai va tiep tuc ngu");
    EXPECT(write(w, "ok", 2) == 2 && op_wait(&o, 2000) && o.ret == 2,
           "ghi \"ok\" -> read() tra ve %zd: driver tra -ERESTARTSYS chu khong phai -EINTR", o.ret);

    /* (c) write khi day, khong SA_RESTART -> EINTR, buffer khong doi */
    n = fill_nb(w);
    set_handler(false);
    sig_hits = 0;
    o = (struct op){ .kind = OP_WRITE, .fd = w, .buf = "abc", .len = 3 };
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "write() ngu tren buffer day (%zu byte)", n);
    pthread_kill(o.th, SIGUSR1);
    EXPECT(op_wait(&o, 2000) && o.ret == -1 && o.err == EINTR,
           "SIGUSR1 (khong SA_RESTART): write() = %zd, errno=%s", o.ret, strerror(o.err));

    /* (d) write, SA_RESTART -> chay lai, hoan thanh khi co cho */
    set_handler(true);
    sig_hits = 0;
    o = (struct op){ .kind = OP_WRITE, .fd = w, .buf = "abc", .len = 3 };
    op_start(&o);
    msleep(300);
    pthread_kill(o.th, SIGUSR1);
    msleep(300);
    EXPECT(sig_hits == 1 && op_sleeping(&o), "SIGUSR1 (SA_RESTART): write() tu khoi dong lai va tiep tuc ngu");
    EXPECT(read(r, b, 3) == 3 && op_wait(&o, 2000) && o.ret == 3, "doc 3 byte -> write() tra ve %zd", o.ret);
    n = read_all_nb(r, out, CAP + 16);
    EXPECT(n == CAP && !memcmp(out + CAP - 3, "abc", 3),
           "buffer co dung %zu byte, chi lan write thanh cong duoc luu", n);
    signal(SIGUSR1, SIG_DFL);
    close(w);
    close(r);
    free(out);
    return 0;
}

/* ---------- T14: con tro user khong hop le ---------- */

/* volatile de trinh bien dich (FORTIFY_SOURCE) khong bat loi luc bien dich */
static volatile uintptr_t bad_addr = 8;
#define BADPTR ((void *)bad_addr)

static int t_efault(void)
{
    long pg = sysconf(_SC_PAGESIZE);
    char *m, *edge, b[100];
    int fd;
    ssize_t r;

    m = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(m, 'm', 2 * pg);
    munmap(m + pg, pg);                 /* trang thu hai khong con hop le */
    edge = m + pg;

    drain(DEV0);
    fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
    EXPECT(write(fd, "hello", 5) == 5, "buffer chua \"hello\"");
    errno = 0;
    r = write(fd, BADPTR, 10);
    EXPECT(r == -1 && errno == EFAULT, "write(con tro 0x8, 10) = %zd, errno=%s", r, strerror(errno));
    errno = 0;
    r = write(fd, edge - 10, 40);
    EXPECT(r == -1 && errno == EFAULT, "write(10 byte hop le + 30 byte khong hop le, 40) -> %s", strerror(errno));
    errno = 0;
    r = write(fd, edge - 100, 1000);
    EXPECT(r == -1 && errno == EFAULT, "write(100 byte hop le + 900 khong hop le, 1000) -> %s", strerror(errno));
    errno = 0;
    r = read(fd, BADPTR, 5);
    EXPECT(r == -1 && errno == EFAULT, "read(con tro 0x8, 5) = %zd, errno=%s", r, strerror(errno));
    errno = 0;
    r = read(fd, edge - 2, 5);
    EXPECT(r == -1 && errno == EFAULT, "read(2 byte hop le + 3 khong hop le, 5) -> %s", strerror(errno));
    memset(b, 0, sizeof(b));
    r = read(fd, b, sizeof(b));
    EXPECT(r == 5 && !memcmp(b, "hello", 5), "sau 5 lan loi, buffer van dung \"hello\" (read = %zd \"%.5s\")", r, b);
    errno = 0;
    EXPECT(read(fd, b, 1) == -1 && errno == EAGAIN, "khong co byte rac nao duoc them vao");
    close(fd);
    munmap(m, pg);
    return 0;
}

/* ---------- T15: poll() ---------- */

static int t_poll(void)
{
    int fd, r, w;
    char b[8];
    struct op o = { 0 };
    short ev;
    double t0;

    drain(DEV0);
    fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
    ev = poll_now(fd, POLLIN | POLLOUT);
    EXPECT(ev == POLLOUT, "rong:           poll = %s (khong doc duoc, ghi duoc)", pstr(ev));
    EXPECT(write(fd, "0123456789", 10) == 10, "ghi 10 byte");
    ev = poll_now(fd, POLLIN | POLLOUT);
    EXPECT(ev == (POLLIN | POLLOUT), "10 byte:        poll = %s", pstr(ev));
    fill_nb(fd);
    ev = poll_now(fd, POLLIN | POLLOUT);
    EXPECT(ev == POLLIN, "day:            poll = %s (khong con cho trong)", pstr(ev));
    EXPECT(read(fd, b, 1) == 1, "doc 1 byte");
    ev = poll_now(fd, POLLIN | POLLOUT);
    EXPECT(ev == (POLLIN | POLLOUT), "capacity-1:     poll = %s (con 1 byte trong)", pstr(ev));
    close(fd);
    drain(DEV0);

    /* poll() ngu va duoc danh thuc khi co du lieu */
    r = xopen(DEV0, O_RDONLY);
    w = xopen(DEV0, O_WRONLY);
    o = (struct op){ .kind = OP_POLL, .fd = r, .events = POLLIN, .timeout = 5000 };
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "poll(POLLIN, 5 s) tren buffer rong dang ngu");
    t0 = now_ms();
    EXPECT(write(w, "p", 1) == 1, "ghi 1 byte tu thread khac");
    EXPECT(op_wait(&o, 2000) && o.ret == POLLIN, "ghi 1 byte -> poll tra ve %s sau %.1f ms",
           pstr((short)o.ret), o.t_end - t0);
    EXPECT(read(r, b, 1) == 1, "doc lai byte do");

    /* poll() ngu va duoc danh thuc khi co cho trong */
    fill_nb(w);
    o = (struct op){ .kind = OP_POLL, .fd = w, .events = POLLOUT, .timeout = 5000 };
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "poll(POLLOUT, 5 s) tren buffer day dang ngu");
    t0 = now_ms();
    EXPECT(read(r, b, 1) == 1, "doc 1 byte tu thread khac");
    EXPECT(op_wait(&o, 2000) && o.ret == POLLOUT, "doc 1 byte -> poll tra ve %s sau %.1f ms",
           pstr((short)o.ret), o.t_end - t0);
    close(w);
    drain(DEV0);

    ev = poll_now(r, POLLIN);
    EXPECT(ev == POLLHUP, "rong va khong con writer: poll = %s (read se tra ve 0)", pstr(ev));
    close(r);
    return 0;
}

/* ---------- T16: khong ngu khi giu lock ma phia danh thuc can ---------- */

static int t_nolockhold(void)
{
    int w, r, i;
    char b[64], rb[4][4];
    struct op o = { 0 }, q = { 0 }, rs[4];
    double t0;
    short ev;

    /* (a) writer ngu vi day; reader va poll phai vao duoc ngay */
    drain(DEV0);
    w = xopen(DEV0, O_WRONLY);
    r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
    fill_nb(w);
    o = (struct op){ .kind = OP_WRITE, .fd = w, .buf = "0123456789", .len = 10 };
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "writer ngu tren buffer day");
    q = (struct op){ .kind = OP_READ, .fd = r, .buf = b, .len = 10 };
    t0 = now_ms();
    op_start(&q);
    if (!op_wait(&q, 1000))
        EXPECT(false, "read(10) bi chan qua 1000 ms trong khi writer ngu: lock khong duoc nha");
    EXPECT(q.ret == 10,
           "trong khi writer ngu, read(10) cua tien trinh khac xong sau %.2f ms (lock da duoc nha)", q.t_end - t0);
    EXPECT(op_wait(&o, 2000) && o.ret == 10, "writer duoc danh thuc, write() = %zd", o.ret);
    t0 = now_ms();
    ev = poll_now(r, POLLIN | POLLOUT);
    EXPECT(ev == POLLIN && now_ms() - t0 < 100, "poll() tra ve %s ngay (%.2f ms)", pstr(ev), now_ms() - t0);
    close(w);
    close(r);
    drain(DEV0);

    /* (b) reader ngu vi rong; writer phai vao duoc ngay */
    w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
    r = xopen(DEV0, O_RDONLY);
    o = (struct op){ .kind = OP_READ, .fd = r, .buf = b, .len = sizeof(b) };
    op_start(&o);
    msleep(300);
    EXPECT(op_sleeping(&o), "reader ngu tren buffer rong");
    q = (struct op){ .kind = OP_WRITE, .fd = w, .buf = "abc", .len = 3 };
    t0 = now_ms();
    op_start(&q);
    if (!op_wait(&q, 1000))
        EXPECT(false, "write(3) bi chan qua 1000 ms trong khi reader ngu: lock khong duoc nha");
    EXPECT(q.ret == 3, "trong khi reader ngu, write(3) xong sau %.2f ms", q.t_end - t0);
    EXPECT(op_wait(&o, 2000) && o.ret == 3, "reader duoc danh thuc, read() = %zd", o.ret);

    /* (c) 4 reader cung ngu; ghi 4 byte -> ca 4 deu duoc danh thuc, khong mat lan danh thuc */
    for (i = 0; i < 4; i++) {
        rs[i] = (struct op){ .kind = OP_READ, .fd = r, .buf = rb[i], .len = 1 };
        op_start(&rs[i]);
    }
    msleep(300);
    for (i = 0; i < 4; i++)
        EXPECT(op_sleeping(&rs[i]), "reader %d ngu", i);
    t0 = now_ms();
    EXPECT(write(w, "wxyz", 4) == 4, "ghi 4 byte");
    for (i = 0; i < 4; i++)
        EXPECT(op_wait(&rs[i], 2000) && rs[i].ret == 1, "reader %d nhan 1 byte '%c' sau %.1f ms",
               i, rb[i][0], rs[i].t_end - t0);
    close(w);
    close(r);
    drain(DEV0);
    return 0;
}

/* ---------- main ---------- */

struct tcase {
    const char *name;
    int (*fn)(void);
};

static const struct tcase cases[] = {
    { "capacity", t_capacity },
    { "independent", t_independent },
    { "espipe", t_espipe },
    { "read_fifo", t_read_fifo },
    { "ring_model", t_ring_model },
    { "read_block", t_read_block },
    { "read_eof", t_read_eof },
    { "write_partial", t_write_partial },
    { "write_block", t_write_block },
    { "atomic64", t_atomic64 },
    { "nonblock", t_nonblock },
    { "signal", t_signal },
    { "efault", t_efault },
    { "poll", t_poll },
    { "nolockhold", t_nolockhold },
};

int main(int argc, char **argv)
{
    size_t i;
    int opt;

    setvbuf(stdout, NULL, _IOLBF, 0);
    while ((opt = getopt(argc, argv, "c:")) != -1) {
        if (opt == 'c')
            CAP = strtoul(optarg, NULL, 0);
    }
    if (optind >= argc) {
        fprintf(stderr, "dung: %s [-c capacity] <test>\n", argv[0]);
        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
            fprintf(stderr, "  %s\n", cases[i].name);
        return 2;
    }
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        if (!strcmp(argv[optind], cases[i].name))
            return cases[i].fn();
    fprintf(stderr, "khong co test %s\n", argv[optind]);
    return 2;
}
