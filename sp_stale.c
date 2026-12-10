/*
 * sp_stale.c - shows why a registration cache needs invalidation
 *
 * Rank 0 sends a 1 MB buffer full of 0xAA with RDMA-Write rendezvous, so the
 * buffer gets registered and cached. It then unmaps that memory, maps NEW
 * memory at the very same address, fills it with 0xBB and sends again.
 *
 *   Part A, no invalidation : the cache finds the old registration by
 *       address, but that registration still points at the OLD physical
 *       pages, so the card sends 0xAA. Wrong data, and no error anywhere.
 *   Part B, with invalidation: sp_cache_invalidate() is called before the
 *       unmap, the second send registers the new pages, the receiver gets 0xBB.
 *
 * Rank 1 counts the bytes it received and reports back.
 * (The software stand-in used for local testing cannot show the bug, because
 *  it copies through the current mapping; real InfiniBand hardware does.)
 */
#include <sys/mman.h>
#include "smartp2p.h"

#define LEN (1 << 20)

static void part(const char *title, int invalidate) {
    long cnt[3] = { 0, 0, 0 };

    if (sp.rank == 0) {
        unsigned char *p = mmap(NULL, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        unsigned char *q;
        if (p == MAP_FAILED) sp_die("mmap failed");
        memset(p, 0xAA, LEN);
        sp_send(p, LEN);                                    /* registers + caches p */

        if (invalidate) sp_cache_invalidate(p, LEN);
        munmap(p, LEN);
        q = mmap(p, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (q != p) sp_die("could not map new memory at the same address");
        memset(q, 0xBB, LEN);
        sp_send(q, LEN);                                    /* same address, new pages */

        MPI_Recv(cnt, 3, MPI_LONG, 1, 5, MPI_COMM_WORLD, MPI_STATUS_IGNORE);
        printf("%s\n", title);
        printf("  second message: %ld bytes 0xBB (new, correct), %ld bytes 0xAA (old, stale), %ld other\n",
               cnt[1], cnt[0], cnt[2]);
        printf("  verdict: %s\n\n", cnt[1] == LEN ? "CORRECT - receiver got the new data"
                                  : cnt[0] == LEN ? "STALE - receiver got the OLD data (silent corruption)"
                                                   : "MIXED - partly stale");
        fflush(stdout);
        sp_cache_invalidate(q, LEN);                        /* clean up before the next part */
        munmap(q, LEN);
    } else {
        unsigned char *r = (unsigned char *)sp_alloc(LEN);
        long i;
        sp_recv(r, LEN, NULL);                              /* first message: 0xAA */
        sp_recv(r, LEN, NULL);                              /* second message: should be 0xBB */
        for (i = 0; i < LEN; i++) {
            if (r[i] == 0xAA) cnt[0]++;
            else if (r[i] == 0xBB) cnt[1]++;
            else cnt[2]++;
        }
        MPI_Send(cnt, 3, MPI_LONG, 0, 5, MPI_COMM_WORLD);
        sp_free(r, LEN);
    }
    MPI_Barrier(MPI_COMM_WORLD);
}

int main(int argc, char **argv) {
    MPI_Init(&argc, &argv);
    setenv("SP_PROTO", "write", 1);
    setenv("SP_CACHE", "1", 1);
    sp_init();

    part("Part A: registration cache WITHOUT invalidation", 0);
    part("Part B: registration cache WITH invalidation (sp_cache_invalidate before munmap)", 1);

    if (sp.rank == 0) sp_print_stats("stale-demo");
    sp_finalize();
    MPI_Finalize();
    return 0;
}
