// bench.c - fio-aligned storage baseline for UniXNU/macOS
// Aligns with Linux fio baseline (see nvme-baseline-linux-fio.md):
//   seqr1m   : sequential read,  1 MiB blocks, 1 GiB total, F_NOCACHE (== direct=1)
//   seqw1m   : sequential write, 1 MiB blocks, 1 GiB total, F_NOCACHE, fsync at end
//   seqw4k   : sequential write, 4 KiB blocks, 512 MiB total, F_NOCACHE, fsync at end (clusterable)
//   rr4kqd1  : random read,  4 KiB, QD1, 1 GiB total, F_NOCACHE
//   rr4kqd32 : random read,  4 KiB, QD32 (32 threads x pread), 1 GiB total, F_NOCACHE
//   sqw4k6   : 6-way concurrent sequential 4 KiB write, 512 MiB total, F_NOCACHE, fsync at end
//   rw4k     : random write,  4 KiB, QD1, 512 MiB total, F_NOCACHE, fsync at end (unclusterable pathology)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/time.h>
#include <time.h>

static const char *path = "/Users/xnu/bench/bench.bin";
static long long g_total = 0;
static unsigned g_threads = 1;
static volatile long long g_ops = 0;

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

// Generic sequential writer with configurable block size and thread count.
struct warg { long long bytes; unsigned bs; long long base_off; double *elapsed; long long *ops; };

static void *seq_writer(void *p) {
    struct warg *w = (struct warg *)p;
    int fd = open(path, O_WRONLY);
    if (fd < 0) { perror("open"); return NULL; }
    char *buf = malloc(w->bs);
    memset(buf, 0xA5, w->bs);
    long long off = w->base_off, end = w->base_off + w->bytes;
    long long ops = 0;
    while (off < end) {
        ssize_t n = pwrite(fd, buf, w->bs, off);
        if (n != (ssize_t)w->bs) { perror("pwrite"); break; }
        off += w->bs;
        ops++;
    }
    free(buf);
    close(fd);
    *w->ops = ops;
    return NULL;
}

static void *rand_reader(void *p) {
    struct warg *w = (struct warg *)p;
    unsigned seed = (unsigned)(w->base_off * 7919u + 12345u);
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open"); return NULL; }
    fcntl(fd, F_NOCACHE, 1);
    char *buf = malloc(w->bs);
    long long maxoff = g_total - w->bs;
    long long done = 0;
    long long ops = 0;
    while (done < w->bytes) {
        long long off = (long long)((double)rand_r(&seed) / RAND_MAX * (maxoff / w->bs)) * w->bs;
        if (pread(fd, buf, w->bs, off) == (ssize_t)w->bs) ops++;
        done += w->bs;
    }
    free(buf);
    close(fd);
    *w->ops = ops;
    return NULL;
}

static void *rand_writer(void *p) {
    struct warg *w = (struct warg *)p;
    unsigned seed = 987654321u;
    int fd = open(path, O_WRONLY);
    if (fd < 0) { perror("open"); return NULL; }
    char *buf = malloc(w->bs);
    memset(buf, 0xC7, w->bs);
    long long maxoff = g_total - w->bs;
    long long done = 0;
    long long ops = 0;
    while (done < w->bytes) {
        long long off = (long long)((double)rand_r(&seed) / RAND_MAX * (maxoff / w->bs)) * w->bs;
        if (pwrite(fd, buf, w->bs, off) == (ssize_t)w->bs) ops++;
        done += w->bs;
    }
    free(buf);
    fsync(fd);
    close(fd);
    *w->ops = ops;
    return NULL;
}

static void *rand_writer_fsync(void *p) {
    struct warg *w = (struct warg *)p;
    unsigned seed = 987654321u;
    int fd = open(path, O_WRONLY);
    if (fd < 0) { perror("open"); return NULL; }
    char *buf = malloc(w->bs);
    memset(buf, 0xC7, w->bs);
    long long maxoff = g_total - w->bs;
    long long done = 0;
    long long ops = 0;
    while (done < w->bytes) {
        long long off = (long long)((double)rand_r(&seed) / RAND_MAX * (maxoff / w->bs)) * w->bs;
        if (pwrite(fd, buf, w->bs, off) == (ssize_t)w->bs) ops++;
        done += w->bs;
        if ((ops & 255) == 0) fsync(fd);   // force real writeback every 1 MiB
    }
    free(buf);
    fsync(fd);
    close(fd);
    *w->ops = ops;
    return NULL;
}

static void prealloc(long long size) {
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) { perror("create"); exit(1); }
    ftruncate(fd, size);
    close(fd);
}

static void report(const char *name, double dt, long long bytes, long long ops) {
    printf("%-10s %.2fs  %.1f MB/s  %lld ops", name, dt, bytes / 1048576.0 / dt, ops);
    if (strstr(name, "4k")) printf("  (%.1fk IOPS)", ops / dt / 1000.0);
    printf("\n");
    fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: bench <mode>\n"); return 1; }
    const char *m = argv[1];
    setvbuf(stdout, NULL, _IONBF, 0);

    if (!strcmp(m, "prealloc")) { prealloc(2LL << 30); printf("prealloc ok\n"); return 0; }
    if (!strcmp(m, "cleanup")) { unlink(path); printf("cleanup ok\n"); return 0; }

    struct warg w[64];
    pthread_t th[64];
    pthread_t rth[64];

    if (!strcmp(m, "seqr1m")) {
        prealloc(1LL << 30);
        unsigned bs = 1 << 20;
        int fd = open(path, O_RDONLY);
        fcntl(fd, F_NOCACHE, 1);
        char *buf = malloc(bs);
        long long off = 0, ops = 0;
        double t0 = now();
        while (off < (1LL << 30)) { if (pread(fd, buf, bs, off) == (ssize_t)bs) ops++; off += bs; }
        double dt = now() - t0;
        close(fd); free(buf);
        report("seqr1m", dt, off, ops);
        return 0;
    }
    if (!strcmp(m, "seqw1m")) {
        prealloc(1LL << 30);
        unsigned bs = 1 << 20;
        for (int i = 0; i < 1; i++) { w[i].bytes = 1LL << 30; w[i].bs = bs; w[i].base_off = 0; w[i].ops = malloc(8); *w[i].ops = 0; }
        double t0 = now();
        seq_writer(&w[0]);
        double dt = now() - t0;
        int fd = open(path, O_WRONLY); fsync(fd); close(fd);
        report("seqw1m", dt, 1LL << 30, *w[0].ops);
        return 0;
    }
    if (!strcmp(m, "seqw4k")) {
        prealloc(1LL << 30);
        for (int i = 0; i < 1; i++) { w[i].bytes = 512LL << 20; w[i].bs = 4096; w[i].base_off = 0; w[i].ops = malloc(8); *w[i].ops = 0; }
        double t0 = now();
        seq_writer(&w[0]);
        double dt = now() - t0;
        int fd = open(path, O_WRONLY); fsync(fd); close(fd);
        report("seqw4k", dt, 512LL << 20, *w[0].ops);
        return 0;
    }
    if (!strcmp(m, "rr4kqd1")) {
        prealloc(1LL << 30);
        w[0].bytes = 1LL << 30; w[0].bs = 4096; w[0].base_off = 0; w[0].ops = malloc(8); *w[0].ops = 0;
        double t0 = now();
        rand_reader(&w[0]);
        double dt = now() - t0;
        report("rr4kqd1", dt, 1LL << 30, *w[0].ops);
        return 0;
    }
    if (!strcmp(m, "rr4kqd32")) {
        prealloc(1LL << 30);
        int nt = 32;
        for (int i = 0; i < nt; i++) { w[i].bytes = (1LL << 30) / nt; w[i].bs = 4096; w[i].base_off = i + 1; w[i].ops = malloc(8); *w[i].ops = 0; pthread_create(&rth[i], NULL, rand_reader, &w[i]); }
        double t0 = now();
        long long ops = 0;
        for (int i = 0; i < nt; i++) { pthread_join(rth[i], NULL); ops += *w[i].ops; }
        double dt = now() - t0;
        report("rr4kqd32", dt, 1LL << 30, ops);
        return 0;
    }
    if (!strcmp(m, "sqw4k6")) {
        prealloc(1LL << 30);
        int nt = 6;
        for (int i = 0; i < nt; i++) { w[i].bytes = (512LL << 20) / nt; w[i].bs = 4096; w[i].base_off = (long long)i * ((512LL << 20) / nt); w[i].ops = malloc(8); *w[i].ops = 0; pthread_create(&th[i], NULL, seq_writer, &w[i]); }
        double t0 = now();
        long long ops = 0;
        for (int i = 0; i < nt; i++) { pthread_join(th[i], NULL); ops += *w[i].ops; }
        double dt = now() - t0;
        int fd = open(path, O_WRONLY); fsync(fd); close(fd);
        report("sqw4k6", dt, 512LL << 20, ops);
        return 0;
    }
    if (!strcmp(m, "rw4k")) {
        prealloc(1LL << 30);
        w[0].bytes = 512LL << 20; w[0].bs = 4096; w[0].base_off = 0; w[0].ops = malloc(8); *w[0].ops = 0;
        double t0 = now();
        rand_writer(&w[0]);
        double dt = now() - t0;
        report("rw4k", dt, 512LL << 20, *w[0].ops);
        return 0;
    }
    if (!strcmp(m, "rw4kf")) {
        prealloc(1LL << 30);
        w[0].bytes = 512LL << 20; w[0].bs = 4096; w[0].base_off = 0; w[0].ops = malloc(8); *w[0].ops = 0;
        double t0 = now();
        rand_writer_fsync(&w[0]);
        double dt = now() - t0;
        report("rw4kf", dt, 512LL << 20, *w[0].ops);
        return 0;
    }
    fprintf(stderr, "unknown mode %s\n", m);
    return 1;
}
