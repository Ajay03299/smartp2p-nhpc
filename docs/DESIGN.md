# Design of smartp2p

This file explains how `smartp2p.h` works and why it was built that way. Read it next to the code: every section names the functions involved.

## 1. Big picture

```
 rank 0                                             rank 1
 application                                        application
   | sp_send / sp_recv                                | sp_recv / sp_send
 smartp2p.h -----------------------------------------smartp2p.h
   | sp_choose: eager or rendezvous, per message      |
   | ibv_post_send / ibv_post_recv / ibv_poll_cq      |
 InfiniBand card  ===== one RC queue pair =====  InfiniBand card
```

- **Two processes, one reliable connection (RC queue pair).** MPI is used only at startup, to swap queue-pair numbers and LIDs (`sp_init`, `sp_connect`), and for the barriers inside experiments.
- **The sender decides the protocol.** Every message starts with a header, and the receiver just follows what arrives. So the receiver never has to guess, and the two ranks can never disagree.
- **No background thread.** All progress happens inside library calls (`sp_progress` polls both completion queues). This matters for the overlap experiment.

## 2. Message header (32 bytes, `struct sp_hdr`)

| field | meaning |
|---|---|
| `type` | EAGER, RTS_W (RDMA-Write rendezvous request), RTS_R (RDMA-Read rendezvous request), CTS, FIN, CREDIT |
| `behind` | 0–100: how often the sender of this header found messages already waiting when it called receive (used by the "receiver is behind" rule) |
| `credits` | receive slots the sender of this header has freed since its last report |
| `seq` | message number (per direction); the receiver checks that messages arrive in order |
| `rkey`, `addr` | remote key and address of a registered buffer (RTS_R, CTS) |
| `len` | total message length |

## 3. Pre-registered buffers and flow control

Created once in `sp_init` and registered once:

- **16 send slots** of 128 KB + header, used by eager.
- **32 receive slots** of 128 KB + header, always posted.
- **16 control slots**, used for header-only messages (RTS, CTS, FIN, CREDIT).

**Credits.** A sender may only fill a receive slot it knows is free. It starts with 32 − 8 = 24 data credits; 8 slots are kept free for control messages. The receiver returns credits after copying data out, piggybacked on any header it sends. If 12 are owed and nothing is going back, it sends a CREDIT message. An RTS also uses one data credit, because the receiver holds its slot until `sp_recv`. RNR retry is set to infinite as a safety net, but flow control means it isn't needed.

## 4. The three protocols

### Eager (`sp_eager_send`, `sp_eager_recv`)

```
sender: copy chunk (<=128 KB) into a send slot -> SEND(header + chunk)   ... repeat per chunk
receiver: on sp_recv, copy each chunk from its receive slot into the user buffer, repost the slot
```

- **Pros:** no handshake, and the sender returns as soon as the data is copied out.
- **Cons:** two copies (one on each side), and a large message takes many slots.
- **Difference from ICS'03:** the paper's eager channel writes into ring buffers with RDMA, while ours uses SEND/RECV into posted slots, which is simpler to get right. The trade-off (copy vs handshake) is the same.

### RDMA-Write rendezvous (ICS'03 design)

```
sender                         receiver
register buffer (cache)
RTS_W(seq, len) ------------->
                               (at sp_recv) register own buffer (cache)
              <------------- CTS(seq, addr, rkey)
RDMA_WRITE_WITH_IMM(imm=seq) ->  data lands directly in the user buffer
                               completion with imm = seq -> done
```

- **Pros:** zero copy.
- **Cons:** one round trip before data moves, and the write can only start when the sender sees the CTS. The sender has to come back into the library for that (`sp_wait` or `sp_poll`). This is exactly why its overlap is close to 0%.

### RDMA-Read rendezvous (PPoPP'06 design)

```
sender                         receiver
register buffer (cache)
RTS_R(seq, len, addr, rkey) ->
                               (at sp_recv) register own buffer, RDMA_READ from sender
              <------------- FIN(seq)
done
```

- **Pros:** zero copy, one fewer control message, and the receiver pulls the data by itself. So the sender can compute while the transfer runs (95–99.9% overlap on our cluster).
- **Cons:** the receiver's card has to support enough outstanding reads (`rd_atom`, which is 16 here).

The flavour used by `static`, `adaptive` and `learn` is set by `SP_RNDV=write|read`.

## 5. Registration cache (`sp_mr_get`, `sp_mr_put`, `sp_cache_invalidate`)

Registering memory pins its pages and loads the card's translation table. We measured about **11.7 µs + 25.4 µs per MB** of extra time when it happens on the critical path, so keeping registrations matters.

- **Size:** 64 entries; each holds a page-rounded address range and its `ibv_mr`.
- **Hit:** the requested range lies inside a cached range.
- **Eviction:** least recently used, among entries not currently in use. Entries have a reference count while a transfer uses them. The total pinned memory is capped at 1 GB (`SP_CACHE_MB`).
- **Invalidation:** `sp_cache_invalidate(p, len)` drops every entry overlapping the range. Doing this while a transfer still uses the entry is a fatal error. `sp_free` calls it automatically.
- **Why invalidation is required (the stale-cache bug, `sp_stale.c`):** the cache identifies buffers by virtual address. If memory is unmapped and new memory is mapped at the same address, the old registration still points at the old physical pages. The card then sends the **old** data with no error anywhere. We reproduced this on the cluster: STALE without invalidation, CORRECT with it. Real MPI libraries hook `free`/`munmap` for this reason; we document the rule instead (see the limitations in the README).

The **seen list** (`sp_seen_before`, 64 entries) remembers buffers that were sent before but not registered, for the "register on second use" rule.

## 6. The adaptive switch (`sp_choose`, `sp_calibrate`)

Order of decisions for each message:

1. **Length 0, or at most 8 KB:** eager. Rendezvous never wins this small, because the handshake alone costs more than the copy.
2. **Look up the decision table.**
   - At startup, both ranks run short ping-pongs at 9 sizes (16 KB … 4 MB) for: eager; rendezvous with a registered buffer; rendezvous with a fresh buffer, where the registration is dropped before every round.
   - Each measurement is the best of 12 rounds (6 for ≥ 1 MB) after 2 warm-ups.
   - Rank 0 decides and broadcasts: rendezvous is marked as winning only if it beats eager by **at least 2%** (noise margin).
   - A message uses the nearest size on a log scale.
   - **Why a table and not one threshold:** on our cluster the result was `registered: RRRRRRRRR`, `fresh: EEERRREEE`. With a fresh buffer, rendezvous wins only in a middle window (registering costs more per MB than the copy it saves at large sizes), and one number can't express that.
3. **Rule: register on second use.** A buffer that isn't registered, where the table says "eager for fresh but rendezvous for registered", goes rendezvous if it was **seen before**. Paying the registration once makes every later send a cache hit. Without this rule, repeated 64 KB messages stay eager forever: 1.30× instead of 1.01× on W4.
4. **Rule: receiver is behind.**
   - Every receiver tracks how often a message was already waiting when it called `sp_recv` after being away more than 5 µs. That "away" condition stops our own send's completion from counting as lateness.
   - The tracking is a moving average with weight 1/8, sent back in every header.
   - If the peer reports more than 50%, a rendezvous would make the sender wait for the busy receiver, so we park the message eagerly in its slots instead.
   - Effect: without the rule, W8 (busy receiver) is 1.15×; with it, 1.02×.
5. **Rule: burst.** If we have already sent at least once since our last receive, and the message is ≤ 1 MB, use eager. Startup calibration measured ping-pong latency, but in a stream eager's pipelining wins, because every rendezvous stops for its own handshake. Effect: without the rule, W5 (stream of 128 KB messages) is 1.18×.

Each rule's effect was checked by turning it off (`SP_REUSE=0`, `SP_LATE=0`, `SP_BURST=0`). See `docs/EXPERIMENTS.md`.

## 7. The learning switch (`sp_learn_choose`, `sp_learn_update`)

The goal is the same decision, with **no calibration and no rules**, learned while the program runs.

**Situations.** Each message falls into one of 18 situations: 9 size buckets (same sizes as the table) × buffer new or reused (registered, or on the seen list). Messages ≤ 8 KB stay eager. Each situation keeps two scores: eager and rendezvous.

**Score.** The **time the program is stuck inside the library from this send until its next send, divided by the message length** (ns per byte).
- For a ping-pong this includes waiting for the reply, so a protocol that makes the *other* side slow is charged for it.
- Recorded by `sp_decision_open/charge/close`: every library call adds its time to the open decision, and the next send closes it.
- Using time per byte lets different sizes inside one bucket share a score.

**Policy (a two-armed bandit):**
1. **Try both.** The first 4 visits alternate eager, rendezvous, eager, rendezvous. Each score starts as the **better** of its two tries, so a one-time cost (registering a reused buffer the first time) isn't held against rendezvous forever.
2. **Use the better one.** Pick the lower score, and fold each new measurement in as a moving average: `score += 0.3 × (x − score)`. A single measurement counts as at most 3× the current score, so one spike can't ruin it.
3. **Re-check.** On visits 8, 16, 32, 64 and then every 64th, use the other protocol once, in case conditions changed. If that re-check is faster than the current choice, it **takes over immediately** (its score becomes that measurement).

**Why these choices:**
- Re-checking at doubling gaps means fewer than 2% of messages are spent re-checking in steady state.
- The take-over rule is needed to notice that the protocol *not* in use got better (scenario E in the unit test), because a moving average that is never updated can't change.
- The constants (2 tries, 0.3, 3×) were chosen with the unit test, and alpha values 0.1, 0.2 and 0.3 were compared there. 0.3 noticed changes fastest while still passing the noisy scenario.

**Unit test (`test/learn_sim.c`).** It drives the real functions with made-up costs whose answer is known: a clear winner; a 10% close call; a close call with ±25% noise and 10× spikes; the winner getting 3× worse halfway; and the loser getting 3× better halfway. It checks the share of right choices, the extra cost compared with always choosing right ("regret"), and how fast a change is noticed (2 and 12 messages on the cluster run).

**Known weaknesses, found with the decision trace (fig 9):**
- **W6, slow receiver.** Each rendezvous try costs 250–920 µs of waiting, against about 8 µs for eager, and the re-checks keep paying that. Fix (future work): re-check less often when the other protocol was much slower.
- **Both ranks learn on their own.** Their scores are separate, so their re-checks don't line up. Fix (future work): share scores through the header.

## 8. Decision trace and statistics

- `sp_trace_start(n)` records every decision: size, buffer reused, burst, receiver behind, protocol, **reason** (`small`, `table-registered`, `table-new`, `second-use`, `receiver-behind`, `burst`, `explore`, `learned`) and its measured cost. `sp_trace_dump(tag)` prints one line per decision. Figure 9 is drawn from this.
- `sp_print_stats` prints counters: messages per protocol, cache hits, misses and evictions, how often each rule fired, re-checks, and the average registration and deregistration time.

## 9. Configuration (environment variables)

| variable | default | meaning |
|---|---|---|
| `SP_PROTO` | adaptive | eager, write, read, static, adaptive, learn |
| `SP_RNDV` | write | rendezvous flavour for static/adaptive/learn: write or read |
| `SP_THRESH` | 16384 | switch point of the static policy |
| `SP_CACHE`, `SP_CACHE_MB` | 1, 1024 | registration cache on/off, pinned-memory cap |
| `SP_REUSE`, `SP_LATE`, `SP_BURST` | 1, 1, 1 | the three adaptive rules (for ablations) |
| `SP_BURST_MAX` | 1048576 | largest message the burst rule applies to |
| `SP_CALIB` | 1 | measure the decision table at startup |
| `SP_T_HIT`, `SP_T_MISS` | 262144, never | fixed switch points instead of the table |
| `SP_VERBOSE` | 0 | print the calibration table |
| `SP_DEV`, `SP_PORT`, `SP_GID` | auto, 1, 0 | device selection |

## 10. Limitations (deliberate, to keep the code explainable)

- Exactly 2 ranks, one queue pair, in-order delivery; tags and sources are ignored.
- One non-blocking send outstanding at a time; no progress thread.
- The cache trusts addresses: memory used for transfers must be released with `sp_free` or `sp_cache_invalidate` first. No `fork()` after `sp_init`, because registered pages and copy-on-write don't mix.
- Messages up to 4 GB (32-bit lengths in an RDMA scatter-gather entry); tested up to 4 MB.
