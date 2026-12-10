/*
 * mockverbs.c - a software stand-in for libibverbs, for testing only.
 *
 * Emulates RC queue pairs between two processes on one machine:
 *   - posted receives and receive completions live in a shared-memory file
 *   - SEND / RDMA WRITE (+imm) / RDMA READ move bytes with process_vm_writev/readv
 *   - every lkey/rkey, access flag and bounds is checked; any violation aborts loudly
 *   - send queue is processed asynchronously (inside poll/post calls), in order,
 *     and a SEND with no posted receive waits (like rnr_retry = infinite)
 *   - registration has an artificial cost so cache effects show up
 * Link test programs with this file instead of -libverbs.
 */
#define _GNU_SOURCE
#include <infiniband/verbs.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#undef ibv_reg_mr
#undef ibv_query_port

#define RQ_N 256
#define CQ_N 1024
#define MR_N 4096
#define SQ_N 512

struct m_rwqe { uint64_t wr_id, addr; uint32_t len, lkey; };
struct m_cqe { uint64_t wr_id; uint32_t status, opcode, byte_len, imm, flags, pad; };
struct m_mre { uint64_t addr, len; uint32_t key, access; int32_t valid, pad; };

struct m_ep {
    uint64_t rq_head, rq_tail;          /* owner posts at tail, peer consumes head */
    struct m_rwqe rq[RQ_N];
    uint64_t cq_head, cq_tail;          /* peer produces at tail, owner consumes head */
    struct m_cqe cq[CQ_N];
};
struct m_conn { struct m_ep ep[2]; };
struct m_mrtab { struct m_mre e[MR_N]; };

struct m_swqe {
    int opcode, signaled, nsge;
    uint64_t wr_id, raddr;
    uint32_t rkey, imm;
    struct ibv_sge sge[4];
};

struct m_cq {
    struct ibv_cq cq;
    struct m_cqe ring[CQ_N];
    uint64_t head, tail;
};

struct m_qp {
    struct ibv_qp qp;
    int side, connected;
    pid_t peer;
    struct m_conn *conn;
    struct m_mrtab *peer_mrs;
    struct m_swqe sq[SQ_N];
    uint64_t sq_head, sq_tail;
    struct m_rwqe pending[RQ_N];        /* receives posted before connect */
    int npending;
    char name[128];
};

static struct ibv_device m_dev;
static struct ibv_device *m_list[2];
static struct m_mrtab *m_mrs;           /* this process's MR table, shared read-only with peer */
static uint32_t m_next_key = 1;
static int m_nqp;
static struct m_qp *m_qps[8];

static void m_fail(const char *what) {
    fprintf(stderr, "[mockverbs pid %d] FATAL: %s\n", (int)getpid(), what);
    fflush(stderr);
    abort();
}

static void *m_map(const char *name, size_t size) {
    int fd = open(name, O_RDWR | O_CREAT, 0600);
    void *p;
    if (fd < 0) m_fail("shm open");
    if (ftruncate(fd, (off_t)size)) m_fail("ftruncate");
    p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) m_fail("mmap");
    return p;
}

static void m_spin_ns(uint64_t ns) {
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    do clock_gettime(CLOCK_MONOTONIC, &b);
    while ((uint64_t)(b.tv_sec - a.tv_sec) * 1000000000ULL + (uint64_t)(b.tv_nsec - a.tv_nsec) < ns);
}

static void m_init_mrs(void) {
    char name[64];
    if (m_mrs) return;
    snprintf(name, sizeof(name), "/dev/shm/mockverbs_mr_%d", (int)getpid());
    m_mrs = (struct m_mrtab *)m_map(name, sizeof(struct m_mrtab));
    memset(m_mrs, 0, sizeof(*m_mrs));
}

/* ---- device / context ---- */

struct ibv_device **ibv_get_device_list(int *num) {
    snprintf(m_dev.name, sizeof(m_dev.name), "mock0");
    m_list[0] = &m_dev;
    m_list[1] = NULL;
    if (num) *num = 1;
    return m_list;
}
void ibv_free_device_list(struct ibv_device **list) { (void)list; }
const char *ibv_get_device_name(struct ibv_device *d) { return d->name; }

static int m_post_send(struct ibv_qp *qp, struct ibv_send_wr *wr, struct ibv_send_wr **bad);
static int m_post_recv(struct ibv_qp *qp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad);
static int m_poll_cq(struct ibv_cq *cq, int n, struct ibv_wc *wc);

struct ibv_context *ibv_open_device(struct ibv_device *d) {
    struct ibv_context *c = calloc(1, sizeof(*c));
    c->device = d;
    c->ops.post_send = m_post_send;
    c->ops.post_recv = m_post_recv;
    c->ops.poll_cq = m_poll_cq;
    m_init_mrs();
    return c;
}
int ibv_close_device(struct ibv_context *c) { free(c); return 0; }

int ibv_query_device(struct ibv_context *c, struct ibv_device_attr *a) {
    (void)c;
    memset(a, 0, sizeof(*a));
    a->max_qp_rd_atom = 16;
    a->max_qp_init_rd_atom = 16;
    a->max_qp_wr = 16384;
    a->max_cqe = 65536;
    a->max_mr_size = ~0ULL;
    return 0;
}

int ibv_query_port(struct ibv_context *c, uint8_t port, struct _compat_ibv_port_attr *pa) {
    struct ibv_port_attr *p = (struct ibv_port_attr *)pa;
    (void)c;
    if (port != 1) return EINVAL;
    p->state = IBV_PORT_ACTIVE;
    p->lid = (uint16_t)(getpid() & 0xffff);
    p->active_mtu = IBV_MTU_4096;
    p->max_mtu = IBV_MTU_4096;
    p->link_layer = IBV_LINK_LAYER_INFINIBAND;
    return 0;
}

int ibv_query_gid(struct ibv_context *c, uint8_t port, int idx, union ibv_gid *g) {
    (void)c; (void)port; (void)idx;
    memset(g, 0, sizeof(*g));
    return 0;
}

const char *ibv_wc_status_str(enum ibv_wc_status s) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "mock-status-%d", (int)s);
    return s == IBV_WC_SUCCESS ? "success" : buf;
}

struct ibv_pd *ibv_alloc_pd(struct ibv_context *c) {
    struct ibv_pd *pd = calloc(1, sizeof(*pd));
    pd->context = c;
    return pd;
}
int ibv_dealloc_pd(struct ibv_pd *pd) { free(pd); return 0; }

/* ---- memory registration ---- */

static int m_regcost(void) {
    const char *v = getenv("MOCK_REGCOST");
    return v ? atoi(v) : 1;
}

struct ibv_mr *ibv_reg_mr_iova2(struct ibv_pd *pd, void *addr, size_t len, uint64_t iova, unsigned int access) {
    struct ibv_mr *mr;
    uint32_t key;
    int tries = 0;
    (void)iova;
    if (!addr || len == 0) m_fail("reg_mr with null address or zero length");
    if ((access & IBV_ACCESS_REMOTE_WRITE) && !(access & IBV_ACCESS_LOCAL_WRITE))
        m_fail("REMOTE_WRITE requires LOCAL_WRITE");
    do {
        key = m_next_key++;
        if (++tries > MR_N) m_fail("MR table full (leaking registrations?)");
    } while (m_mrs->e[key % MR_N].valid);
    m_mrs->e[key % MR_N].addr = (uint64_t)(uintptr_t)addr;
    m_mrs->e[key % MR_N].len = len;
    m_mrs->e[key % MR_N].key = key;
    m_mrs->e[key % MR_N].access = access;
    __atomic_store_n(&m_mrs->e[key % MR_N].valid, 1, __ATOMIC_RELEASE);

    mr = calloc(1, sizeof(*mr));
    mr->context = pd->context;
    mr->pd = pd;
    mr->addr = addr;
    mr->length = len;
    mr->lkey = key;
    mr->rkey = key;
    if (m_regcost()) m_spin_ns(4000 + (uint64_t)(len / 4096) * 60);    /* ~4us + 15us/MB */
    return mr;
}

struct ibv_mr *ibv_reg_mr(struct ibv_pd *pd, void *addr, size_t len, int access) {
    return ibv_reg_mr_iova2(pd, addr, len, (uint64_t)(uintptr_t)addr, (unsigned int)access);
}

int ibv_dereg_mr(struct ibv_mr *mr) {
    struct m_mre *e = &m_mrs->e[mr->lkey % MR_N];
    if (!e->valid || e->key != mr->lkey) m_fail("dereg of unknown MR");
    __atomic_store_n(&e->valid, 0, __ATOMIC_RELEASE);
    if (m_regcost()) m_spin_ns(3000 + (uint64_t)(mr->length / 4096) * 40);
    free(mr);
    return 0;
}

static void m_check_local(const struct ibv_sge *s, int need_write) {
    struct m_mre *e;
    if (s->length == 0) return;
    e = &m_mrs->e[s->lkey % MR_N];
    if (!e->valid || e->key != s->lkey) m_fail("bad lkey (MR not registered or already freed)");
    if (s->addr < e->addr || s->addr + s->length > e->addr + e->len) m_fail("local SGE outside its MR");
    if (need_write && !(e->access & IBV_ACCESS_LOCAL_WRITE)) m_fail("local write to MR without LOCAL_WRITE");
}

static void m_check_remote(struct m_qp *q, uint64_t addr, uint64_t len, uint32_t rkey, unsigned int need) {
    struct m_mre e;
    if (len == 0) return;
    e = q->peer_mrs->e[rkey % MR_N];
    if (!__atomic_load_n(&q->peer_mrs->e[rkey % MR_N].valid, __ATOMIC_ACQUIRE) || e.key != rkey)
        m_fail("bad rkey (remote MR not registered or already freed)");
    if (addr < e.addr || addr + len > e.addr + e.len) m_fail("remote access outside the remote MR");
    if (!(e.access & need)) m_fail("remote MR lacks the needed REMOTE_ access flag");
}

/* ---- CQ / QP ---- */

struct ibv_cq *ibv_create_cq(struct ibv_context *c, int cqe, void *ctx, struct ibv_comp_channel *ch, int vec) {
    struct m_cq *q = calloc(1, sizeof(*q));
    (void)cqe; (void)ctx; (void)ch; (void)vec;
    q->cq.context = c;
    return &q->cq;
}
int ibv_destroy_cq(struct ibv_cq *cq) { free(cq); return 0; }

struct ibv_qp *ibv_create_qp(struct ibv_pd *pd, struct ibv_qp_init_attr *a) {
    struct m_qp *q = calloc(1, sizeof(*q));
    if (a->qp_type != IBV_QPT_RC) m_fail("mock only does RC");
    q->qp.context = pd->context;
    q->qp.pd = pd;
    q->qp.send_cq = a->send_cq;
    q->qp.recv_cq = a->recv_cq;
    q->qp.qp_type = IBV_QPT_RC;
    q->qp.qp_num = ((uint32_t)getpid() << 4) | (uint32_t)m_nqp;
    m_qps[m_nqp++] = q;
    return &q->qp;
}

int ibv_destroy_qp(struct ibv_qp *qp) {
    struct m_qp *q = (struct m_qp *)qp;
    if (q->name[0]) unlink(q->name);
    return 0;
}

static void m_push_rq(struct m_qp *q, const struct m_rwqe *w) {
    struct m_ep *me = &q->conn->ep[q->side];
    uint64_t t = me->rq_tail;
    if (t - __atomic_load_n(&me->rq_head, __ATOMIC_ACQUIRE) >= RQ_N) m_fail("receive queue overflow");
    me->rq[t % RQ_N] = *w;
    __atomic_store_n(&me->rq_tail, t + 1, __ATOMIC_RELEASE);
}

int ibv_modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *a, int mask) {
    struct m_qp *q = (struct m_qp *)qp;
    char name[64];
    uint32_t lo, hi;
    int i;
    if (!(mask & IBV_QP_STATE)) return 0;
    if (a->qp_state != IBV_QPS_RTR) return 0;
    lo = qp->qp_num < a->dest_qp_num ? qp->qp_num : a->dest_qp_num;
    hi = qp->qp_num < a->dest_qp_num ? a->dest_qp_num : qp->qp_num;
    q->side = qp->qp_num < a->dest_qp_num ? 0 : 1;
    q->peer = (pid_t)(a->dest_qp_num >> 4);
    snprintf(q->name, sizeof(q->name), "/dev/shm/mockverbs_conn_%u_%u", lo, hi);
    q->conn = (struct m_conn *)m_map(q->name, sizeof(struct m_conn));
    snprintf(name, sizeof(name), "/dev/shm/mockverbs_mr_%d", (int)q->peer);
    q->peer_mrs = (struct m_mrtab *)m_map(name, sizeof(struct m_mrtab));
    q->connected = 1;
    for (i = 0; i < q->npending; i++) m_push_rq(q, &q->pending[i]);
    q->npending = 0;
    return 0;
}

static void m_cq_push(struct m_cq *c, const struct m_cqe *e) {
    if (c->tail - c->head >= CQ_N) m_fail("CQ overflow");
    c->ring[c->tail % CQ_N] = *e;
    c->tail++;
}

static void m_remote_cq_push(struct m_qp *q, const struct m_cqe *e) {
    struct m_ep *peer = &q->conn->ep[1 - q->side];
    uint64_t t = peer->cq_tail;
    if (t - __atomic_load_n(&peer->cq_head, __ATOMIC_ACQUIRE) >= CQ_N) m_fail("remote CQ overflow");
    peer->cq[t % CQ_N] = *e;
    __atomic_store_n(&peer->cq_tail, t + 1, __ATOMIC_RELEASE);
}

static void m_xfer(pid_t pid, int to_remote, uint64_t raddr, void *local, size_t len) {
    struct iovec l = { local, len }, r = { (void *)(uintptr_t)raddr, len };
    ssize_t n;
    if (len == 0) return;
    n = to_remote ? process_vm_writev(pid, &l, 1, &r, 1, 0) : process_vm_readv(pid, &l, 1, &r, 1, 0);
    if (n != (ssize_t)len) { perror("process_vm"); m_fail("cross-process copy failed"); }
}

/* execute queued send WRs in order, as far as the remote side allows */
static void m_progress_qp(struct m_qp *q) {
    static char tmp[8 << 20];
    while (q->connected && q->sq_head < q->sq_tail) {
        struct m_swqe *w = &q->sq[q->sq_head % SQ_N];
        struct m_ep *peer = &q->conn->ep[1 - q->side];
        struct m_cqe ce;
        size_t total = 0;
        int i, needs_rq = (w->opcode == IBV_WR_SEND || w->opcode == IBV_WR_RDMA_WRITE_WITH_IMM);
        struct m_rwqe rw = {0, 0, 0, 0};

        for (i = 0; i < w->nsge; i++) {
            m_check_local(&w->sge[i], w->opcode == IBV_WR_RDMA_READ);
            total += w->sge[i].length;
        }
        if (total > sizeof(tmp)) m_fail("message bigger than mock staging buffer");

        if (needs_rq) {
            uint64_t h = __atomic_load_n(&peer->rq_head, __ATOMIC_ACQUIRE);
            if (h == __atomic_load_n(&peer->rq_tail, __ATOMIC_ACQUIRE)) return;   /* RNR: try later */
            rw = peer->rq[h % RQ_N];
        }

        memset(&ce, 0, sizeof(ce));
        if (w->opcode == IBV_WR_SEND) {
            size_t off = 0;
            if (total > rw.len) m_fail("SEND larger than the posted receive buffer");
            for (i = 0; i < w->nsge; i++) {
                memcpy(tmp + off, (void *)(uintptr_t)w->sge[i].addr, w->sge[i].length);
                off += w->sge[i].length;
            }
            m_xfer(q->peer, 1, rw.addr, tmp, total);
            ce.opcode = IBV_WC_RECV;
            ce.byte_len = (uint32_t)total;
        } else if (w->opcode == IBV_WR_RDMA_WRITE || w->opcode == IBV_WR_RDMA_WRITE_WITH_IMM) {
            uint64_t ra = w->raddr;
            m_check_remote(q, w->raddr, total, w->rkey, IBV_ACCESS_REMOTE_WRITE);
            for (i = 0; i < w->nsge; i++) {
                m_xfer(q->peer, 1, ra, (void *)(uintptr_t)w->sge[i].addr, w->sge[i].length);
                ra += w->sge[i].length;
            }
            ce.opcode = IBV_WC_RECV_RDMA_WITH_IMM;
            ce.byte_len = (uint32_t)total;
            ce.imm = w->imm;
            ce.flags = IBV_WC_WITH_IMM;
        } else if (w->opcode == IBV_WR_RDMA_READ) {
            uint64_t ra = w->raddr;
            m_check_remote(q, w->raddr, total, w->rkey, IBV_ACCESS_REMOTE_READ);
            for (i = 0; i < w->nsge; i++) {
                m_xfer(q->peer, 0, ra, (void *)(uintptr_t)w->sge[i].addr, w->sge[i].length);
                ra += w->sge[i].length;
            }
        } else {
            m_fail("unsupported opcode");
        }

        if (needs_rq) {
            ce.wr_id = rw.wr_id;
            __atomic_store_n(&peer->rq_head, __atomic_load_n(&peer->rq_head, __ATOMIC_ACQUIRE) + 1, __ATOMIC_RELEASE);
            m_remote_cq_push(q, &ce);
        }
        if (w->signaled) {
            struct m_cqe se;
            memset(&se, 0, sizeof(se));
            se.wr_id = w->wr_id;
            se.opcode = w->opcode == IBV_WR_SEND ? IBV_WC_SEND
                      : w->opcode == IBV_WR_RDMA_READ ? IBV_WC_RDMA_READ : IBV_WC_RDMA_WRITE;
            se.byte_len = (uint32_t)total;
            m_cq_push((struct m_cq *)q->qp.send_cq, &se);
        }
        q->sq_head++;
    }
}

static void m_progress_all(void) {
    int i;
    for (i = 0; i < m_nqp; i++) m_progress_qp(m_qps[i]);
}

static int m_post_send(struct ibv_qp *qp, struct ibv_send_wr *wr, struct ibv_send_wr **bad) {
    struct m_qp *q = (struct m_qp *)qp;
    for (; wr; wr = wr->next) {
        struct m_swqe *w;
        int i;
        if (!q->connected) { *bad = wr; m_fail("post_send before connect"); }
        if (q->sq_tail - q->sq_head >= SQ_N) { *bad = wr; m_fail("send queue overflow"); }
        if (wr->num_sge > 4) m_fail("too many SGEs");
        if (wr->send_flags & IBV_SEND_INLINE) m_fail("inline not supported by mock");
        w = &q->sq[q->sq_tail % SQ_N];
        memset(w, 0, sizeof(*w));
        w->opcode = wr->opcode;
        w->signaled = !!(wr->send_flags & IBV_SEND_SIGNALED);
        w->wr_id = wr->wr_id;
        w->nsge = wr->num_sge;
        for (i = 0; i < wr->num_sge; i++) w->sge[i] = wr->sg_list[i];
        w->raddr = wr->wr.rdma.remote_addr;
        w->rkey = wr->wr.rdma.rkey;
        w->imm = wr->imm_data;
        q->sq_tail++;
    }
    m_progress_all();
    return 0;
}

static int m_post_recv(struct ibv_qp *qp, struct ibv_recv_wr *wr, struct ibv_recv_wr **bad) {
    struct m_qp *q = (struct m_qp *)qp;
    for (; wr; wr = wr->next) {
        struct m_rwqe w;
        if (wr->num_sge != 1) { *bad = wr; m_fail("mock needs exactly one recv SGE"); }
        m_check_local(&wr->sg_list[0], 1);
        w.wr_id = wr->wr_id;
        w.addr = wr->sg_list[0].addr;
        w.len = wr->sg_list[0].length;
        w.lkey = wr->sg_list[0].lkey;
        if (q->connected) m_push_rq(q, &w);
        else q->pending[q->npending++] = w;
    }
    return 0;
}

static int m_poll_cq(struct ibv_cq *cq, int n, struct ibv_wc *wc) {
    struct m_cq *c = (struct m_cq *)cq;
    int i, got = 0;

    m_progress_all();
    /* pull remote-produced receive completions for QPs whose recv CQ is this one */
    for (i = 0; i < m_nqp; i++) {
        struct m_qp *q = m_qps[i];
        struct m_ep *me;
        if (!q->connected || q->qp.recv_cq != cq) continue;
        me = &q->conn->ep[q->side];
        while (__atomic_load_n(&me->cq_head, __ATOMIC_ACQUIRE) < __atomic_load_n(&me->cq_tail, __ATOMIC_ACQUIRE)) {
            uint64_t h = me->cq_head;
            m_cq_push(c, &me->cq[h % CQ_N]);
            __atomic_store_n(&me->cq_head, h + 1, __ATOMIC_RELEASE);
        }
    }
    while (got < n && c->head < c->tail) {
        struct m_cqe *e = &c->ring[c->head % CQ_N];
        memset(&wc[got], 0, sizeof(wc[got]));
        wc[got].wr_id = e->wr_id;
        wc[got].status = IBV_WC_SUCCESS;
        wc[got].opcode = (enum ibv_wc_opcode)e->opcode;
        wc[got].byte_len = e->byte_len;
        wc[got].imm_data = e->imm;
        wc[got].wc_flags = e->flags;
        c->head++;
        got++;
    }
    return got;
}
