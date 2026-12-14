// SPDX-License-Identifier: GPL-2.0
/*
 * sbstress - stress test nhieu luong / nhieu tien trinh, du lieu tu kiem chung.
 *
 *   ./sbstress [-d dev] [-w writers] [-r readers] [-t giay] [-s size] [-m fixed|var] [-p]
 *
 * Moi ban ghi:  magic(4) | wid(2) | len(2) | seq(4) | payload | checksum(4)
 *   - payload tinh duoc tu (wid, seq) nen nguoi doc kiem tra duoc tung byte;
 *   - moi (wid, seq) chi duoc doc 1 lan (bitmap dung chung, test-and-set nguyen tu);
 *   - mot reader thay cac seq cua cung mot writer phai tang dan (FIFO).
 * fixed: moi ban ghi dung `size` byte, moi lan read() xin k*size byte (k = 1..8).
 *        Neu driver dung, count luon la boi cua size nen read() luon tra ve boi cua size.
 * var:   do dai ngau nhien 16..64 byte, 1 reader doc kich thuoc ngau nhien 1..4096
 *        va tach ban ghi tu luong byte -> phat hien ghi xen ke.
 * -p:    writer/reader la tien trinh (fork) thay vi thread.
 * Ket thuc: writer dung sau `giay` giay va dong fd; reader doc den khi read() = 0.
 * DAT khi: khong mat, khong trung, khong hong, khong sai thu tu, tong byte doc = tong byte ghi.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define MAGIC    0x53425052u            /* "SBPR" */
#define HDR      12
#define MAXW     16
#define MAXR     16
#define MAXSEQ   (1u << 25)             /* toi da 33 trieu ban ghi moi writer */
#define MINREC   16
#define MAXREC   64

struct shared {
    int stop;
    int writers_open;
    int writers_done;
    int readers_done;
    int err_once;
    uint64_t sent[MAXW];
    uint64_t wbytes[MAXW];
    uint64_t got[MAXR];
    uint64_t rbytes;
    uint64_t rrecs;
    uint64_t dup, corrupt, shortrd, order, badwrite, ioerr;
    char first_err[256];
};

static struct shared *S;
static uint8_t *seen;                    /* MAXW * MAXSEQ bit */
static const char *dev = "/dev/sbpipe0";
static int nw = 4, nr = 4, secs = 60, recsz = 60, use_fork;
static bool var_mode;

static double now_s(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void add(uint64_t *p, uint64_t v)
{
    __atomic_fetch_add(p, v, __ATOMIC_RELAXED);
}

static uint64_t get(uint64_t *p)
{
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}

static uint64_t total_written(void)
{
    uint64_t t = 0;
    int i;

    for (i = 0; i < nw; i++)
        t += get(&S->wbytes[i]);
    return t;
}

static void note_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note_err(const char *fmt, ...)
{
    va_list ap;

    if (__atomic_exchange_n(&S->err_once, 1, __ATOMIC_SEQ_CST))
        return;
    va_start(ap, fmt);
    vsnprintf(S->first_err, sizeof(S->first_err), fmt, ap);
    va_end(ap);
}

static uint32_t fnv(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;

    while (n--) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}

static uint8_t pay(unsigned int wid, uint32_t seq, unsigned int i)
{
    uint32_t x = seq * 2654435761u + wid * 40503u + i * 97u;

    return (uint8_t)(x ^ (x >> 13) ^ (x >> 24));
}

static void make_rec(uint8_t *b, unsigned int wid, uint32_t seq, unsigned int len)
{
    uint32_t m = MAGIC, c;
    uint16_t w = wid, l = len;
    unsigned int i;

    memcpy(b, &m, 4);
    memcpy(b + 4, &w, 2);
    memcpy(b + 6, &l, 2);
    memcpy(b + 8, &seq, 4);
    for (i = HDR; i < len - 4; i++)
        b[i] = pay(wid, seq, i);
    c = fnv(b, len - 4);
    memcpy(b + len - 4, &c, 4);
}

/* kiem tra 1 ban ghi; last[] la seq cuoi cung reader nay thay cua tung writer */
static void check_rec(const uint8_t *b, unsigned int len, int64_t *last)
{
    uint32_t m, seq, c;
    uint16_t w, l;
    unsigned int i;
    uint64_t bit;
    uint8_t mask, old;

    memcpy(&m, b, 4);
    memcpy(&w, b + 4, 2);
    memcpy(&l, b + 6, 2);
    memcpy(&seq, b + 8, 4);
    memcpy(&c, b + len - 4, 4);
    if (m != MAGIC || w >= nw || l != len || seq >= MAXSEQ || c != fnv(b, len - 4)) {
        add(&S->corrupt, 1);
        note_err("ban ghi hong: magic=%08x wid=%u len=%u/%u seq=%u", m, w, l, len, seq);
        return;
    }
    for (i = HDR; i < len - 4; i++) {
        if (b[i] != pay(w, seq, i)) {
            add(&S->corrupt, 1);
            note_err("payload sai: wid=%u seq=%u byte %u", w, seq, i);
            return;
        }
    }
    bit = (uint64_t)w * MAXSEQ + seq;
    mask = 1u << (bit & 7);
    old = __atomic_fetch_or(&seen[bit >> 3], mask, __ATOMIC_RELAXED);
    if (old & mask) {
        add(&S->dup, 1);
        note_err("ban ghi bi doc hai lan: wid=%u seq=%u", w, seq);
    }
    if ((int64_t)seq <= last[w]) {
        add(&S->order, 1);
        note_err("sai thu tu: wid=%u seq=%u sau seq=%lld", w, seq, (long long)last[w]);
    }
    last[w] = seq;
}

static uint64_t rng(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static void writer(int wid)
{
    uint8_t b[MAXREC];
    uint64_t r = 0x1234567ull * (wid + 1);
    uint32_t seq = 0;
    unsigned int len;
    ssize_t n;
    int fd = open(dev, O_WRONLY);

    if (fd < 0) {
        add(&S->ioerr, 1);
        note_err("writer %d: open: %s", wid, strerror(errno));
        __atomic_fetch_add(&S->writers_open, 1, __ATOMIC_SEQ_CST);
        goto out;
    }
    __atomic_fetch_add(&S->writers_open, 1, __ATOMIC_SEQ_CST);
    while (!__atomic_load_n(&S->stop, __ATOMIC_RELAXED) && seq < MAXSEQ) {
        len = var_mode ? MINREC + rng(&r) % (MAXREC - MINREC + 1) : (unsigned int)recsz;
        make_rec(b, wid, seq, len);
        n = write(fd, b, len);
        if (n != (ssize_t)len) {
            add(&S->badwrite, 1);
            note_err("writer %d: write(%u) = %zd (%s)", wid, len, n, n < 0 ? strerror(errno) : "ghi mot phan");
            break;
        }
        seq++;
        add(&S->wbytes[wid], len);
    }
    close(fd);
out:
    S->sent[wid] = seq;
    __atomic_fetch_add(&S->writers_done, 1, __ATOMIC_SEQ_CST);
}

static void reader(int rid)
{
    static const size_t BUF = 8192;
    uint8_t *b = malloc(BUF + MAXREC), *carry = malloc(2 * MAXREC);
    int64_t last[MAXW];
    uint64_t r = 0xabcdefull * (rid + 7);
    size_t want, have = 0, i;
    ssize_t n;
    int fd = open(dev, O_RDONLY), k;

    for (k = 0; k < MAXW; k++)
        last[k] = -1;
    if (fd < 0) {
        add(&S->ioerr, 1);
        note_err("reader %d: open: %s", rid, strerror(errno));
        goto out;
    }
    /* doi moi writer mo thiet bi, neu khong read() co the tra ve 0 qua som */
    while (__atomic_load_n(&S->writers_open, __ATOMIC_SEQ_CST) < nw)
        usleep(1000);

    for (;;) {
        want = var_mode ? 1 + rng(&r) % 4096 : (size_t)recsz * (1 + rng(&r) % 8);
        n = read(fd, b, want);
        if (n == 0)
            break;                       /* EOF: het writer, het du lieu */
        if (n < 0) {
            if (errno == EINTR)
                continue;
            add(&S->ioerr, 1);
            note_err("reader %d: read: %s", rid, strerror(errno));
            break;
        }
        add(&S->rbytes, n);
        if (!var_mode) {
            if (n % recsz) {
                add(&S->shortrd, 1);
                note_err("reader %d: read(%zu) = %zd, khong phai boi cua %d", rid, want, n, recsz);
            }
            for (i = 0; i + recsz <= (size_t)n; i += recsz) {
                check_rec(b + i, recsz, last);
                S->got[rid]++;
                add(&S->rrecs, 1);
            }
        } else {
            /* tach ban ghi tu luong byte */
            size_t pos = 0;

            while (pos < (size_t)n) {
                size_t take, need;
                uint16_t l;

                if (have < 8) {
                    take = 8 - have;
                } else {
                    memcpy(&l, carry + 6, 2);
                    if (l < MINREC || l > MAXREC) {
                        add(&S->corrupt, 1);
                        note_err("luong byte hong: do dai ban ghi %u", l);
                        goto out_close;
                    }
                    need = l;
                    take = need - have;
                }
                if (take > (size_t)n - pos)
                    take = (size_t)n - pos;
                memcpy(carry + have, b + pos, take);
                have += take;
                pos += take;
                if (have >= 8) {
                    memcpy(&l, carry + 6, 2);
                    if (l >= MINREC && l <= MAXREC && have == l) {
                        check_rec(carry, l, last);
                        S->got[rid]++;
                        add(&S->rrecs, 1);
                        have = 0;
                    }
                }
            }
        }
    }
    if (have) {
        add(&S->corrupt, 1);
        note_err("con %zu byte le cuoi luong", have);
    }
out_close:
    close(fd);
out:
    free(b);
    free(carry);
    __atomic_fetch_add(&S->readers_done, 1, __ATOMIC_SEQ_CST);
}

static void *wth(void *a)
{
    writer((int)(long)a);
    return NULL;
}

static void *rth(void *a)
{
    reader((int)(long)a);
    return NULL;
}

static pid_t pids[MAXW + MAXR];
static int npids;

static void spawn(void (*fn)(int), void *(*th)(void *), int id)
{
    pthread_t t;
    pid_t p;

    if (use_fork) {
        p = fork();
        if (p == 0) {
            fn(id);
            _exit(0);
        }
        pids[npids++] = p;
    } else {
        pthread_create(&t, NULL, th, (void *)(long)id);
        pthread_detach(t);
    }
}

static void kill_all(void)
{
    int i;

    for (i = 0; i < npids; i++)
        kill(pids[i], SIGKILL);
}

static bool wait_counter(int *c, int target, double deadline)
{
    while (__atomic_load_n(c, __ATOMIC_SEQ_CST) < target) {
        if (now_s() > deadline)
            return false;
        while (use_fork && waitpid(-1, NULL, WNOHANG) > 0)
            ;
        usleep(10000);
    }
    return true;
}

int main(int argc, char **argv)
{
    uint64_t total_sent = 0, total_wb = 0, lost = 0, extra = 0, w, s, i;
    double t0, t1;
    int opt, k, hang = 0;
    bool ok;

    setvbuf(stdout, NULL, _IOLBF, 0);
    while ((opt = getopt(argc, argv, "d:w:r:t:s:m:p")) != -1) {
        switch (opt) {
        case 'd': dev = optarg; break;
        case 'w': nw = atoi(optarg); break;
        case 'r': nr = atoi(optarg); break;
        case 't': secs = atoi(optarg); break;
        case 's': recsz = atoi(optarg); break;
        case 'm': var_mode = !strcmp(optarg, "var"); break;
        case 'p': use_fork = 1; break;
        default:
            fprintf(stderr, "dung: %s [-d dev] [-w N] [-r N] [-t giay] [-s size] [-m fixed|var] [-p]\n", argv[0]);
            return 2;
        }
    }
    if (nw < 1 || nw > MAXW || nr < 1 || nr > MAXR || recsz < MINREC || recsz > MAXREC) {
        fprintf(stderr, "tham so khong hop le\n");
        return 2;
    }

    S = mmap(NULL, sizeof(*S), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    seen = mmap(NULL, (size_t)MAXW * MAXSEQ / 8, PROT_READ | PROT_WRITE,
                MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (S == MAP_FAILED || seen == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    memset(S, 0, sizeof(*S));

    printf("sbstress: %s, %d %s ghi + %d %s doc, %d giay\n", dev,
           nw, use_fork ? "tien trinh" : "luong", nr, use_fork ? "tien trinh" : "luong", secs);
    if (var_mode)
        printf("          ban ghi dai ngau nhien 16..64 byte, read() ngau nhien 1..4096 byte\n");
    else
        printf("          moi ban ghi %d byte, moi read() xin k*%d byte (k = 1..8)\n", recsz, recsz);

    t0 = now_s();
    for (k = 0; k < nr; k++)
        spawn(reader, rth, k);
    for (k = 0; k < nw; k++)
        spawn(writer, wth, k);

    for (k = 1; k <= secs; k++) {
        sleep(1);
        if (k % 10 == 0 || k == secs)
            printf("  [%3ds] da ghi %.1f MB, da doc %.1f MB, loi=%llu\n", k,
                   (double)total_written() / 1e6,
                   (double)get(&S->rbytes) / 1e6,
                   (unsigned long long)(get(&S->dup) + get(&S->corrupt) + get(&S->shortrd) +
                                        get(&S->order) + get(&S->badwrite) + get(&S->ioerr)));
    }
    __atomic_store_n(&S->stop, 1, __ATOMIC_SEQ_CST);

    if (!wait_counter(&S->writers_done, nw, now_s() + 15)) {
        printf("  LOI: %d/%d writer khong ket thuc sau 15 s (bi treo trong write)\n",
               nw - S->writers_done, nw);
        hang = 1;
    } else if (!wait_counter(&S->readers_done, nr, now_s() + 15)) {
        printf("  LOI: %d/%d reader khong nhan duoc EOF sau 15 s (bi treo trong read)\n",
               nr - S->readers_done, nr);
        hang = 1;
    }
    t1 = now_s();

    for (w = 0; w < (uint64_t)nw; w++) {
        uint64_t set = 0;

        for (s = 0; s < S->sent[w]; s++) {
            i = w * MAXSEQ + s;
            set += (seen[i >> 3] >> (i & 7)) & 1;
        }
        lost += S->sent[w] - set;
        for (s = S->sent[w]; s < MAXSEQ && s < S->sent[w] + 4096; s++) {
            i = w * MAXSEQ + s;
            extra += (seen[i >> 3] >> (i & 7)) & 1;
        }
        total_sent += S->sent[w];
        total_wb += S->wbytes[w];
    }

    printf("ket qua sau %.1f s:\n", t1 - t0);
    for (w = 0; w < (uint64_t)nw; w++)
        printf("  writer %llu: %llu ban ghi\n", (unsigned long long)w, (unsigned long long)S->sent[w]);
    for (k = 0; k < nr; k++)
        printf("  reader %d: %llu ban ghi\n", k, (unsigned long long)S->got[k]);
    printf("  tong ghi: %llu ban ghi, %llu byte\n", (unsigned long long)total_sent, (unsigned long long)total_wb);
    printf("  tong doc: %llu ban ghi, %llu byte\n", (unsigned long long)S->rrecs, (unsigned long long)S->rbytes);
    printf("  mat=%llu  doc_hai_lan=%llu  hong/tron=%llu  read_le=%llu  sai_thu_tu=%llu  write_loi=%llu  io=%llu  la=%llu\n",
           (unsigned long long)lost, (unsigned long long)S->dup, (unsigned long long)S->corrupt,
           (unsigned long long)S->shortrd, (unsigned long long)S->order,
           (unsigned long long)S->badwrite, (unsigned long long)S->ioerr, (unsigned long long)extra);
    if (S->first_err[0])
        printf("  loi dau tien: %s\n", S->first_err);

    ok = !hang && !lost && !S->dup && !S->corrupt && !S->shortrd && !S->order &&
         !S->badwrite && !S->ioerr && !extra && S->rbytes == total_wb && total_sent > 0;
    printf("%s\n", ok ? "STRESS: DAT" : "STRESS: KHONG DAT");
    fflush(stdout);
    if (hang) {
        kill_all();
        _exit(1);                        /* thread con treo trong kernel se bi huy cung tien trinh */
    }
    while (use_fork && wait(NULL) > 0)
        ;
    return ok ? 0 : 1;
}
