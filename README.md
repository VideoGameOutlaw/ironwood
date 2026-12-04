# Ironwood

Ironwood is a C++20 library of lock-free concurrent data structures with its own safe memory reclamation (epochs and hazard pointers), together with the tools that check them: a linearizability checker, a deterministic schedule explorer that finds interleaving bugs on purpose rather than by luck, and a page that replays what it found.

[Open the live demo](https://videogameoutlaw.github.io/ironwood/)

![The trace viewer on the planted Vyukov ring bug: two thread lanes, then a Check lane that drains the ring after the threads finish and whose first push into the now empty ring is refused, with the verdict naming the failed push](docs/viewer.png)

> Built by Claude Opus 5.5, published as an experiment.

## What is in it

- **Memory reclamation, written from scratch.** Epoch-based reclamation (Fraser 2004) and hazard pointers (Michael 2004) behind one guard interface, plus a quarantine mode for tests that poisons freed nodes and keeps their memory so a use after free is detected instead of corrupting something else.
- **Structures.** Michael-Scott queue, Treiber stack (ABA ruled out by reclamation), Harris-Michael ordered list as an integer set, a split-ordered hash map (Shalev and Shavit), and Vyukov's bounded MPMC ring. Every atomic operation names its memory order and carries a comment saying why; one macro turns them all into `seq_cst` for comparison.
- **Linearizability checker.** Wing-Gong search with Lowe's memoisation against sequential specifications of a queue, bounded queue, stack, set and map, plus a shrinker that reduces a failing history to a small witness.
- **Deterministic schedule explorer.** The same structure code runs on an instrumented atomic type whose every operation is a scheduling point. Depth-first search with a preemption bound enumerates all schedules within the bound; PCT samples them with known probability guarantees; any execution can be replayed exactly and recorded as a JSON trace.
- **Planted bugs.** Five realistic mistakes compiled in as runtime flags; `tools/planted.sh` shows each is caught deterministically, with fixed seeds, and that the clean code passes.
- **A trace viewer** in plain JavaScript and Canvas 2D: threads as lanes, atomic operations as events, the structure redrawn after every step, the failure and its minimal counter-example highlighted.

## Quick start

```sh
sh build.sh release            # or: cmake -B build/cmake && cmake --build build/cmake
build/release/ironwood-tests   # 34 tests, about 40 s (most of it is exhaustive exploration)
sh tools/planted.sh            # every planted bug caught, every clean scenario passes
build/release/ironwood-explore list
build/release/ironwood-explore run set-ebr --plant list-no-mark --trace set.json
build/release/ironwood-bench 16 200
```

`build.sh` takes a mode (`release`, `debug`, `asan`, `tsan`, `seqcst`) and a compiler, and works from any directory. The page: `cd web && npm ci && npm run build && npm test` (needs `build/release/ironwood-explore`).

Using a structure:

```cpp
#include "ironwood/ms_queue.hpp"
#include "ironwood/reclaim/hazard.hpp"

iw::hp_domain<> domain;                          // or iw::ebr_domain<>
iw::ms_queue<std::int64_t, iw::hp_domain<>> q(domain);
q.enqueue(42);                                    // from any thread
std::optional<std::int64_t> v = q.dequeue();
```

Link `src/thread_slot.cpp` (or the `ironwood` CMake target). Values must be trivially copyable.

## How it works

**Reclamation.** A thread that unlinks a node cannot free it at once: another thread may have loaded the pointer a moment earlier. With epochs, threads announce the global epoch on entering an operation; the epoch advances only when all active threads have announced the current one, and a node retired at epoch `r` is freed once the epoch reaches `r + 2`. With hazard pointers, a reader publishes the pointer it is about to use in one of its slots and then re-reads the source to confirm it was still linked; a retiring thread frees only nodes no slot holds. Both need a store-load barrier between publishing and reading, which is a `seq_cst` fence on each side. Two details matter under the C++20 memory model and are easy to get wrong: the announcement and the hazard store are release stores (they overwrite an earlier value whose release ordering a reclaimer would otherwise lose), and a thread advancing the epoch reads it before its fence, not after. Scans cover only the thread slots that have used the domain. [docs/DESIGN.md](docs/DESIGN.md) gives the orders operation by operation and the informal safety arguments.

**The explorer.** Simulated threads are real threads that take turns: before every atomic operation a thread parks and the scheduler picks who goes next. Code between atomic operations cannot interact, so an execution is fully determined by its list of picks. Depth-first search with a preemption bound (switching away from a thread that could continue counts as one preemption) enumerates every schedule with 0, then 1, then 2 preemptions, so a reported bug uses the fewest preemptions possible. After each execution it checks for use after free (the quarantine destroys a tag inside every atomic of a freed node), lack of progress, double frees, linearizability of the recorded history and a final consistency check. The reclamation code runs on the instrumented atomics too, so its fences and scans are interleaved like everything else.

**Linearizability.** Each operation is recorded with its invocation and response time. The checker looks for an order of the operations that respects real time and is a legal run of the sequential specification, backtracking over which operation takes effect next and memoising (linearized set, state) pairs that already failed. Operations that never returned are allowed: each may take effect at any point after its call, or not at all. The tests compare the checker with a brute-force search over every order on 24,000 random small histories (both verdicts well represented), and check that the shrinker's witness still fails and that no operation it may remove can go. Real-thread tests record thousands of short histories with randomized yields and check every one.

## What the checks found

All five planted bugs are caught by depth-first search within two preemptions and by PCT with seed 1 (`tools/planted.sh`). The search is deterministic: the schedule counts below are the same in every process and are checked exactly by `tools/planted.sh` and the test suite.

| Planted bug | Caught as | Preemptions | Schedules until found |
| --- | --- | ---: | ---: |
| MS queue: lagging tail not swung by other enqueuers | no progress (an enqueuer spins behind a stalled one) | 1 | 23 |
| Treiber stack: deferred reclamation off, memory reused | use after free after an ABA compare-and-swap | 1 | 7 |
| Harris list: unlink without marking | not linearizable: `insert(4) -> true`, later `contains(4) -> false` | 2 | 507 |
| Hazard pointers: publish without re-reading the source | use after free | 1 | 20 |
| Ring: freed cell gets sequence `pos + capacity - 1` | an empty ring refuses a push | 0 | 1 |

Two results that were not planted:

- **Vyukov's ring is not linearizable when an operation fails.** With one preemption the explorer finds a thread that pushes 2, then pops and gets "empty", because an earlier producer holds ticket 0 and has not published it. Symmetrically, a push can report "full" while a consumer that claimed a ticket has not yet released its cell. Successful operations do linearize (at the compare-and-swap that claims their ticket); only the failed answers can be ones no sequential queue would give. The ring is therefore checked against a specification that allows failed `try_push`/`try_pop`, plus a drain-and-refill check after the threads finish (scenario `ring-strict` keeps the strict check as a documented expected failure). In a recorded trace the drain-and-refill check runs on its own Check lane, so the push it refuses is visible.
- **The hazard-pointer plant is harmless in the queue and the list.** Both algorithms re-validate on their own (Michael's queue re-reads `head`, Michael's list re-reads `*prev`) after protecting, which covers a `protect` that forgot to; only the Treiber stack depends on `protect` alone.

Clean scenarios, exhaustive within the bound (from `tools/planted.sh`): msq-ebr 1,464 schedules, msq-hp 2,468, treiber-ebr 1,925, treiber-hp 1,448, set-ebr 1,542, set-hp 4,106, map-ebr 4,372, ring 240 (all within 2 preemptions); msq-3 (three threads) 285 and map-hp 120 within 1. The whole script takes about 30 seconds. The test suite also runs 9,000 real-thread histories (1,000 per structure and reclamation scheme, three threads with four operations each), all linearizable, and moves 80,000 distinct values through both queues and the stack with 4 producers and 4 consumers, each value seen exactly once.

## Measured throughput

`build/release/ironwood-bench 16 200` on a Mac Pro (Xeon E5-1680 v2, 8 cores, 16 hardware threads, Apple Clang 17, `-O2`), median of three 200 ms runs per point, while the machine was also running other work (load average 5 to 7). Queue and stack numbers count an enqueue-dequeue (push-pop) pair as one operation; the map mix is 90% get, 5% put, 5% erase over 4,096 keys. Millions of operations per second:

| Structure | 1 thread | 2 | 4 | 8 | 16 |
| --- | ---: | ---: | ---: | ---: | ---: |
| ms_queue / ebr | 4.31 | 3.23 | 4.50 | 5.19 | 4.18 |
| ms_queue / hp | 4.03 | 3.79 | 4.23 | 5.20 | 4.23 |
| ring_queue | 66.03 | 9.82 | 8.07 | 6.22 | 4.74 |
| mutex std::queue | 22.61 | 11.37 | 9.97 | 6.73 | 6.37 |
| treiber / ebr | 4.79 | 6.47 | 5.13 | 4.89 | 4.07 |
| treiber / hp | 5.08 | 7.45 | 4.96 | 4.84 | 3.66 |
| mutex std::vector stack | 21.91 | 10.64 | 9.26 | 7.29 | 6.58 |
| so_map / ebr | 12.13 | 20.44 | 38.03 | 62.83 | 77.49 |
| so_map / hp | 9.02 | 15.00 | 31.45 | 52.59 | 72.47 |
| mutex std::unordered_map | 31.95 | 12.19 | 7.21 | 5.57 | 5.01 |

What this says, plainly:

- **Locks win for the queue and the stack on this machine.** A mutex around `std::queue` or `std::vector` is about 5 times faster with one thread and still ahead at 16. The lock-free versions allocate a node per element (plus a header), fence on every operation and contend on one or two cache lines just like the lock does; what they offer is a progress guarantee (no thread can block the others by being descheduled while holding a lock), not raw speed.
- **Locks also win for the map with one or two threads** (32 against 12 Mops at one thread). From four threads on the split-ordered map pulls away: reads write no shared line, so it keeps scaling to 16 threads (77 Mops), while the single-mutex `std::unordered_map` gets slower as threads are added (5 Mops).
- **Hazard pointers cost more than epochs** on the map (a fence per node visited instead of per operation): 9 against 12 Mops with one thread, 72 against 77 at 16.
- The ring retries each `try_push`/`try_pop` until it succeeds, so only completed pairs count. With one thread it is the fastest queue here (no allocation), but under contention it drops to the mutex's level: producers and consumers wait on each other's tickets.

A rerun of the one- and two-thread points after the review fixes (which change no x86 instruction on the fast paths: release and relaxed stores compile alike there) came within 10% of the table. Your numbers will differ; the command above reproduces the table on your machine.

Every memory order forced to `seq_cst` (`sh build.sh seqcst`, same machine, run right after): the ring with one thread drops from 66 to 37 Mops (its release stores become locked exchanges on x86), the map is 10 to 20% slower (69 against 77 Mops at 16 threads with epochs), and the queue and stack do not change measurably because their costs are allocation and contended compare-and-swap, which are already full barriers on x86. The CI job `seq-cst` repeats the comparison on Linux; arm64 is where the weaker orders should matter most, and that has not been measured.

## Limitations

- **Not a replacement for folly or libcds.** No skip list, no wait-free structure, no memory pooling, no tagged-pointer fallback, the map never shrinks and stores immutable values, values must be trivially copyable, and the ring's capacity is at most 2^32 (it is rounded up to a power of two).
- **At most 128 threads may use Ironwood at the same time.** A thread takes a slot on first use and returns it when it exits; the 129th concurrent thread aborts with a message. Nodes a thread retired but could not free yet stay in its slot: the next thread that gets the slot frees them in its own collections, and the domain's destructor frees whatever is left (tested).
- **The memory-order arguments are informal.** They follow the papers and the C++ model and are written next to each operation and in DESIGN.md, but they are not machine-checked.
- **The explorer only sees sequentially consistent interleavings.** A wrong `acquire`/`release` does not change any simulated execution. That class of bug is left to ThreadSanitizer and to the arm64 CI runner, which are evidence, not proof.
- **Exhaustive means exhaustive within the bound,** for scenarios of 2 or 3 threads with 1 to 3 operations each. Bugs that need more preemptions or larger scenarios can be missed.
- **Epochs need cooperation.** A thread stalled inside an operation stops all reclamation: in a test, 1,000 nodes retired past one stalled reader all stay allocated. Hazard pointers bound the damage instead (the same test keeps at most the pinned node plus one scan's worth, `scan_every`) but cost more per node.
- gcc was not available on the machine this was built on; the gcc builds run only in CI.

## Layout

`include/ironwood/` structures, reclamation (`reclaim/`), checker (`check/`), scheduler and explorer (`sim/`); `src/` the compiled parts; `tests/`; `tools/explore.cpp` (the CLI), `tools/planted.sh`, `tools/compile_each.sh`; `bench/`; `web/` the trace viewer; `docs/DESIGN.md`.

## References

Herlihy and Wing 1990, Linearizability: a correctness condition for concurrent objects. Wing and Gong 1993, Testing and verifying concurrent objects. Treiber 1986, Systems programming: coping with parallelism. Michael and Scott 1996, Simple, fast, and practical non-blocking and blocking concurrent queue algorithms. Harris 2001, A pragmatic implementation of non-blocking linked-lists. Michael 2002, High performance dynamic lock-free hash tables and list-based sets. Michael 2004, Hazard pointers: safe memory reclamation for lock-free objects. Fraser 2004, Practical lock-freedom. Shalev and Shavit 2006, Split-ordered lists: lock-free extensible hash tables. Musuvathi and Qadeer 2007, Iterative context bounding for systematic testing of multithreaded programs. Burckhardt, Kothari, Musuvathi and Nagarakatte 2010, A randomized scheduler with probabilistic guarantees of finding bugs. Lowe 2017, Testing for linearizability. Vyukov, Bounded MPMC queue (1024cores.net).

## License

MIT, see [LICENSE](LICENSE).
