/*
 * smartp2p.h - point-to-point messaging over raw InfiniBand verbs with
 *              eager, RDMA-Write rendezvous and RDMA-Read rendezvous,
 *              a registration (pin-down) cache, and an adaptive switch
 *              that picks the protocol for every message.
 *
 * NHPC course project, Ajay Javali (BT2024079).
 * Base paper: Liu, Wu, Kini, Wyckoff, Panda, "High Performance RDMA-Based
 * MPI Implementation over InfiniBand", ICS 2003.
 * Secondary : Sur, Jin, Chai, Panda, "RDMA Read Based Rendezvous Protocol
 * for MPI over InfiniBand: Design Alternatives and Benefits".
 *
 * Single header, two processes, MPI used only to swap connection details.
 *
 *   sp_init()                      call right after MPI_Init
 *   sp_send(buf, len)              blocking send to the other rank
 *   sp_recv(buf, cap, &got)        blocking receive from the other rank
 *   sp_alloc(len) / sp_free(p,len) page-aligned buffers; sp_free also
 *                                  drops any cached registration for them
 *   sp_cache_invalidate(p, len)    call before freeing memory that was
 *                                  sent from / received into
 *   sp_isend(buf, len, &req) + sp_wait(&req)   non-blocking send (one at a time)
 *   sp_set_proto("adaptive")       change protocol at runtime (both ranks)
 *   sp_finalize()                  call before MPI_Finalize
 *
 * Protocols (SP_PROTO): eager | write | read | static | adaptive | learn
 * Every message starts with a header from the sender, so the sender alone
 * decides the protocol and the receiver just follows what arrives.
 *
 *   adaptive : decision table measured at startup + three hand-written rules
 *   learn    : no table, no rules: it learns while the program runs.
 *              For every situation (size range x buffer new or reused) it keeps
 *              a score for eager and one for rendezvous. It tries each twice,
 *              then mostly picks the lower score and re-checks the other one now
 *              and then (a two-armed bandit). Score = time the program spends
 *              stuck inside this library from this send until its next send,
 *              per byte, as a moving average.
 *
 *   sp_trace_start(n) / sp_trace_dump(tag) / sp_trace_stop()
 *              record every decision with its reason and cost, print as
 *              "T <tag> i len reused burst behind proto reason cost_us"
 *
 * Environment knobs (all optional):
 *   SP_PROTO        protocol, default adaptive
 *   SP_RNDV         rendezvous flavour used by static/adaptive: write | read
 *   SP_THRESH       switch point for the static policy (bytes), default 16384
 *   SP_CACHE        1/0 registration cache, default 1
 *   SP_CACHE_MB     max bytes kept pinned by the cache, default 1024
 *   SP_REUSE        1/0 "register on second use" rule, default 1
 *   SP_LATE         1/0 "receiver is behind, park it eagerly" rule, default 1
 *   SP_BURST        1/0 "burst of sends, use eager's pipelining" rule, default 1
 *   SP_BURST_MAX    largest message the burst rule applies to, default 1048576
 *   SP_CALIB        1/0 measure the switch points at startup, default 1
 *   SP_T_HIT        override switch point for already-registered buffers
 *   SP_T_MISS       override switch point for fresh buffers
 *   SP_VERBOSE      1 prints the calibration table
 *   (learn uses none of SP_REUSE/SP_LATE/SP_BURST/SP_CALIB: it learns instead)
 *   SP_DEV, SP_PORT, SP_GID   device selection
 *
 * Limitation (deliberate, documented): the cache trusts addresses. Memory
 * that was sent from or received into must be released with sp_free() or
 * sp_cache_invalidate() first, otherwise a later buffer at the same address
 * would reuse a registration that still points at the old physical pages.
 */
#ifndef SMARTP2P_H
#define SMARTP2P_H

#include <arpa/inet.h>
#include <infiniband/verbs.h>
#include <mpi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define SP_CHUNK   (128 * 1024)   /* payload bytes per eager slot            */
#define SP_SSLOTS  16             /* eager send slots                         */
#define SP_RSLOTS  32             /* posted receive slots                     */
#define SP_RESERVE 8              /* receive slots kept free for control msgs */
#define SP_CSLOTS  16             /* control-message send slots               */
#define SP_CACHE_N 64             /* registration cache entries               */
#define SP_SEEN_N  64             /* remembered buffers for the reuse rule    */
#define SP_SMALL   8192           /* adaptive: always eager at or below this  */
#define SP_INF     ((size_t)-1)
#define SP_GRID    9              /* calibration sizes: 16K, 32K, ... 4M      */

static const size_t sp_grid[SP_GRID] = { 16384, 32768, 65536, 131072, 262144, 524288, 1048576, 2097152, 4194304 };

/* header types on the wire */
enum { SP_H_EAGER = 1, SP_H_RTS_W, SP_H_RTS_R, SP_H_CTS, SP_H_FIN, SP_H_CREDIT };

/* protocol choices */
enum { SP_P_EAGER = 0, SP_P_WRITE, SP_P_READ, SP_P_STATIC, SP_P_ADAPT, SP_P_LEARN };
#define SP_NPROTO 6

/* why a message got its protocol (decision trace) */
enum { SP_R_FIXED = 0, SP_R_SMALL, SP_R_TAB_HIT, SP_R_TAB_NEW, SP_R_SECOND, SP_R_BEHIND, SP_R_BURST,
       SP_R_EXPLORE, SP_R_LEARNED };
static const char *sp_reason_names[] = { "fixed", "small", "table-registered", "table-new", "second-use",
                                         "receiver-behind", "burst", "explore", "learned" };

/* learning switch */
#define SP_L_INIT  2      /* tries of each protocol before the scores are trusted  */
#define SP_L_ALPHA 0.3    /* weight of a new measurement in the moving average     */
#define SP_L_CLIP  3.0    /* a measurement counts as at most 3x the current score  */

/* send-completion kinds, kept in the top half of wr_id */
#define SP_WR_EAGER 1ULL
#define SP_WR_CTRL  2ULL
#define SP_WR_WRITE 3ULL
#define SP_WR_READ  4ULL

struct sp_hdr {
    uint16_t type;
    uint16_t behind;    /* % of recent messages that were already waiting when the
                           sender of this header called receive (it is "behind")   */
    uint32_t credits;   /* receive slots the sender of this header gives back */
    uint32_t seq;       /* message number, per direction                      */
    uint32_t rkey;
    uint64_t len;       /* total message length                               */
    uint64_t addr;
};

#define SP_HDR    ((size_t)sizeof(struct sp_hdr))
#define SP_STRIDE (SP_HDR + SP_CHUNK)

struct sp_qpinfo {
    uint32_t qpn;
    uint32_t psn;
    uint32_t lid;
    uint8_t gid[16];
};

struct sp_ent {             /* one cached registration */
    uintptr_t lo, hi;
    struct ibv_mr *mr;
    uint64_t used;
    int refs;
};

struct sp_seen {            /* one remembered buffer (no registration) */
    uintptr_t lo, hi;
    uint64_t used;
};

struct sp_in {              /* one arrived data header waiting for sp_recv */
    int slot;
    uint32_t bytes;
};

struct sp_req {             /* one non-blocking send */
    int active, proto, cached, posted;
    uint32_t seq;
    const char *buf;
    size_t len;
    struct ibv_mr *mr;
};

struct sp_stats {
    uint64_t sent[3];       /* messages sent as eager / write / read */
    uint64_t hit, miss, evict, reuse_promote;
    uint64_t reg_n, reg_ns, dereg_n, dereg_ns, late_switch, burst_switch;
    uint64_t explore;       /* learning switch: deliberate tries of the worse protocol */
};

struct sp_arm {             /* learning switch: what one protocol has cost in one situation */
    double cost;            /* ns per byte: best of the first tries, then a moving average */
    uint32_t n;             /* how many times it has been measured */
};

struct sp_lctx {            /* one situation: [0] = eager, [1] = rendezvous */
    struct sp_arm arm[2];
    uint32_t visits;
};

struct sp_trec {            /* one traced decision */
    uint32_t len;
    uint8_t proto, reason, reused, burst, behind;
    float cost_us;          /* time stuck in the library until the next send (-1 = not known yet) */
};

static struct {
    struct ibv_context *ctx;
    struct ibv_pd *pd;
    struct ibv_cq *scq, *rcq;
    struct ibv_qp *qp;
    struct ibv_mr *smr, *rmr, *cmr;
    char *sbuf, *rbuf, *cbuf;
    struct ibv_port_attr pattr;
    char devname[64];
    int port, gid_index, is_eth, rank, rd_atom;
    long page;

    /* send side bookkeeping */
    uint64_t s_idx, c_idx;
    int s_out, c_out, rdma_out;
    int credits;            /* data slots we may still fill at the peer */
    int owed;               /* data slots we have freed but not reported */
    uint32_t send_seq, recv_seq;

    /* arrived data headers, in order */
    struct sp_in inq[SP_RSLOTS];
    uint32_t in_head, in_tail;

    /* control state (one rendezvous in flight per direction) */
    int have_cts;
    struct sp_hdr cts;
    struct sp_req *pend;    /* the rendezvous send in flight, if any */
    uint32_t fin_seq, imm_seq;

    /* policy */
    int proto, rndv, force, last;
    size_t thresh, t_hit, t_miss;
    int tab_ok;                         /* decision table measured at startup? */
    unsigned char tab[2][SP_GRID];      /* [fresh=0 / cached=1][size] -> 1 = rendezvous wins */
    int cache_on, reuse_on, verbose, late_on;
    double my_behind;       /* how often my messages were already waiting for me (0..100) */
    int peer_behind;        /* the same number as last reported by the peer               */
    uint64_t t_exit;        /* when the application last got control back from us         */
    int burst;              /* sends in a row without a receive in between                */
    int burst_on;
    size_t burst_max;
    size_t cache_cap, pinned;
    struct sp_ent cache[SP_CACHE_N];
    struct sp_seen seen[SP_SEEN_N];
    uint64_t tick;

    /* the decision just made (filled by sp_choose) */
    int d_reason, d_reused, d_burst, d_behind, d_arm;
    struct sp_lctx *d_ctx;

    /* the decision still being paid for: time inside the library since that send began */
    int lp_on, lp_arm, lp_trace, lp_recheck;
    size_t lp_len;
    uint64_t lp_ns;
    struct sp_lctx *lp_ctx;

    /* learning switch scores: [buffer reused?][size bucket] */
    struct sp_lctx lrn[2][SP_GRID];

    /* decision trace */
    struct sp_trec *trace;
    int trace_n, trace_cap;

    struct sp_stats st;
} sp;

static const char *sp_proto_names[] = { "eager", "write", "read", "static", "adaptive", "learn" };

static void sp_die(const char *msg) {
    fprintf(stderr, "[smartp2p rank %d] %s\n", sp.rank, msg);
    fflush(stderr);
    MPI_Abort(MPI_COMM_WORLD, 1);
    exit(1);
}

static inline uint64_t sp_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

static inline struct sp_hdr *sp_rslot(int s) { return (struct sp_hdr *)(sp.rbuf + (size_t)s * SP_STRIDE); }
static inline struct sp_hdr *sp_sslot(int s) { return (struct sp_hdr *)(sp.sbuf + (size_t)s * SP_STRIDE); }
static inline struct sp_hdr *sp_cslot(int s) { return (struct sp_hdr *)(sp.cbuf + (size_t)s * SP_HDR); }

/* ------------------------------------------------------------------ */
/* registration: timed wrappers, cache, and the "seen before" list     */
/* ------------------------------------------------------------------ */

#define SP_ACCESS (IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ)

static struct ibv_mr *sp_reg(void *p, size_t len) {
    uint64_t t = sp_now_ns();
    struct ibv_mr *mr = ibv_reg_mr(sp.pd, p, len, SP_ACCESS);
    sp.st.reg_ns += sp_now_ns() - t;
    sp.st.reg_n++;
    if (!mr) sp_die("ibv_reg_mr failed");
    return mr;
}

static void sp_dereg(struct ibv_mr *mr) {
    uint64_t t = sp_now_ns();
    if (ibv_dereg_mr(mr)) sp_die("ibv_dereg_mr failed");
    sp.st.dereg_ns += sp_now_ns() - t;
    sp.st.dereg_n++;
}

static int sp_cache_find(uintptr_t lo, uintptr_t hi) {
    int i;
    for (i = 0; i < SP_CACHE_N; i++)
        if (sp.cache[i].mr && sp.cache[i].lo <= lo && hi <= sp.cache[i].hi) return i;
    return -1;
}

static void sp_cache_drop(int i) {
    sp.pinned -= sp.cache[i].hi - sp.cache[i].lo;
    sp_dereg(sp.cache[i].mr);
    memset(&sp.cache[i], 0, sizeof(sp.cache[i]));
}

/* least recently used entry that nobody is using right now, or -1 */
static int sp_cache_victim(void) {
    int i, v = -1;
    for (i = 0; i < SP_CACHE_N; i++)
        if (sp.cache[i].mr && sp.cache[i].refs == 0 && (v < 0 || sp.cache[i].used < sp.cache[v].used)) v = i;
    return v;
}

/* get a registration covering [p, p+len); *cached says whether to keep it */
static struct ibv_mr *sp_mr_get(const void *p, size_t len, int *cached) {
    uintptr_t lo = (uintptr_t)p, hi = lo + len;
    int i, v;

    *cached = 0;
    if (!sp.cache_on) return sp_reg((void *)p, len);

    i = sp_cache_find(lo, hi);
    if (i >= 0) {
        sp.st.hit++;
        sp.cache[i].refs++;
        sp.cache[i].used = ++sp.tick;
        *cached = 1;
        return sp.cache[i].mr;
    }

    sp.st.miss++;
    lo &= ~((uintptr_t)sp.page - 1);
    hi = (hi + (uintptr_t)sp.page - 1) & ~((uintptr_t)sp.page - 1);

    /* make room: free slot and pinned-bytes cap */
    for (;;) {
        int freeslot = -1;
        for (i = 0; i < SP_CACHE_N; i++) if (!sp.cache[i].mr) { freeslot = i; break; }
        if (freeslot >= 0 && sp.pinned + (hi - lo) <= sp.cache_cap) { i = freeslot; break; }
        v = sp_cache_victim();
        if (v < 0) return sp_reg((void *)p, len);   /* everything busy: don't cache */
        sp_cache_drop(v);
        sp.st.evict++;
    }

    sp.cache[i].mr = sp_reg((void *)lo, hi - lo);
    sp.cache[i].lo = lo;
    sp.cache[i].hi = hi;
    sp.cache[i].refs = 1;
    sp.cache[i].used = ++sp.tick;
    sp.pinned += hi - lo;
    *cached = 1;
    return sp.cache[i].mr;
}

static void sp_mr_put(struct ibv_mr *mr, int cached) {
    int i;
    if (!cached) { sp_dereg(mr); return; }
    for (i = 0; i < SP_CACHE_N; i++)
        if (sp.cache[i].mr == mr) { sp.cache[i].refs--; return; }
    sp_die("cache entry vanished while in use");
}

static int sp_cache_has(const void *p, size_t len) {
    return sp_cache_find((uintptr_t)p, (uintptr_t)p + len) >= 0;
}

/* forget everything overlapping [p, p+len): registrations and the seen list */
static void sp_cache_invalidate(const void *p, size_t len) {
    uintptr_t lo = (uintptr_t)p, hi = lo + len;
    int i;
    for (i = 0; i < SP_CACHE_N; i++) {
        if (sp.cache[i].mr && sp.cache[i].lo < hi && lo < sp.cache[i].hi) {
            if (sp.cache[i].refs) sp_die("invalidating a buffer that is still in use");
            sp_cache_drop(i);
        }
    }
    for (i = 0; i < SP_SEEN_N; i++)
        if (sp.seen[i].hi && sp.seen[i].lo < hi && lo < sp.seen[i].hi)
            memset(&sp.seen[i], 0, sizeof(sp.seen[i]));
}

static void sp_cache_clear(void) {
    int i;
    for (i = 0; i < SP_CACHE_N; i++) if (sp.cache[i].mr) sp_cache_drop(i);
    memset(sp.seen, 0, sizeof(sp.seen));
}

/* has this buffer been sent before? remembers it if not */
static int sp_seen_before(const void *p, size_t len) {
    uintptr_t lo = (uintptr_t)p, hi = lo + len;
    int i, v = 0;
    for (i = 0; i < SP_SEEN_N; i++) {
        if (sp.seen[i].hi && sp.seen[i].lo <= lo && hi <= sp.seen[i].hi) {
            sp.seen[i].used = ++sp.tick;
            return 1;
        }
        if (sp.seen[i].used < sp.seen[v].used) v = i;
    }
    sp.seen[v].lo = lo;
    sp.seen[v].hi = hi;
    sp.seen[v].used = ++sp.tick;
    return 0;
}

__attribute__((unused)) static void *sp_alloc(size_t len) {
    void *p = NULL;
    if (posix_memalign(&p, (size_t)sp.page, len ? len : 1)) sp_die("posix_memalign failed");
    return p;
}

__attribute__((unused)) static void sp_free(void *p, size_t len) {
    if (!p) return;
    sp_cache_invalidate(p, len);
    free(p);
}

/* ------------------------------------------------------------------ */
/* progress engine                                                     */
/* ------------------------------------------------------------------ */

static void sp_post_recv(int slot) {
    struct ibv_sge sge;
    struct ibv_recv_wr wr, *bad = NULL;
    memset(&sge, 0, sizeof(sge));
    sge.addr = (uint64_t)(uintptr_t)sp_rslot(slot);
    sge.length = (uint32_t)SP_STRIDE;
    sge.lkey = sp.rmr->lkey;
    memset(&wr, 0, sizeof(wr));
    wr.wr_id = (uint64_t)slot;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    if (ibv_post_recv(sp.qp, &wr, &bad)) sp_die("ibv_post_recv failed");
}

static void sp_start_write(struct sp_req *r);

static void sp_handle_recv(const struct ibv_wc *wc) {
    int slot = (int)wc->wr_id;
    struct sp_hdr *h;

    if (wc->opcode == IBV_WC_RECV_RDMA_WITH_IMM) {      /* peer finished an RDMA write */
        sp.imm_seq = ntohl(wc->imm_data);
        sp_post_recv(slot);
        return;
    }
    if (wc->opcode != IBV_WC_RECV) sp_die("unexpected receive opcode");
    if (wc->byte_len < SP_HDR) sp_die("short message on the wire");

    h = sp_rslot(slot);
    sp.credits += (int)h->credits;
    sp.peer_behind = h->behind;

    switch (h->type) {
    case SP_H_EAGER:
    case SP_H_RTS_W:
    case SP_H_RTS_R:                                     /* data: keep the slot until sp_recv */
        if (sp.in_tail - sp.in_head >= SP_RSLOTS) sp_die("incoming queue overflow");
        sp.inq[sp.in_tail % SP_RSLOTS].slot = slot;
        sp.inq[sp.in_tail % SP_RSLOTS].bytes = wc->byte_len;
        sp.in_tail++;
        return;
    case SP_H_CTS:
        sp.cts = *h;
        sp.have_cts = 1;
        /* start the RDMA write as soon as anyone drives progress, not only in sp_wait */
        if (sp.pend && sp.pend->proto == SP_P_WRITE && !sp.pend->posted) sp_start_write(sp.pend);
        break;
    case SP_H_FIN:
        sp.fin_seq = h->seq;
        break;
    case SP_H_CREDIT:
        break;
    default:
        sp_die("unknown header type");
    }
    sp_post_recv(slot);                                  /* control: slot goes straight back */
}

static void sp_handle_send(const struct ibv_wc *wc) {
    switch (wc->wr_id >> 32) {
    case SP_WR_EAGER: sp.s_out--; break;
    case SP_WR_CTRL:  sp.c_out--; break;
    case SP_WR_WRITE:
    case SP_WR_READ:  sp.rdma_out--; break;
    default: sp_die("unknown send completion");
    }
}

static void sp_progress(void) {
    struct ibv_wc wc[16];
    int n, i;

    n = ibv_poll_cq(sp.scq, 16, wc);
    if (n < 0) sp_die("send CQ poll failed");
    for (i = 0; i < n; i++) {
        if (wc[i].status != IBV_WC_SUCCESS) {
            fprintf(stderr, "[smartp2p rank %d] send completion error: %s\n", sp.rank, ibv_wc_status_str(wc[i].status));
            sp_die("send completion error");
        }
        sp_handle_send(&wc[i]);
    }

    n = ibv_poll_cq(sp.rcq, 16, wc);
    if (n < 0) sp_die("recv CQ poll failed");
    for (i = 0; i < n; i++) {
        if (wc[i].status != IBV_WC_SUCCESS) {
            fprintf(stderr, "[smartp2p rank %d] recv completion error: %s\n", sp.rank, ibv_wc_status_str(wc[i].status));
            sp_die("recv completion error");
        }
        sp_handle_recv(&wc[i]);
    }
}

/* small control message (RTS, CTS, FIN, CREDIT); RTS also uses a data credit */
static void sp_send_ctrl(uint32_t type, uint32_t seq, uint64_t len, uint64_t addr, uint32_t rkey, int use_credit) {
    struct ibv_sge sge;
    struct ibv_send_wr wr, *bad = NULL;
    struct sp_hdr *h;
    int s;

    while (sp.c_out >= SP_CSLOTS || (use_credit && sp.credits <= 0)) sp_progress();
    if (use_credit) sp.credits--;

    s = (int)(sp.c_idx % SP_CSLOTS);
    h = sp_cslot(s);
    h->type = type;
    h->seq = seq;
    h->len = len;
    h->addr = addr;
    h->rkey = rkey;
    h->credits = (uint32_t)sp.owed;
    h->behind = (uint16_t)sp.my_behind;
    sp.owed = 0;

    memset(&sge, 0, sizeof(sge));
    sge.addr = (uint64_t)(uintptr_t)h;
    sge.length = (uint32_t)SP_HDR;
    sge.lkey = sp.cmr->lkey;
    memset(&wr, 0, sizeof(wr));
    wr.wr_id = (SP_WR_CTRL << 32) | (uint64_t)s;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = IBV_WR_SEND;
    wr.send_flags = IBV_SEND_SIGNALED;
    if (ibv_post_send(sp.qp, &wr, &bad)) sp_die("control ibv_post_send failed");
    sp.c_out++;
    sp.c_idx++;
}

/* a data slot has been read: hand it back, and report freed slots in batches */
static void sp_release_slot(int slot) {
    sp_post_recv(slot);
    sp.owed++;
    if (sp.owed >= (SP_RSLOTS - SP_RESERVE) / 2) sp_send_ctrl(SP_H_CREDIT, 0, 0, 0, 0, 0);
}

static struct sp_in sp_next_incoming(void) {
    struct sp_in in;
    while (sp.in_head == sp.in_tail) sp_progress();
    in = sp.inq[sp.in_head % SP_RSLOTS];
    sp.in_head++;
    return in;
}

/* ------------------------------------------------------------------ */
/* the three protocols                                                 */
/* ------------------------------------------------------------------ */

/* eager: copy chunks into pre-registered slots and send; returns at once */
static void sp_eager_send(const char *buf, size_t len, uint32_t seq) {
    size_t off = 0;
    do {
        size_t n = (len - off) < SP_CHUNK ? (len - off) : SP_CHUNK;
        int s;
        struct sp_hdr *h;
        struct ibv_sge sge;
        struct ibv_send_wr wr, *bad = NULL;

        while (sp.s_out >= SP_SSLOTS || sp.credits <= 0) sp_progress();
        sp.credits--;

        s = (int)(sp.s_idx % SP_SSLOTS);
        h = sp_sslot(s);
        h->type = SP_H_EAGER;
        h->seq = seq;
        h->len = len;
        h->addr = 0;
        h->rkey = 0;
        h->credits = (uint32_t)sp.owed;
        h->behind = (uint16_t)sp.my_behind;
        sp.owed = 0;
        if (n) memcpy((char *)h + SP_HDR, buf + off, n);

        memset(&sge, 0, sizeof(sge));
        sge.addr = (uint64_t)(uintptr_t)h;
        sge.length = (uint32_t)(SP_HDR + n);
        sge.lkey = sp.smr->lkey;
        memset(&wr, 0, sizeof(wr));
        wr.wr_id = (SP_WR_EAGER << 32) | (uint64_t)s;
        wr.sg_list = &sge;
        wr.num_sge = 1;
        wr.opcode = IBV_WR_SEND;
        wr.send_flags = IBV_SEND_SIGNALED;
        if (ibv_post_send(sp.qp, &wr, &bad)) sp_die("eager ibv_post_send failed");
        sp.s_out++;
        sp.s_idx++;
        off += n;
    } while (off < len);
}

static size_t sp_eager_recv(char *buf, size_t cap, struct sp_in in) {
    struct sp_hdr *h = sp_rslot(in.slot);
    uint32_t seq = h->seq;
    size_t total = (size_t)h->len, off = 0;

    if (total > cap) sp_die("eager message larger than the receive buffer");
    for (;;) {
        size_t n = in.bytes - SP_HDR;
        if (off + n > total) sp_die("eager chunk overruns the message");
        if (n) memcpy(buf + off, (char *)h + SP_HDR, n);
        off += n;
        sp_release_slot(in.slot);
        if (off >= total) break;
        in = sp_next_incoming();
        h = sp_rslot(in.slot);
        if (h->type != SP_H_EAGER || h->seq != seq) sp_die("eager chunks out of order");
    }
    return total;
}

static void sp_post_rdma(enum ibv_wr_opcode op, uint64_t kind, void *local, size_t len, uint32_t lkey,
                         uint64_t raddr, uint32_t rkey, uint32_t imm) {
    struct ibv_sge sge;
    struct ibv_send_wr wr, *bad = NULL;
    memset(&sge, 0, sizeof(sge));
    sge.addr = (uint64_t)(uintptr_t)local;
    sge.length = (uint32_t)len;
    sge.lkey = lkey;
    memset(&wr, 0, sizeof(wr));
    wr.wr_id = kind << 32;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = op;
    wr.send_flags = IBV_SEND_SIGNALED;
    wr.imm_data = htonl(imm);
    wr.wr.rdma.remote_addr = raddr;
    wr.wr.rdma.rkey = rkey;
    if (ibv_post_send(sp.qp, &wr, &bad)) sp_die("RDMA ibv_post_send failed");
    sp.rdma_out++;
}

/* rendezvous, receiver side for both flavours */
static size_t sp_rndv_recv(char *buf, size_t cap, struct sp_in in) {
    struct sp_hdr h = *sp_rslot(in.slot);
    struct ibv_mr *mr;
    int cached;

    if ((size_t)h.len > cap) sp_die("rendezvous message larger than the receive buffer");
    sp_release_slot(in.slot);
    mr = sp_mr_get(buf, (size_t)h.len, &cached);

    if (h.type == SP_H_RTS_W) {
        sp_send_ctrl(SP_H_CTS, h.seq, h.len, (uint64_t)(uintptr_t)buf, mr->rkey, 0);
        while (sp.imm_seq != h.seq) sp_progress();
    } else {
        sp_post_rdma(IBV_WR_RDMA_READ, SP_WR_READ, buf, (size_t)h.len, mr->lkey, h.addr, h.rkey, 0);
        while (sp.rdma_out) sp_progress();
        sp_send_ctrl(SP_H_FIN, h.seq, 0, 0, 0, 0);
    }
    sp_mr_put(mr, cached);
    return (size_t)h.len;
}

/* ------------------------------------------------------------------ */
/* the decision                                                        */
/* ------------------------------------------------------------------ */

/* nearest calibration size (on a log scale) */
static int sp_bucket(size_t len) {
    int i;
    for (i = SP_GRID - 1; i > 0 && len < sp_grid[i]; i--) { }
    if (i < SP_GRID - 1 && (double)len >= (double)sp_grid[i] * 1.41421356) i++;
    return i;
}

static int sp_want_rndv(int cached, size_t len) {
    if (sp.tab_ok) return sp.tab[cached][sp_bucket(len)];
    return len >= (cached ? sp.t_hit : sp.t_miss);
}

/*
 * The learning switch (a two-armed bandit per situation).
 *
 * Situation: which size range the message falls in (the 9 sizes 16K..4M, nearest
 * on a log scale) and whether this buffer was sent before (registered in the
 * cache, or on the seen list). That is 2 x 9 = 18 situations, each with two
 * scores: [0] eager, [1] rendezvous.
 *
 *   1. Try both:  the first SP_L_INIT visits alternate eager / rendezvous. Each
 *                 score starts as the better of its tries, so a one-off cost
 *                 (registering a reused buffer the first time) is not held
 *                 against rendezvous forever.
 *   2. Use:       after that, pick the protocol with the lower score, and fold
 *                 every new measurement into that score (moving average).
 *   3. Re-check:  on visit 8, 16, 32, 64 and then every 64th, use the other
 *                 protocol once, in case things have changed. If it now looks
 *                 faster than the one in use, it takes over at once (its score
 *                 becomes that measurement) and keeps the job only while its
 *                 moving average stays lower.
 *
 * Everything else (bursts, a busy receiver, registration costs) is not modelled:
 * it shows up in the measured times. Messages of SP_SMALL or less stay eager.
 */
static int sp_learn_choose(const void *buf, size_t len) {
    int reused = sp.cache_on && (sp_cache_has(buf, len) || sp_seen_before(buf, len));
    struct sp_lctx *c = &sp.lrn[reused][sp_bucket(len)];
    int arm;

    sp.d_reused = reused;
    sp.d_burst = sp.burst >= 1;                     /* recorded for the trace only */
    sp.d_behind = sp.peer_behind > 50;
    c->visits++;
    if (c->arm[0].n < SP_L_INIT || c->arm[1].n < SP_L_INIT) {
        arm = c->arm[1].n < c->arm[0].n;            /* 1. try both: eager first, then alternate */
        sp.d_reason = SP_R_EXPLORE;
    } else {
        int best = c->arm[1].cost < c->arm[0].cost;
        if ((c->visits & (c->visits - 1)) == 0 || c->visits % 64 == 0) {
            arm = !best;                            /* 3. re-check the other one */
            sp.d_reason = SP_R_EXPLORE;
            sp.st.explore++;
        } else {
            arm = best;                             /* 2. use the better one */
            sp.d_reason = SP_R_LEARNED;
        }
    }
    sp.d_ctx = c;
    sp.d_arm = arm;
    return arm ? sp.rndv : SP_P_EAGER;
}

/* a finished decision's cost x (ns per byte) goes into the score of the protocol used */
static void sp_learn_update(struct sp_lctx *c, int arm, double x, int recheck) {
    struct sp_arm *a = &c->arm[arm], *other = &c->arm[!arm];
    if (a->n < SP_L_INIT) {                         /* 1. still trying: keep the best try */
        if (a->n == 0 || x < a->cost) a->cost = x;
    } else if (recheck && x < other->cost) {
        a->cost = x;                                /* 3. re-check came out faster: it takes over */
    } else {
        if (x > SP_L_CLIP * a->cost) x = SP_L_CLIP * a->cost;   /* one stray spike can't ruin a score */
        a->cost += SP_L_ALPHA * (x - a->cost);      /* 2. moving average */
    }
    a->n++;
}

static int sp_choose(const void *buf, size_t len) {
    int p;

    sp.d_reason = SP_R_FIXED;
    sp.d_reused = sp.d_burst = sp.d_behind = sp.d_arm = 0;
    sp.d_ctx = NULL;
    if (len == 0) return SP_P_EAGER;
    if (sp.force >= 0) return sp.force;

    switch (sp.proto) {
    case SP_P_EAGER: return SP_P_EAGER;
    case SP_P_WRITE: return SP_P_WRITE;
    case SP_P_READ:  return SP_P_READ;
    case SP_P_STATIC: return len >= sp.thresh ? sp.rndv : SP_P_EAGER;
    default: break;
    }

    sp.d_reason = SP_R_SMALL;
    if (len <= SP_SMALL) return SP_P_EAGER;
    if (sp.proto == SP_P_LEARN) return sp_learn_choose(buf, len);

    /* adaptive: look up what won at this size, for a registered or a fresh buffer */
    {
        int hit = sp.cache_on && sp_cache_has(buf, len);
        sp.d_reused = hit;
        if (hit) {
            p = sp_want_rndv(1, len) ? sp.rndv : SP_P_EAGER;
            sp.d_reason = SP_R_TAB_HIT;
        } else if (sp_want_rndv(0, len)) {
            p = sp.rndv;                                               /* wins even paying registration now */
            sp.d_reason = SP_R_TAB_NEW;
        } else if (sp.cache_on && sp.reuse_on && sp_want_rndv(1, len) && sp_seen_before(buf, len)) {
            sp.st.reuse_promote++;                                     /* second visit: register it, */
            p = sp.rndv;                                               /* later visits will be hits  */
            sp.d_reason = SP_R_SECOND;
            sp.d_reused = 1;
        } else {
            p = SP_P_EAGER;
            sp.d_reason = SP_R_TAB_NEW;
        }
    }
    sp.d_burst = sp.burst >= 1;
    sp.d_behind = sp.peer_behind > 50;

    /* the receiver says it is behind (our messages usually wait for it): a
       rendezvous would make us wait for it too, so park the message in its eager
       slots instead (if they are all full, eager waits for the next free slot,
       which is still better than an RTS queued behind every unread message) */
    if (p != SP_P_EAGER && sp.late_on && sp.peer_behind > 50) {
        sp.st.late_switch++;
        sp.d_reason = SP_R_BEHIND;
        return SP_P_EAGER;
    }

    /* a burst of sends with no receive in between is a bandwidth situation: the
       calibration measured ping-pong latency, but here eager's pipelining wins
       because each rendezvous would stop for its own handshake */
    if (p != SP_P_EAGER && sp.burst_on && sp.burst >= 1 && len <= sp.burst_max) {
        sp.st.burst_switch++;
        sp.d_reason = SP_R_BURST;
        return SP_P_EAGER;
    }
    return p;
}

/* ------------------------------------------------------------------ */
/* decision bookkeeping: what each choice cost, and the trace          */
/* ------------------------------------------------------------------ */

/* the next send has started: the previous decision is fully paid for */
static void sp_decision_close(void) {
    if (!sp.lp_on) return;
    if (sp.lp_ctx) sp_learn_update(sp.lp_ctx, sp.lp_arm, (double)sp.lp_ns / (double)sp.lp_len, sp.lp_recheck);
    if (sp.lp_trace >= 0 && sp.lp_trace < sp.trace_n) sp.trace[sp.lp_trace].cost_us = (float)(sp.lp_ns / 1000.0);
    sp.lp_on = 0;
}

static void sp_decision_open(size_t len, int proto) {
    sp.lp_on = 1;
    sp.lp_ns = 0;
    sp.lp_len = len ? len : 1;
    sp.lp_ctx = sp.d_ctx;                 /* only the learning switch scores its decisions */
    sp.lp_arm = sp.d_arm;
    sp.lp_recheck = sp.d_reason == SP_R_EXPLORE;
    sp.lp_trace = -1;
    if (sp.trace && sp.trace_n < sp.trace_cap) {
        struct sp_trec *t = &sp.trace[sp.trace_n];
        t->len = (uint32_t)len;
        t->proto = (uint8_t)proto;
        t->reason = (uint8_t)sp.d_reason;
        t->reused = (uint8_t)sp.d_reused;
        t->burst = (uint8_t)sp.d_burst;
        t->behind = (uint8_t)sp.d_behind;
        t->cost_us = -1.0f;
        sp.lp_trace = sp.trace_n++;
    }
}

/* time spent inside the library counts against the decision being paid for */
static inline void sp_decision_charge(uint64_t t0) {
    if (sp.lp_on) sp.lp_ns += sp_now_ns() - t0;
}

__attribute__((unused)) static void sp_trace_start(int cap) {
    free(sp.trace);
    sp.trace = (struct sp_trec *)calloc((size_t)cap, sizeof(struct sp_trec));
    sp.trace_cap = sp.trace ? cap : 0;
    sp.trace_n = 0;
}

__attribute__((unused)) static void sp_trace_stop(void) {
    free(sp.trace);
    sp.trace = NULL;
    sp.trace_n = sp.trace_cap = 0;
}

/* one line per decision; the last one shows -1 (its cost is not known until the next send) */
__attribute__((unused)) static void sp_trace_dump(const char *tag) {
    int i;
    for (i = 0; i < sp.trace_n; i++) {
        const struct sp_trec *t = &sp.trace[i];
        printf("T %s %d %u %d %d %d %s %s %.2f\n", tag, i, t->len, t->reused, t->burst, t->behind,
               t->proto == SP_P_EAGER ? "eager" : "rndv", sp_reason_names[t->reason], t->cost_us);
    }
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* public send / recv                                                  */
/* ------------------------------------------------------------------ */

/*
 * Non-blocking send. One may be outstanding at a time. Nothing moves in the
 * background on its own: with RDMA-Write rendezvous the transfer only starts
 * when the sender comes back (sp_wait or sp_poll) and sees the CTS; with
 * RDMA-Read rendezvous the receiver pulls the data by itself. That difference
 * is exactly what the overlap test measures.
 *
 *   write rendezvous: RTS -> (receiver) CTS -> RDMA write with immediate
 *   read rendezvous : RTS carrying our address -> (receiver) RDMA read -> FIN
 */
static void sp_isend(const void *buf, size_t len, struct sp_req *r) {
    uint64_t t0;

    sp_decision_close();                            /* the previous send's bill is complete */
    t0 = sp_now_ns();
    memset(r, 0, sizeof(*r));
    r->seq = ++sp.send_seq;
    r->proto = sp_choose(buf, len);
    sp_decision_open(len, r->proto);
    sp.burst++;
    r->buf = (const char *)buf;
    r->len = len;
    sp.last = r->proto;
    sp.st.sent[r->proto]++;

    if (r->proto == SP_P_EAGER) {                   /* copied out already: done */
        sp_eager_send(r->buf, len, r->seq);
        sp_decision_charge(t0);
        return;
    }
    r->mr = sp_mr_get(buf, len, &r->cached);
    r->active = 1;
    sp.pend = r;
    if (r->proto == SP_P_WRITE) sp_send_ctrl(SP_H_RTS_W, r->seq, len, 0, 0, 1);
    else sp_send_ctrl(SP_H_RTS_R, r->seq, len, (uint64_t)(uintptr_t)buf, r->mr->rkey, 1);
    sp_decision_charge(t0);
}

static void sp_start_write(struct sp_req *r) {
    sp.have_cts = 0;
    if (sp.cts.seq != r->seq || sp.cts.len != r->len) sp_die("CTS does not match the RTS");
    sp_post_rdma(IBV_WR_RDMA_WRITE_WITH_IMM, SP_WR_WRITE, (void *)r->buf, r->len, r->mr->lkey,
                 sp.cts.addr, sp.cts.rkey, r->seq);
    r->posted = 1;
}

static void sp_wait(struct sp_req *r) {
    uint64_t t0;
    if (!r->active) return;
    t0 = sp_now_ns();
    if (r->proto == SP_P_WRITE) {
        while (!r->posted) sp_progress();           /* progress posts the write when the CTS lands */
        while (sp.rdma_out) sp_progress();
    } else {
        while (sp.fin_seq != r->seq) sp_progress();
    }
    sp_mr_put(r->mr, r->cached);
    r->active = 0;
    sp.pend = NULL;
    sp_decision_charge(t0);
}

/* give the library a chance to react to control messages (e.g. from a compute loop) */
__attribute__((unused)) static void sp_poll(void) { sp_progress(); }

static int sp_send(const void *buf, size_t len) {
    struct sp_req r;
    sp_isend(buf, len, &r);
    sp_wait(&r);
    sp.t_exit = sp_now_ns();
    return 0;
}

static int sp_recv(void *buf, size_t cap, size_t *got) {
    struct sp_in in;
    struct sp_hdr *h;
    size_t n;
    int waiting, away;
    uint64_t t0 = sp_now_ns();

    /* Was the message already here before we asked for it, after we had been away
       doing our own work (> 5 us outside the library)? Then we are behind. A message
       that landed while we were still inside the library (e.g. finishing our own
       send) does not count. */
    sp_progress();
    waiting = sp.in_head != sp.in_tail;
    away = sp.t_exit && (sp_now_ns() - sp.t_exit) > 5000;
    sp.my_behind = 0.875 * sp.my_behind + 0.125 * ((waiting && away) ? 100.0 : 0.0);
    sp.burst = 0;

    in = sp_next_incoming();
    h = sp_rslot(in.slot);

    if (h->seq != sp.recv_seq + 1) sp_die("message arrived out of sequence");
    sp.recv_seq = h->seq;

    if (h->type == SP_H_EAGER) n = sp_eager_recv((char *)buf, cap, in);
    else if (h->type == SP_H_RTS_W || h->type == SP_H_RTS_R) n = sp_rndv_recv((char *)buf, cap, in);
    else { sp_die("bad header at the head of the incoming queue"); n = 0; }

    if (got) *got = n;
    sp.t_exit = sp_now_ns();
    sp_decision_charge(t0);                         /* waiting for the reply is part of the bill */
    return 0;
}

/* drop-in replacements with MPI's argument lists (peer/tag are ignored: 2 ranks, in order) */
__attribute__((unused)) static int sp_mpi_send(const void *buf, int count, MPI_Datatype dt, int dest, int tag, MPI_Comm comm) {
    int ts = 0;
    (void)dest; (void)tag; (void)comm;
    MPI_Type_size(dt, &ts);
    return sp_send(buf, (size_t)count * (size_t)ts);
}

__attribute__((unused)) static int sp_mpi_recv(void *buf, int count, MPI_Datatype dt, int source, int tag, MPI_Comm comm, MPI_Status *st) {
    int ts = 0;
    (void)comm;
    MPI_Type_size(dt, &ts);
    sp_recv(buf, (size_t)count * (size_t)ts, NULL);
    if (st != MPI_STATUS_IGNORE) { st->MPI_SOURCE = source; st->MPI_TAG = tag; st->MPI_ERROR = MPI_SUCCESS; }
    return MPI_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* runtime controls and stats                                          */
/* ------------------------------------------------------------------ */

static int sp_proto_from_name(const char *s) {
    int i;
    for (i = 0; i < SP_NPROTO; i++) if (strcmp(s, sp_proto_names[i]) == 0) return i;
    return -1;
}

__attribute__((unused)) static int sp_set_proto(const char *name) {
    int p = sp_proto_from_name(name);
    if (p < 0) return -1;
    sp.proto = p;
    return 0;
}

__attribute__((unused)) static void sp_set_thresh(size_t t) { sp.thresh = t; }

__attribute__((unused)) static void sp_set_cache(int on) {
    if (!on) sp_cache_clear();
    sp.cache_on = on;
}

static void sp_reset_stats(void) { memset(&sp.st, 0, sizeof(sp.st)); }

/* forget learned runtime state (cache, seen list, lateness, learned scores), e.g. between experiments */
__attribute__((unused)) static void sp_reset_learning(void) {
    sp_cache_clear();
    memset(sp.lrn, 0, sizeof(sp.lrn));
    sp.lp_on = 0;
    sp.my_behind = 0;
    sp.peer_behind = 0;
    sp.burst = 0;
    sp.t_exit = 0;
}

__attribute__((unused)) static void sp_print_stats(const char *tag) {
    printf("# stats[%s] rank=%d eager=%llu write=%llu read=%llu hit=%llu miss=%llu evict=%llu "
           "reuse_promote=%llu late_switch=%llu burst_switch=%llu explore=%llu reg_n=%llu reg_avg_us=%.2f dereg_n=%llu dereg_avg_us=%.2f\n",
           tag, sp.rank,
           (unsigned long long)sp.st.sent[0], (unsigned long long)sp.st.sent[1], (unsigned long long)sp.st.sent[2],
           (unsigned long long)sp.st.hit, (unsigned long long)sp.st.miss, (unsigned long long)sp.st.evict,
           (unsigned long long)sp.st.reuse_promote, (unsigned long long)sp.st.late_switch,
           (unsigned long long)sp.st.burst_switch, (unsigned long long)sp.st.explore,
           (unsigned long long)sp.st.reg_n, sp.st.reg_n ? sp.st.reg_ns / 1000.0 / sp.st.reg_n : 0.0,
           (unsigned long long)sp.st.dereg_n, sp.st.dereg_n ? sp.st.dereg_ns / 1000.0 / sp.st.dereg_n : 0.0);
    fflush(stdout);
}

static size_t sp_env_size(const char *name, size_t dflt) {
    const char *v = getenv(name);
    if (!v || !*v) return dflt;
    if (strcmp(v, "inf") == 0) return SP_INF;
    return (size_t)strtoull(v, NULL, 10);
}

static void sp_fmt_size(size_t v, char *out, size_t n) {
    if (v == SP_INF) snprintf(out, n, "never");
    else snprintf(out, n, "%zu", v);
}

/* ------------------------------------------------------------------ */
/* startup calibration: time eager vs rendezvous, cached and uncached  */
/* ------------------------------------------------------------------ */

/* best one-way time of a short ping-pong; fresh=1 drops the registration before
   every round (outside the clock), so each message pays a registration miss */
static double sp_pingpong_us(char *buf, size_t len, int force, int fresh, int iters) {
    double best = 1e30;
    int i;

    sp.force = force;
    MPI_Barrier(MPI_COMM_WORLD);
    for (i = 0; i < iters + 2; i++) {
        uint64_t t0;
        if (fresh) { sp_cache_invalidate(buf, len); MPI_Barrier(MPI_COMM_WORLD); }
        t0 = sp_now_ns();
        if (sp.rank == 0) { sp_send(buf, len); sp_recv(buf, len, NULL); }
        else { sp_recv(buf, len, NULL); sp_send(buf, len); }
        if (i >= 2) {                                   /* first two are warm-up */
            double us = (sp_now_ns() - t0) / 2000.0;
            if (us < best) best = us;
        }
    }
    sp.force = -1;
    return best;
}

/*
 * Measure eager vs rendezvous at 9 sizes, once with a registered buffer and
 * once with a fresh one, and keep a table of which protocol won. A table and
 * not a single switch point, because with fresh buffers rendezvous can win in
 * a middle window and lose again for very large messages.
 * Rendezvous must win by 2% to be chosen (noise margin).
 */
static void sp_calibrate(void) {
    size_t maxsz = sp_grid[SP_GRID - 1];
    double e[SP_GRID], h[SP_GRID], m[SP_GRID];
    unsigned char t[2 * SP_GRID];
    char *buf;
    int i, cache_saved = sp.cache_on;

    /* straight from the OS, so the calibration does not change malloc's later behaviour */
    buf = (char *)mmap(NULL, maxsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) sp_die("calibration mmap failed");
    memset(buf, 0x5a, maxsz);
    sp.cache_on = 1;

    for (i = 0; i < SP_GRID; i++) {
        int it = sp_grid[i] >= 1048576 ? 6 : 12;
        e[i] = sp_pingpong_us(buf, sp_grid[i], SP_P_EAGER, 0, it);
        h[i] = sp_pingpong_us(buf, sp_grid[i], sp.rndv, 0, it);
        m[i] = sp_pingpong_us(buf, sp_grid[i], sp.rndv, 1, it);
    }
    if (sp.rank == 0) {
        for (i = 0; i < SP_GRID; i++) {
            t[i] = m[i] < 0.98 * e[i];
            t[SP_GRID + i] = h[i] < 0.98 * e[i];
        }
        if (sp.verbose) {
            printf("# calibration (one-way us, best of runs)\n#   %10s %10s %12s %12s\n", "size", "eager", "rndv_cached", "rndv_fresh");
            for (i = 0; i < SP_GRID; i++) printf("#   %10zu %10.2f %12.2f %12.2f\n", sp_grid[i], e[i], h[i], m[i]);
        }
    }
    MPI_Bcast(t, 2 * SP_GRID, MPI_UNSIGNED_CHAR, 0, MPI_COMM_WORLD);
    for (i = 0; i < SP_GRID; i++) { sp.tab[0][i] = t[i]; sp.tab[1][i] = t[SP_GRID + i]; }
    sp.tab_ok = !getenv("SP_T_HIT") && !getenv("SP_T_MISS");

    sp_cache_invalidate(buf, maxsz);
    munmap(buf, maxsz);
    sp_cache_clear();
    sp.cache_on = cache_saved;
    sp.my_behind = 0;
    sp.peer_behind = 0;
    sp.burst = 0;
    sp.lp_on = 0;
    sp_reset_stats();
}

/* "EERRRRRRR" style summary of a decision row, or a threshold */
static void sp_fmt_choice(int cached, char *out, size_t n) {
    int i;
    if (sp.tab_ok && n > SP_GRID) {
        for (i = 0; i < SP_GRID; i++) out[i] = sp.tab[cached][i] ? 'R' : 'E';
        out[SP_GRID] = 0;
    } else {
        sp_fmt_size(cached ? sp.t_hit : sp.t_miss, out, n);
    }
}

/* ------------------------------------------------------------------ */
/* setup and teardown                                                  */
/* ------------------------------------------------------------------ */

static void sp_open_device(void) {
    struct ibv_device **list;
    struct ibv_device *dev = NULL;
    const char *want = getenv("SP_DEV");
    int num = 0, i;

    sp.port = (int)sp_env_size("SP_PORT", 1);
    sp.gid_index = (int)sp_env_size("SP_GID", 0);

    list = ibv_get_device_list(&num);
    if (!list || num == 0) sp_die("no RDMA devices found");
    for (i = 0; i < num && !dev; i++) {
        const char *n = ibv_get_device_name(list[i]);
        struct ibv_context *c;
        struct ibv_port_attr pa;
        if (want) { if (strcmp(n, want) == 0) dev = list[i]; continue; }
        c = ibv_open_device(list[i]);
        if (!c) continue;
        if (!ibv_query_port(c, (uint8_t)sp.port, &pa) && pa.state == IBV_PORT_ACTIVE) dev = list[i];
        ibv_close_device(c);
    }
    if (!dev) dev = list[0];

    snprintf(sp.devname, sizeof(sp.devname), "%s", ibv_get_device_name(dev));
    sp.ctx = ibv_open_device(dev);
    ibv_free_device_list(list);
    if (!sp.ctx) sp_die("ibv_open_device failed");
    if (ibv_query_port(sp.ctx, (uint8_t)sp.port, &sp.pattr)) sp_die("ibv_query_port failed");
    sp.is_eth = (sp.pattr.link_layer == IBV_LINK_LAYER_ETHERNET);
}

static void sp_connect(const struct sp_qpinfo *local, const struct sp_qpinfo *remote) {
    struct ibv_qp_attr a;

    memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_RTR;
    a.path_mtu = sp.pattr.active_mtu;
    a.dest_qp_num = remote->qpn;
    a.rq_psn = remote->psn;
    a.max_dest_rd_atomic = (uint8_t)sp.rd_atom;       /* RDMA reads we serve */
    a.min_rnr_timer = 1;
    a.ah_attr.port_num = (uint8_t)sp.port;
    if (sp.is_eth) {
        a.ah_attr.is_global = 1;
        memcpy(a.ah_attr.grh.dgid.raw, remote->gid, 16);
        a.ah_attr.grh.sgid_index = (uint8_t)sp.gid_index;
        a.ah_attr.grh.hop_limit = 1;
    } else {
        a.ah_attr.dlid = (uint16_t)remote->lid;
    }
    if (ibv_modify_qp(sp.qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
                                 IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER))
        sp_die("modify QP to RTR failed");

    memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_RTS;
    a.timeout = 14;
    a.retry_cnt = 7;
    a.rnr_retry = 7;
    a.sq_psn = local->psn;
    a.max_rd_atomic = (uint8_t)sp.rd_atom;            /* RDMA reads we issue */
    if (ibv_modify_qp(sp.qp, &a, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
                                 IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC))
        sp_die("modify QP to RTS failed");
}

static int sp_init(void) {
    struct ibv_qp_init_attr qia;
    struct ibv_qp_attr a;
    struct ibv_device_attr da;
    struct sp_qpinfo local, remote;
    union ibv_gid gid;
    size_t sring = (size_t)SP_SSLOTS * SP_STRIDE, rring = (size_t)SP_RSLOTS * SP_STRIDE;
    const char *v;
    char th[32], tm[32], ts[32];
    int size, peer, i;

    memset(&sp, 0, sizeof(sp));
    MPI_Comm_rank(MPI_COMM_WORLD, &sp.rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);
    if (size != 2) sp_die("smartp2p needs exactly 2 MPI ranks");
    peer = 1 - sp.rank;
    sp.page = sysconf(_SC_PAGESIZE);
    if (sp.page <= 0) sp.page = 4096;

    /* policy settings */
    sp.force = -1;
    v = getenv("SP_PROTO");
    sp.proto = v ? sp_proto_from_name(v) : SP_P_ADAPT;
    if (sp.proto < 0) sp_die("SP_PROTO must be eager|write|read|static|adaptive|learn");
    v = getenv("SP_RNDV");
    sp.rndv = (v && strcmp(v, "read") == 0) ? SP_P_READ : SP_P_WRITE;
    sp.thresh = sp_env_size("SP_THRESH", 16384);
    sp.cache_on = (int)sp_env_size("SP_CACHE", 1);
    sp.cache_cap = sp_env_size("SP_CACHE_MB", 1024) << 20;
    sp.reuse_on = (int)sp_env_size("SP_REUSE", 1);
    sp.verbose = (int)sp_env_size("SP_VERBOSE", 0);
    sp.t_hit = sp_env_size("SP_T_HIT", 262144);
    sp.t_miss = sp_env_size("SP_T_MISS", SP_INF);
    sp.late_on = (int)sp_env_size("SP_LATE", 1);
    sp.burst_on = (int)sp_env_size("SP_BURST", 1);
    sp.burst_max = sp_env_size("SP_BURST_MAX", 1048576);

    sp_open_device();
    if (ibv_query_device(sp.ctx, &da)) sp_die("ibv_query_device failed");
    sp.rd_atom = da.max_qp_rd_atom < da.max_qp_init_rd_atom ? da.max_qp_rd_atom : da.max_qp_init_rd_atom;
    if (sp.rd_atom > 16) sp.rd_atom = 16;
    if (sp.rd_atom < 1) sp.rd_atom = 1;

    sp.pd = ibv_alloc_pd(sp.ctx);
    if (!sp.pd) sp_die("ibv_alloc_pd failed");

    if (posix_memalign((void **)&sp.sbuf, (size_t)sp.page, sring) ||
        posix_memalign((void **)&sp.rbuf, (size_t)sp.page, rring) ||
        posix_memalign((void **)&sp.cbuf, (size_t)sp.page, (size_t)sp.page))
        sp_die("posix_memalign failed");
    memset(sp.sbuf, 0, sring);
    memset(sp.rbuf, 0, rring);
    memset(sp.cbuf, 0, (size_t)sp.page);

    sp.smr = ibv_reg_mr(sp.pd, sp.sbuf, sring, IBV_ACCESS_LOCAL_WRITE);
    sp.rmr = ibv_reg_mr(sp.pd, sp.rbuf, rring, IBV_ACCESS_LOCAL_WRITE);
    sp.cmr = ibv_reg_mr(sp.pd, sp.cbuf, (size_t)sp.page, IBV_ACCESS_LOCAL_WRITE);
    if (!sp.smr || !sp.rmr || !sp.cmr) sp_die("bounce buffer registration failed");

    sp.scq = ibv_create_cq(sp.ctx, 256, NULL, NULL, 0);
    sp.rcq = ibv_create_cq(sp.ctx, 256, NULL, NULL, 0);
    if (!sp.scq || !sp.rcq) sp_die("ibv_create_cq failed");

    memset(&qia, 0, sizeof(qia));
    qia.send_cq = sp.scq;
    qia.recv_cq = sp.rcq;
    qia.qp_type = IBV_QPT_RC;
    qia.cap.max_send_wr = SP_SSLOTS + SP_CSLOTS + 16;
    qia.cap.max_recv_wr = SP_RSLOTS;
    qia.cap.max_send_sge = 1;
    qia.cap.max_recv_sge = 1;
    sp.qp = ibv_create_qp(sp.pd, &qia);
    if (!sp.qp) sp_die("ibv_create_qp failed");

    memset(&a, 0, sizeof(a));
    a.qp_state = IBV_QPS_INIT;
    a.port_num = (uint8_t)sp.port;
    a.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
    if (ibv_modify_qp(sp.qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS))
        sp_die("modify QP to INIT failed");

    memset(&gid, 0, sizeof(gid));
    if (sp.is_eth && ibv_query_gid(sp.ctx, (uint8_t)sp.port, sp.gid_index, &gid)) sp_die("ibv_query_gid failed");

    srand48((long)time(NULL) ^ ((long)getpid() << 8) ^ sp.rank);
    memset(&local, 0, sizeof(local));
    local.qpn = sp.qp->qp_num;
    local.psn = (uint32_t)(lrand48() & 0xffffff);
    local.lid = sp.pattr.lid;
    memcpy(local.gid, gid.raw, 16);
    MPI_Sendrecv(&local, sizeof(local), MPI_BYTE, peer, 777, &remote, sizeof(remote), MPI_BYTE, peer, 777,
                 MPI_COMM_WORLD, MPI_STATUS_IGNORE);

    sp_connect(&local, &remote);
    for (i = 0; i < SP_RSLOTS; i++) sp_post_recv(i);
    sp.credits = SP_RSLOTS - SP_RESERVE;
    MPI_Barrier(MPI_COMM_WORLD);

    if (sp.proto == SP_P_ADAPT && sp_env_size("SP_CALIB", 1)) sp_calibrate();

    if (sp.rank == 0) {
        sp_fmt_choice(1, th, sizeof(th));
        sp_fmt_choice(0, tm, sizeof(tm));
        sp_fmt_size(sp.thresh, ts, sizeof(ts));
        printf("# smartp2p: proto=%s rndv=%s static_thresh=%s cache=%d reuse_rule=%d late_rule=%d burst_rule=%d cached=%s fresh=%s "
               "device=%s mtu=%d rd_atom=%d\n",
               sp_proto_names[sp.proto], sp_proto_names[sp.rndv], ts, sp.cache_on, sp.reuse_on, sp.late_on, sp.burst_on, th, tm,
               sp.devname, 128 << sp.pattr.active_mtu, sp.rd_atom);
        fflush(stdout);
    }
    return 0;
}

__attribute__((unused)) static void sp_finalize(void) {
    while (sp.s_out || sp.c_out || sp.rdma_out) sp_progress();
    MPI_Barrier(MPI_COMM_WORLD);
    sp_cache_clear();
    if (sp.qp) ibv_destroy_qp(sp.qp);
    if (sp.scq) ibv_destroy_cq(sp.scq);
    if (sp.rcq) ibv_destroy_cq(sp.rcq);
    if (sp.smr) ibv_dereg_mr(sp.smr);
    if (sp.rmr) ibv_dereg_mr(sp.rmr);
    if (sp.cmr) ibv_dereg_mr(sp.cmr);
    if (sp.pd) ibv_dealloc_pd(sp.pd);
    if (sp.ctx) ibv_close_device(sp.ctx);
    free(sp.sbuf);
    free(sp.rbuf);
    free(sp.cbuf);
    free(sp.trace);
    memset(&sp, 0, sizeof(sp));
}

#endif
