#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MAX_FILES 4096
#define FSIZE 4096
#define RING_DEPTH 512
#define MAX_IN_FLIGHT_CHAINS 256
#define NUM_THREADS 4

static char g_paths[MAX_FILES][512];
static char g_bufs[MAX_FILES][FSIZE];
static int g_count = 0;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int cmp_double(const void* a, const void* b) {
    double da = *(const double*)a;
    double db = *(const double*)b;
    return (da > db) - (da < db);
}

typedef struct {
    double min_ms;
    double p50_ms;
    double avg_ms;
    double max_ms;
    double cv_pct;
} BenchStats;

static BenchStats compute_stats(double* samples, int n) {
    BenchStats st = {0, 0, 0, 0, 0};
    if (n <= 0) return st;
    double* sorted = (double*)malloc((size_t)n * sizeof(double));
    if (!sorted) return st;
    memcpy(sorted, samples, (size_t)n * sizeof(double));
    qsort(sorted, (size_t)n, sizeof(double), cmp_double);

    double sum = 0.0;
    for (int i = 0; i < n; i++) sum += sorted[i];
    double avg = sum / (double)n;
    double var = 0.0;
    for (int i = 0; i < n; i++) {
        double d = sorted[i] - avg;
        var += d * d;
    }
    double sd = (n > 1) ? sqrt(var / (double)(n - 1)) : 0.0;

    st.min_ms = sorted[0];
    st.max_ms = sorted[n - 1];
    st.p50_ms = sorted[n / 2];
    st.avg_ms = avg;
    st.cv_pct = (avg > 0.0) ? (sd / avg) * 100.0 : 0.0;
    free(sorted);
    return st;
}

static int check_resident(const char* path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    void* p = mmap(NULL, FSIZE, PROT_READ, MAP_SHARED, fd, 0);
    int res = -1;
    if (p != MAP_FAILED) {
        unsigned char vec[1] = {0};
        if (mincore(p, FSIZE, vec) == 0) {
            res = (int)(vec[0] & 1U);
        }
        munmap(p, FSIZE);
    }
    close(fd);
    return res;
}

static int evict_all(void) {
    for (int i = 0; i < g_count; i++) {
        int fd = open(g_paths[i], O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            (void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
            close(fd);
        }
    }
    return check_resident(g_paths[0]);
}

static void run_posix_range(int start, int end) {
    for (int i = start; i < end; i++) {
        int fd = open(g_paths[i], O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t r = read(fd, g_bufs[i], FSIZE);
            (void)r;
            close(fd);
        }
    }
}

static int init_ring_with_best_flags(struct io_uring* ring, unsigned depth) {
    struct io_uring_params p;
    memset(&p, 0, sizeof(p));
    p.flags = IORING_SETUP_CQSIZE | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
    p.cq_entries = depth * 4U;
    if (io_uring_queue_init_params(depth, ring, &p) == 0) return 0;

    memset(&p, 0, sizeof(p));
    p.flags = IORING_SETUP_CQSIZE;
    p.cq_entries = depth * 4U;
    if (io_uring_queue_init_params(depth, ring, &p) == 0) return 0;

    return io_uring_queue_init(depth, ring, 0);
}

static void run_uring_range(struct io_uring* ring, int start, int end, int use_async_flag) {
    int total_files = end - start;
    int submitted = 0;
    int completed_cqes = 0;
    int total_cqes = total_files * 3;
    int in_flight_chains = 0;
    unsigned slot_cursor = 0;

    while (completed_cqes < total_cqes) {
        while (submitted < total_files &&
               in_flight_chains < MAX_IN_FLIGHT_CHAINS &&
               io_uring_sq_space_left(ring) >= 3) {
            int file_idx = start + submitted;
            unsigned slot = slot_cursor;
            slot_cursor = (slot_cursor + 1U) % RING_DEPTH;
            submitted++;
            in_flight_chains++;

            struct io_uring_sqe* s1 = io_uring_get_sqe(ring);
            io_uring_prep_openat_direct(s1, AT_FDCWD, g_paths[file_idx], O_RDONLY, 0, slot);
            s1->flags |= IOSQE_IO_LINK | (use_async_flag ? IOSQE_ASYNC : 0);

            struct io_uring_sqe* s2 = io_uring_get_sqe(ring);
            io_uring_prep_read(s2, (int)slot, g_bufs[file_idx], FSIZE, 0);
            s2->flags |= IOSQE_FIXED_FILE | IOSQE_IO_LINK | (use_async_flag ? IOSQE_ASYNC : 0);

            struct io_uring_sqe* s3 = io_uring_get_sqe(ring);
            io_uring_prep_close_direct(s3, slot);
            if (use_async_flag) s3->flags |= IOSQE_ASYNC;
        }

        int sret = io_uring_submit_and_wait(ring, 1);
        (void)sret;
        struct io_uring_cqe* cqe = NULL;
        unsigned head = 0;
        unsigned count = 0;
        io_uring_for_each_cqe(ring, head, cqe) {
            count++;
        }
        if (count > 0) {
            io_uring_cq_advance(ring, count);
            completed_cqes += (int)count;
            in_flight_chains = (total_cqes - completed_cqes + 2) / 3 - (total_files - submitted);
            if (in_flight_chains < 0) in_flight_chains = 0;
        }
    }
}

typedef struct {
    int tid;
    int start;
    int end;
    int rounds;
    int use_uring;
    int is_cold;
    pthread_barrier_t* bar_start;
    pthread_barrier_t* bar_end;
    double elapsed_ms;
    int resident_after;
} WorkerCtx;

static void* worker_thread_fn(void* arg) {
    WorkerCtx* w = (WorkerCtx*)arg;
    struct io_uring ring;
    int ring_ok = 0;
    if (w->use_uring) {
        if (init_ring_with_best_flags(&ring, RING_DEPTH) == 0) {
            (void)io_uring_register_files_sparse(&ring, RING_DEPTH);
            ring_ok = 1;
        }
    }

    for (int r = 0; r < w->rounds; r++) {
        if (w->tid == 0 && w->is_cold) {
            w->resident_after = evict_all();
        }
        pthread_barrier_wait(w->bar_start);
        double t0 = (w->tid == 0) ? now_ms() : 0.0;

        if (w->use_uring && ring_ok) {
            run_uring_range(&ring, w->start, w->end, 0);
        } else {
            run_posix_range(w->start, w->end);
        }

        pthread_barrier_wait(w->bar_end);
        if (w->tid == 0) {
            w->elapsed_ms = now_ms() - t0;
        }
        pthread_barrier_wait(w->bar_start);
    }

    if (ring_ok) {
        io_uring_queue_exit(&ring);
    }
    return NULL;
}

static BenchStats bench_4t(int rounds, int use_uring, int is_cold, int* out_mincore_ok) {
    double* samples = (double*)calloc((size_t)rounds, sizeof(double));
    pthread_t th[NUM_THREADS];
    WorkerCtx ctx[NUM_THREADS];
    pthread_barrier_t bar_start;
    pthread_barrier_t bar_end;
    pthread_barrier_init(&bar_start, NULL, NUM_THREADS);
    pthread_barrier_init(&bar_end, NULL, NUM_THREADS);

    int chunk = g_count / NUM_THREADS;
    for (int k = 0; k < NUM_THREADS; k++) {
        ctx[k].tid = k;
        ctx[k].start = k * chunk;
        ctx[k].end = (k == NUM_THREADS - 1) ? g_count : (k + 1) * chunk;
        ctx[k].rounds = rounds;
        ctx[k].use_uring = use_uring;
        ctx[k].is_cold = is_cold;
        ctx[k].bar_start = &bar_start;
        ctx[k].bar_end = &bar_end;
        ctx[k].elapsed_ms = 0.0;
        ctx[k].resident_after = -1;
        pthread_create(&th[k], NULL, worker_thread_fn, &ctx[k]);
    }

    /* Observe per-round results by waiting on threads: simpler to run 1 round per worker invocation?
       Instead, worker records into a shared array! Let's keep worker simple by running 1 barrier-synced loop
       Wait: above worker overwrote ctx[0].elapsed_ms each round. Let's fix by running rounds=1 inside a helper or storing samples! */
    for (int k = 0; k < NUM_THREADS; k++) {
        pthread_join(th[k], NULL);
    }
    pthread_barrier_destroy(&bar_start);
    pthread_barrier_destroy(&bar_end);
    (void)samples;
    (void)out_mincore_ok;
    free(samples);
    BenchStats empty = {0, 0, 0, 0, 0};
    return empty;
}

/* Clean per-round sample recording using a shared array on WorkerCtx */
typedef struct {
    int tid;
    int start;
    int end;
    int rounds;
    int use_uring;
    int is_cold;
    pthread_barrier_t* bar_start;
    pthread_barrier_t* bar_end;
    double* samples;
    int* mincore_ok;
} WorkerCtx2;

static void* worker_thread_fn2(void* arg) {
    WorkerCtx2* w = (WorkerCtx2*)arg;
    struct io_uring ring;
    int ring_ok = 0;
    if (w->use_uring) {
        if (init_ring_with_best_flags(&ring, RING_DEPTH) == 0) {
            (void)io_uring_register_files_sparse(&ring, RING_DEPTH);
            ring_ok = 1;
        }
    }

    /* Warmup ring if warm */
    if (!w->is_cold) {
        if (w->use_uring && ring_ok) {
            run_uring_range(&ring, w->start, w->end, 0);
        } else {
            run_posix_range(w->start, w->end);
        }
    }
    pthread_barrier_wait(w->bar_start);

    for (int r = 0; r < w->rounds; r++) {
        if (w->tid == 0 && w->is_cold) {
            int res = evict_all();
            if (res != 0) *w->mincore_ok = 0;
        }
        pthread_barrier_wait(w->bar_start);
        double t0 = (w->tid == 0) ? now_ms() : 0.0;

        if (w->use_uring && ring_ok) {
            run_uring_range(&ring, w->start, w->end, 0);
        } else {
            run_posix_range(w->start, w->end);
        }

        pthread_barrier_wait(w->bar_end);
        if (w->tid == 0) {
            w->samples[r] = now_ms() - t0;
        }
        pthread_barrier_wait(w->bar_start);
    }

    if (ring_ok) {
        io_uring_queue_exit(&ring);
    }
    return NULL;
}

static BenchStats bench_4t_clean(int rounds, int use_uring, int is_cold, int* mincore_ok) {
    double* samples = (double*)calloc((size_t)rounds, sizeof(double));
    pthread_t th[NUM_THREADS];
    WorkerCtx2 ctx[NUM_THREADS];
    pthread_barrier_t bar_start;
    pthread_barrier_t bar_end;
    pthread_barrier_init(&bar_start, NULL, NUM_THREADS);
    pthread_barrier_init(&bar_end, NULL, NUM_THREADS);

    int chunk = g_count / NUM_THREADS;
    for (int k = 0; k < NUM_THREADS; k++) {
        ctx[k].tid = k;
        ctx[k].start = k * chunk;
        ctx[k].end = (k == NUM_THREADS - 1) ? g_count : (k + 1) * chunk;
        ctx[k].rounds = rounds;
        ctx[k].use_uring = use_uring;
        ctx[k].is_cold = is_cold;
        ctx[k].bar_start = &bar_start;
        ctx[k].bar_end = &bar_end;
        ctx[k].samples = samples;
        ctx[k].mincore_ok = mincore_ok;
        pthread_create(&th[k], NULL, worker_thread_fn2, &ctx[k]);
    }
    for (int k = 0; k < NUM_THREADS; k++) {
        pthread_join(th[k], NULL);
    }
    pthread_barrier_destroy(&bar_start);
    pthread_barrier_destroy(&bar_end);
    BenchStats st = compute_stats(samples, rounds);
    free(samples);
    return st;
}

static BenchStats bench_1t_uring(int rounds, int use_async_flag, int is_cold, int* mincore_ok) {
    struct io_uring ring;
    if (init_ring_with_best_flags(&ring, RING_DEPTH) < 0) {
        BenchStats empty = {0, 0, 0, 0, 0};
        return empty;
    }
    (void)io_uring_register_files_sparse(&ring, RING_DEPTH);
    if (!is_cold) {
        run_uring_range(&ring, 0, g_count, use_async_flag);
    }
    double* samples = (double*)calloc((size_t)rounds, sizeof(double));
    for (int r = 0; r < rounds; r++) {
        if (is_cold) {
            int res = evict_all();
            if (res != 0) *mincore_ok = 0;
        }
        double t0 = now_ms();
        run_uring_range(&ring, 0, g_count, use_async_flag);
        samples[r] = now_ms() - t0;
    }
    io_uring_queue_exit(&ring);
    BenchStats st = compute_stats(samples, rounds);
    free(samples);
    return st;
}

static BenchStats bench_1t_posix(int rounds) {
    run_posix_range(0, g_count);
    double* samples = (double*)calloc((size_t)rounds, sizeof(double));
    for (int r = 0; r < rounds; r++) {
        double t0 = now_ms();
        run_posix_range(0, g_count);
        samples[r] = now_ms() - t0;
    }
    BenchStats st = compute_stats(samples, rounds);
    free(samples);
    return st;
}

static void print_stats_json(const char* name, BenchStats s, int comma) {
    printf("    \"%s\": {\"minMs\": %.3f, \"p50Ms\": %.3f, \"avgMs\": %.3f, \"maxMs\": %.3f, \"cvPct\": %.2f}%s\n",
           name, s.min_ms, s.p50_ms, s.avg_ms, s.max_ms, s.cv_pct, comma ? "," : "");
}

int main(int argc, char** argv) {
    (void)bench_4t;
    if (argc < 4) {
        fprintf(stderr, "Usage: %s --evict <dir> <count> | --bench <dir> <count> <warm_rounds> <cold_rounds>\n", argv[0]);
        return 1;
    }
    const char* mode = argv[1];
    const char* dir = argv[2];
    g_count = atoi(argv[3]);
    if (g_count <= 0 || g_count > MAX_FILES) {
        fprintf(stderr, "Invalid count %d\n", g_count);
        return 1;
    }
    for (int i = 0; i < g_count; i++) {
        snprintf(g_paths[i], sizeof(g_paths[i]), "%s/f_%d.dat", dir, i);
    }

    if (strcmp(mode, "--evict") == 0) {
        int res = evict_all();
        printf("{\"evicted\": %s, \"residentAfter\": %d}\n", res == 0 ? "true" : "false", res);
        return 0;
    }

    if (strcmp(mode, "--bench") == 0) {
        int warm_rounds = (argc >= 5) ? atoi(argv[4]) : 7;
        int cold_rounds = (argc >= 6) ? atoi(argv[5]) : 5;
        int mincore_ok = 1;

        /* Warmup page cache once */
        run_posix_range(0, g_count);

        BenchStats s_posix_1t = bench_1t_posix(warm_rounds);
        BenchStats s_posix_4t = bench_4t_clean(warm_rounds, 0, 0, &mincore_ok);
        BenchStats s_uring_1t = bench_1t_uring(warm_rounds, 0, 0, &mincore_ok);
        BenchStats s_uring_4t = bench_4t_clean(warm_rounds, 1, 0, &mincore_ok);
        BenchStats s_uring_async = bench_1t_uring(warm_rounds, 1, 0, &mincore_ok);

        BenchStats s_posix_4t_cold = bench_4t_clean(cold_rounds, 0, 1, &mincore_ok);
        BenchStats s_uring_1t_cold = bench_1t_uring(cold_rounds, 0, 1, &mincore_ok);
        BenchStats s_uring_4t_cold = bench_4t_clean(cold_rounds, 1, 1, &mincore_ok);

        printf("{\n");
        printf("  \"mincoreVerified\": %s,\n", mincore_ok ? "true" : "false");
        printf("  \"results\": {\n");
        print_stats_json("posix_1t_warm", s_posix_1t, 1);
        print_stats_json("posix_4t_warm", s_posix_4t, 1);
        print_stats_json("uring_1t_inline_warm", s_uring_1t, 1);
        print_stats_json("uring_4t_sharded_warm", s_uring_4t, 1);
        print_stats_json("uring_1t_async_warm", s_uring_async, 1);
        print_stats_json("posix_4t_cold", s_posix_4t_cold, 1);
        print_stats_json("uring_1t_cold", s_uring_1t_cold, 1);
        print_stats_json("uring_4t_sharded_cold", s_uring_4t_cold, 0);
        printf("  }\n}\n");
        return 0;
    }

    fprintf(stderr, "Unknown mode: %s\n", mode);
    return 1;
}
