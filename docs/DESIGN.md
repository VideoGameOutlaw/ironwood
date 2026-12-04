# Ironwood design notes

This document explains how each structure, both reclamation schemes and the checking tools
work, and why each memory order is what it is. The arguments are informal: they follow the
published proofs and the C++ memory model, but nothing here is machine-checked.

## Policies: one source, three kinds of atomic

Every structure and reclamation domain is a template over a policy `P` and declares its shared
words as `typename P::template atomic<T>`:

| Policy | Atomic | Used for |
| --- | --- | --- |
| `native_policy` | `std::atomic<T>` | production and benchmarks |
| `jitter_policy` | `hooked_atomic<T, jitter_hook>` | real-thread stress tests: yields before about one operation in eight, counts operations on freed nodes |
| `sim::sim_policy` | `hooked_atomic<T, sim_hook>` | the schedule explorer: every operation is a scheduling point |

`hooked_atomic` wraps a real `std::atomic<T>` plus a liveness tag. The tag lives inside the
node, so when the quarantine heap poisons a freed node with `0xDD` bytes the tag is destroyed,
and the next operation on any atomic inside that node is reported before it runs.

Memory orders are written as `iw::mo::acquire` and so on (`include/ironwood/order.hpp`).
Defining `IRONWOOD_FORCE_SEQ_CST` maps them all to `seq_cst`; CI builds and tests that variant
and runs the benchmark both ways.

## Memory reclamation

Both schemes share the node heap (`reclaim/heap.hpp`), which puts a 32-byte header in front of
every node. In quarantine mode a freed node is destroyed and poisoned but its memory is kept
until the heap is destroyed, so a use after free reads poison instead of someone else's data.

### Epoch-based reclamation (Fraser 2004)

State: a global epoch `E` and, per thread slot, an announcement word `(epoch << 1) | active`.

- Entering a critical section: load `E` (seq_cst), store the announcement (release), then a
  `seq_cst` fence. Leaving: store 0 with release.
- Retiring a node (after unlinking it): a `seq_cst` fence, then tag the node with `E` read by
  a seq_cst load (this is what crossbeam-epoch does).
- Advancing: load `E` (seq_cst), then a `seq_cst` fence, then if every active announcement
  equals the `E` read, CAS `E` to `E + 1` (seq_cst). A node tagged `r` is freed once
  `E >= r + 2`. The scan covers the slots that have entered a guard of this domain
  (`slot_bound`, a seq_cst high-water mark raised before the first announcement).

Why `r + 2` is safe (informal). Let R unlink the node, fence (F_R) and read `E = r` (load
L_R). Let T be a thread that loaded a pointer to the node while active with announcement
`a`, which it read from `E` before storing it and fencing (F_T). All seq_cst operations and
fences are in one total order S.

- If F_R precedes F_T in S, the unlink (before F_R) is visible to T's load (after F_T), so T
  cannot have loaded the node. Contradiction.
- So F_T precedes F_R. T's seq_cst load of `E` (the value `a`) comes before F_T and L_R
  after F_R, so `r >= a`.
- To free the node, `E` must go from `r + 1` to `r + 2`. The advancer B that does this read
  `r + 1` with a seq_cst load L_B before its fence F_B; `r + 1` was written by a CAS that
  follows L_R in S (L_R read the older `r`), so F_T < L_R < that CAS < L_B < F_B in S. Because
  F_T precedes F_B, B's scan sees T's announcement `a <= r`, which is not `r + 1`: B cannot
  advance while T is active.

The last step is why the advancer must read `E` before its fence. With the fence first (the
order this code used before review), F_B could precede F_T while L_B still reads the `r + 1`
written after the retire, so B could miss T's announcement and advance twice past it. No x86
or arm64 machine is known to produce that outcome (both are multi-copy atomic), but the C++
model allows it, and the fix costs nothing.

The release stores order T's reads of the node before the free: B's acquire load of T's
announcement synchronizes with it, and B's seq_cst CAS releases that to the acquire load of
`E` in the freeing thread. The store that starts a critical section must be release too, not
only the one that ends it: B may read T's next announcement instead of the 0, and since C++20
a later store by the same thread is no longer part of the earlier store's release sequence.

Cost: one fence per operation, nothing per node. Weakness: a thread stalled inside a critical
section stops all reclamation (memory grows without bound).

### Hazard pointers (Michael 2004)

Each thread slot owns three hazard slots. `protect(i, src)`:

1. load `src` (relaxed: only a candidate),
2. store the pointer into slot `i` (release) followed by a `seq_cst` fence,
3. re-load `src` with acquire; if it changed, repeat with the new value.

A retiring thread keeps a private list; once `scan_every` nodes have been retired since its
last scan it issues a `seq_cst` fence, loads every hazard slot of the slots that used the domain
with acquire and frees the retired nodes that no slot holds. Counting from the last scan, not
from zero, keeps the cost amortised when many nodes stay protected (with the old threshold,
once a scan kept `scan_every` nodes every retire scanned again).

The fence pair is the store-load barrier the algorithm requires: if the re-read in step 3 still
sees the node, the node was linked after our hazard became visible to any scanner that fences
after unlinking, so that scanner will see the hazard. Clearing a slot is a release store, which
pairs with the scanner's acquire load and orders our last reads of the node before its free.
Publishing is a release store for the same reason: it overwrites the slot's previous hazard, and
a scanner that reads the new value frees the old node, so our reads of the old node must be
ordered before. It also covers hand-offs between slots (the list copies `cur` from slot 1 to
slot 2 and then overwrites slot 1): a scanner that reads the overwrite must also see the copy.

Structures use the slots as Michael describes: the queue protects `head` and `head->next`, the
stack protects `top`, the list rotates three slots over `prev`, `cur` and `next`.

### No reclamation (planted bug only)

`immediate_domain` frees a node at retirement and hands its memory out again on the next
allocation (FIFO). It exists to reproduce ABA in the Treiber stack.

## Structures

### Michael-Scott queue (Michael and Scott 1996)

Dummy-headed singly linked list. Enqueue CASes the last node's `next` from null to the new node
(release: publishes the value) and then swings `tail` (release). Any enqueuer that finds `tail`
lagging (its `next` is non-null) swings it first: this helping is what makes the queue
lock-free. Dequeue reads `head`, `tail` and `head->next`; if `head == tail` but `next` is
non-null it swings `tail` before moving `head`, so `head` never overtakes `tail` (otherwise
`tail` could point at a retired node). The value is read before the CAS on `head`.

Orders: loads of `head`, `tail` and `next` that lead to a dereference are acquire; every CAS
that installs a pointer other threads will follow is release; failure orders are relaxed
because the loop starts over from fresh protected loads.

### Treiber stack (Treiber 1986)

Push: write `next` (relaxed, the node is private), CAS `top` (release). Pop: protect `top`,
read `top->next` (relaxed: it was written before publication and `protect` acquired the node),
CAS `top` to `next` (acquire on success). ABA protection comes from reclamation: under EBR or
hazard pointers a node that a popper still holds cannot be freed, so its address cannot come
back. There are no tagged pointers or double-width CAS.

### Harris-Michael ordered list (Harris 2001, Michael 2002)

Remove first sets the low bit of the victim's `next` (acq_rel CAS: the linearization point),
then CASes the predecessor past it (release). A marked `next` can no longer be the target of an
insert CAS, which is what prevents the lost-insert race. Traversal is Michael's version: after
protecting `cur->next` it re-reads `*prev` (acquire) and restarts if `prev` no longer links to
`cur` unmarked; marked nodes met on the way are unlinked and retired by the traversing thread.
This validation is what makes the list safe with hazard pointers.

Nodes are ordered by a pair `(okey, key)`, so the same code serves the integer set (`okey` is
the key with its sign bit flipped) and the hash map.

### Split-ordered hash map (Shalev and Shavit 2006)

Chosen over a resizable open-addressing map because it reuses the list (and its proofs) and
because growing it never moves an entry. One list holds all entries sorted by the bit-reversed
63-bit hash (`reverse(h) | 1`); bucket `b` points at a dummy node with key `reverse(b)`. With
`2^i` buckets, bucket `b`'s entries are the run after its dummy. Doubling the bucket count is a
single CAS on the count; a new bucket is initialised lazily by inserting its dummy into its
parent's run (the parent is `b` with its top bit cleared, initialised recursively; the
recursion is at most one level per set bit of `b`, so at most 20 deep). Bucket
pointers live in segments of 1024 allocated on first use by CAS and never freed, so the map
grows to 2^20 buckets and never shrinks. The initial bucket count is rounded up to a power of
two and clamped to [1, 2^20] (a count of 0 used to index past the segment table). Values are
immutable: `put` inserts only if absent, and `get` copies the value out of a node it holds
protected, so a concurrent erase cannot free it during the copy.

### Vyukov bounded ring (Vyukov, 1024cores.net)

Each cell holds a sequence number. A producer with ticket `pos` may write cell `pos % N` only
when its sequence equals `pos` (acquire load), claims the ticket with a relaxed CAS on the
enqueue counter, writes the value and stores `pos + 1` with release. The consumer with ticket
`pos` waits for `pos + 1` (acquire), claims, reads, and stores `pos + N` (release) for the next
lap. Counters carry no data, so their CASes are relaxed. Capacity is rounded up to a power of
two and limited to 2^32. The 64-bit tickets and sequences may wrap: every comparison is a
difference taken modulo 2^64 and read as signed, which stays correct across the wrap because
the capacity is far below 2^63 (a test starts the tickets just below 2^64).

The explorer shows that this queue is not linearizable when an operation fails: in the
`ring-strict` scenario a thread pushes 2 and then pops, and the pop reports empty because an
earlier, slower producer holds ticket 0 and has not published it, although 2 has been in the
queue since the push returned. This is a known property of the design (it is not lock-free
either: a stalled producer blocks the consumer of its ticket). The symmetric case exists for
`try_push`, which can report full while a consumer holds a claimed cell. Successful operations
are linearizable, at the CAS that claims their ticket. The `ring` scenario therefore
checks against a bounded queue whose failed `try_push`/`try_pop` are allowed, and adds a
quiescent check: after the threads finish, the queue must drain, accept exactly `capacity`
pushes, refuse one more, and return them in order.

## Checking

### Linearizability (Herlihy and Wing 1990; Wing and Gong 1993; Lowe 2017)

`check::check` takes operations with invocation and response times and searches for a legal
sequential order that respects real time. An operation marked pending (invoked, never
returned) gets its return after every real event and the result the specification gives; the
search succeeds when it reaches the return of a pending operation, since every completed
operation returned earlier and is then linearized, and pending operations not yet placed never
took effect. It walks the time-ordered list of call and
return events; at a call it applies the operation to the specification and, if legal, lifts the
call and its return out of the list and continues; at a return whose operation is not yet
linearized it backtracks. Lowe's memoisation caches every (set of linearized operations,
specification state) pair already explored, which keeps the short histories here (up to a few
dozen operations) instant. Specifications: FIFO queue, bounded queue (optionally with spurious
failures), LIFO stack, set, and map with insert-if-absent.

When a history fails, `shrink` produces the witness shown by the explorer and the page: it
first drops whole groups of operations about one key or value while the history stays
non-linearizable, then single operations, never dropping a write that a remaining operation
observes (that would invent a violation), repeated until a full pass removes nothing. The
result is minimal in the sense that no further allowed removal keeps it failing (a single pass,
the first version, left removable operations in about two thousand of the random histories the
test shrinks); it is not guaranteed to be the globally smallest witness. The tests compare
`check` with a brute-force search over all orders on random small histories, pending
operations included.

Real-thread histories (tests/stress_tests.cpp) take their stamps from one shared atomic counter
incremented before and after each operation, so an operation that returned before another
started gets a smaller response stamp than the other's invocation stamp.

### The deterministic schedule explorer

Each simulated thread is a real `std::thread`, but only one runs at a time. A `sim_policy`
atomic operation parks its thread and returns control to the scheduler, which asks a strategy
which parked thread performs its next operation. Code between two atomic operations runs
alone. An execution is therefore fully determined by its sequence of picks, which is what makes
enumeration, replay and trace recording exact. Threads first run, in order, up to their first
atomic operation (thread-local work cannot interact).

Strategies:

- **Depth-first with a preemption bound** (iterative context bounding, Musuvathi and Qadeer
  2007): enumerate every schedule with at most `b` preemptions (switching away from a thread
  that could continue), trying `b = 0, 1, 2` in turn, so a reported failure uses the fewest
  preemptions possible.
- **PCT** (Burckhardt, Kothari, Musuvathi and Nagarakatte 2010): random distinct priorities,
  always run the highest-priority enabled thread, and at `d - 1` random steps demote the
  running thread below everyone. Seeded and deterministic.
- **Random walk** and **replay** of a recorded pick sequence.

After each execution the explorer checks, in order: use after free (an operation on an atomic
whose tag the quarantine destroyed, detected before the operation runs), lack of progress
(more than 400 steps: every operation here finishes in far fewer when it runs alone, so this
means a thread is waiting for another), double free, linearizability of the history, and the
scenario's quiescent check. When a trace is recorded, the quiescent check runs as one more
simulated thread after the others (the Check lane in the viewer), so the operation it rejects is
part of the trace. Domains in the explorer reclaim as eagerly as possible (EBR tries
to advance on every retire, hazard pointers scan on every retire) so a premature free happens
as early as it can.

When a thread fails, the scheduler unwinds every simulated thread by throwing at its next
scheduling point; destructors (guard exits) run inside a quiet scope that suppresses the throw.

### Planted bugs

`-DIRONWOOD_PLANTS` turns five deliberate mistakes into runtime flags (a normal build compiles
them to constant false). `tools/planted.sh` checks each is caught by depth-first search within
two preemptions and by PCT with a fixed seed, and that every clean scenario passes:

| Plant | Scenario | Caught as | Preemptions |
| --- | --- | --- | --- |
| `msq-no-help`: enqueue does not swing a lagging tail | msq-ebr | no progress: an enqueuer spins behind a stalled one | 1 |
| `treiber-aba`: reclamation off, memory reused | treiber-ebr | use after free after an ABA CAS | 1 |
| `list-no-mark`: unlink without marking | set-ebr | linearizability: `insert(4) -> true`, then `contains(4) -> false` | 2 |
| `hp-no-validate`: publish without re-reading | treiber-hp | use after free | 1 |
| `ring-seq-off-by-one`: cell released one lap short | ring | quiescent check: an empty ring refuses a push | 0 |

The hazard-pointer plant is not caught in the queue and list scenarios, and that is a real
property of those algorithms rather than a gap in the search: Michael's queue re-checks `head`
after protecting `head->next`, and Michael's list re-checks `*prev` after protecting each node,
so a missing validation inside `protect` is covered by the structure's own validation. The
Treiber stack has no second check, so the plant is fatal there.

### What the explorer cannot find

It explores sequentially consistent interleavings only. A missing acquire or release, or a
missing fence, changes nothing in the simulator: those bugs need real hardware with a weak
memory model (the macos-15 CI runner is arm64) or ThreadSanitizer. Scenarios are small (2 to 3
threads, 1 to 3 operations each) and the search is exhaustive only within the stated preemption
bound. Schedule counts are deterministic: the reclamation scans cover only the slots that used
the domain, through a bound that is not itself a scheduling point (an earlier version scanned
up to a process-wide high-water mark, so counts changed with the threads a process had run
before).
