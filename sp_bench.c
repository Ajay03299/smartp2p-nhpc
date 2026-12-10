/*
 * sp_bench.c - ping-pong latency for smartp2p protocols and plain MPI
 *
 *   sp_bench <eager|write|read|static|adaptive|learn|mpi> <reuse|fresh>
 *
 * reuse : the same buffer every iteration (what most benchmarks do; the
 *         registration cache gets hits)
 * fresh : a brand-new buffer every iteration (allocated, touched and freed
 *         outside the timed region; the cache can never hit)
 *
 * Prints one line per size: size, median one-way latency, minimum one-way
 * latency (microseconds). Sizes are powers of two plus 3*2^k points, which
 * are used to check the cost model on sizes it was not fitted on.
 */
#include "smartp2p.h"

#define MAXSZ 4194304
#define WARMUP 20

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int iters_for(size_t n) {
    if (n <= 16384) return 2000;
    if (n <= 262144) return 500;
    if (n <= 1048576) return 200;
    return 100;
}

static int use_mpi;

static void xsend(void *b, size_t n) {
    if (use_mpi) MPI_Send(b, (int)n, MPI_BYTE, 1 - sp.rank, 1, MPI_COMM_WORLD);
    else sp_send(b, n);
}

static void xrecv(void *b, size_t n) {
    if (use_mpi) MPI_Recv(b, (int)n, MPI_BYTE, 1 - sp.rank, 1, MPI_COMM_WORLD, MPI_STATUS_IGNORE);
    else sp_recv(b, n, NULL);
}

/* fresh smartp2p buffers come straight from the OS (mmap), so their history can't
   depend on what malloc did earlier; MPI gets plain malloc, which it is built for */
static size_t pages(size_t n) { return ((n ? n : 1) + 4095) & ~(size_t)4095; }

static void *xalloc(size_t n) {
    void *p = NULL;
    if (use_mpi) { p = malloc(n ? n : 1); if (!p) sp_die("malloc failed"); }
    else {
        p = mmap(NULL, pages(n), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) sp_die("mmap failed");
    }
    memset(p, 0x3c, n ? n : 1);                 /* touch every page outside the timing */
    return p;
}

static void xfree(void *p, size_t n) {
    if (use_mpi) free(p);
    else { sp_cache_invalidate(p, pages(n)); munmap(p, pages(n)); }
}

int main(int argc, char **argv) {
    size_t sizes[64];
    int nsizes = 0, fresh, s, i, k;
    double *rtt;
    char *buf = NULL;

    if (argc < 3) {
        fprintf(stderr, "usage: %s <eager|write|read|static|adaptive|learn|mpi> <reuse|fresh>\n", argv[0]);
        return 1;
    }
    use_mpi = strcmp(argv[1], "mpi") == 0;
    fresh = strcmp(argv[2], "fresh") == 0;
    if (!use_mpi) setenv("SP_PROTO", argv[1], 1);   /* before sp_init so adaptive calibrates */

    MPI_Init(&argc, &argv);
    if (use_mpi) MPI_Comm_rank(MPI_COMM_WORLD, &sp.rank);
    else sp_init();

    /* powers of two from 1 B to 4 MB, plus 3*2^k from 3 KB to 3 MB */
    for (k = 0; (1u << k) <= MAXSZ; k++) {
        sizes[nsizes++] = (size_t)1 << k;
        if (k >= 10 && k <= 20) sizes[nsizes++] = (size_t)3 << k;
    }
    for (i = 1; i < nsizes; i++) {              /* keep them sorted */
        size_t v = sizes[i];
        int j = i - 1;
        while (j >= 0 && sizes[j] > v) { sizes[j + 1] = sizes[j]; j--; }
        sizes[j + 1] = v;
    }

    rtt = (double *)malloc(sizeof(double) * 2000);
    if (!fresh) buf = (char *)xalloc(MAXSZ);

    if (sp.rank == 0) {
        printf("# bench proto=%s buffers=%s\n", argv[1], fresh ? "fresh" : "reuse");
        printf("# %10s %12s %12s\n", "size", "median_us", "min_us");
        fflush(stdout);
    }

    for (s = 0; s < nsizes; s++) {
        size_t n = sizes[s];
        int it = iters_for(n), total;
        if (fresh && it > 300) it = 300;        /* fresh allocation is slow; keep runtime sane */
        if (getenv("SP_BENCH_QUICK")) it = 30;  /* smoke test only */
        total = it + WARMUP;

        MPI_Barrier(MPI_COMM_WORLD);
        for (i = 0; i < total; i++) {
            uint64_t t0;
            if (fresh) {
                buf = (char *)xalloc(n);
                MPI_Barrier(MPI_COMM_WORLD);
            }
            t0 = sp_now_ns();
            if (sp.rank == 0) { xsend(buf, n); xrecv(buf, n); }
            else { xrecv(buf, n); xsend(buf, n); }
            if (i >= WARMUP) rtt[i - WARMUP] = (sp_now_ns() - t0) / 2000.0;
            if (fresh) xfree(buf, n);
        }

        if (sp.rank == 0) {
            qsort(rtt, (size_t)it, sizeof(double), cmp_double);
            printf("  %10zu %12.2f %12.2f\n", n, rtt[it / 2], rtt[0]);
            fflush(stdout);
        }
    }

    if (!fresh) xfree(buf, MAXSZ);
    free(rtt);
    if (!use_mpi) {
        char tag[64];
        snprintf(tag, sizeof(tag), "%s-%s", argv[1], argv[2]);
        if (sp.rank == 0) sp_print_stats(tag);
        sp_finalize();
    }
    MPI_Finalize();
    return 0;
}
