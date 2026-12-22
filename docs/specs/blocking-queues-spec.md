<!-- Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved. -->

# Blocking queues and shutdown safety

**Status:** Code-derived specification of the queue abstraction, mutex and
lock-free implementations, and in-flight operation guard.

## Module map

- `Dmn_BlockingQueue<Derived,T>` is a CRTP-facing API.
- `Dmn_BlockingQueue_Mt<T>` stores values in a mutex-protected `std::deque`.
- `Dmn_BlockingQueue_Lf<T>` is an MPMC Michael–Scott linked queue with
  a constructor spin budget before an indefinite pop parks, and
  epoch-based node reclamation.
- `Dmn_Inflight_Guard<T>` issues RAII tickets to prevent teardown/reclamation
  from racing with operations already admitted.
- The obsolete `Dmn_Limit_BlockingQueue<T>` header was removed; it is not a
  supported variant of the current queue API.

## Shared queue contract

`push(const T&)` copies; `push(T&&)` moves. Neither queue uses
`move_if_noexcept` on push. That fallback is used only when taking an item
out. `pop()` waits for one
item and throws if shutdown interrupts it. A mutex pop returns an item it
finds already queued, including after shutdown. A mutex pop that was waiting
does not take an item if the shutdown flag is already set when the wait
returns. The lock-free queue throws after shutdown nulls the tail, even if
nodes remain. `popNoWait()` returns an empty optional when no item can be
taken. The mutex queue does that only when empty. The lock-free queue also
does it after shutdown nulls the tail, even if nodes remain. `pop(count,
timeout)` is an implementation virtual. Both queues treat timeout 0 as wait
indefinitely and a positive timeout as microseconds. The mutex timeout
measures only the condition wait. The lock-free timeout is measured from the
start of the call and includes time spent taking items. An
already-admitted bulk pop does not throw on shutdown. `waitForEmpty()` waits
until the concrete empty condition, shutdown, or `abandonWaitForEmpty()`. The
mutex queue returns the pop count. The lock-free queue returns the successful
push count. The abstract queue's `shutdown()` sets
the base shutdown flag; each concrete queue must wake/block/reject operations
appropriately.

### Mutex queue

The queue is unbounded and protects data/counters with one mutex. Pushes append
and `notify_all` on the condition shared by `pop()` and `pop(count)`. Those
waiters do not share a predicate. `notify_one` can wake a bulk waiter that
still needs more items; that waiter sleeps again and does not wake another
waiter, so a single-item pop can stay blocked while an item is queued. A pop
that leaves items also uses `notify_all` for the same reason.
`dmn-test-blockingqueue-mt-notify` parks a `pop(2)` before a `pop()`, then
pushes one item. The single pop must return that item. Single-item pop can
block;
`popNoWait()` returns immediately. Bulk pop takes up to `count`; a positive
timeout is only the condition wait, in microseconds, and permits a partial
vector when at least one item is available at timeout. A zero timeout waits
until the requested count is available. `shutdown()` sets the shutdown flag
while holding the queue mutex, then notifies both condition variables, then
waits for previously admitted push and pop tickets. `waitForEmpty()` does not
take a ticket, so shutdown wakes it but does not wait for it. Holding the
mutex closes the window where a waiter has checked its predicate but has not
yet entered the wait. `push()`, `pop()`, and `waitForEmpty()` register a
pthread cleanup handler that unlocks that mutex if cancellation still owns
it. Darwin cancellation does not run `std::unique_lock` destructors; without
the handler, `shutdown()` deadlocks on the mutex a cancelled waiter abandoned.
libstdc++ cancellation throws `__forced_unwind` and the `unique_lock`
destructor unlocks, so the handler unlocks only when the lock is still owned.

`waitForEmpty()` returns the cumulative pop count when the queue is empty,
shutdown is set, or `abandonWaitForEmpty()` is true. The pop/push equality
assert applies only when the queue is empty.

An already-admitted `pop(count, timeout)` wakes when shutdown begins and drains
up to `count` items currently queued, returning a partial batch or an empty
vector if no items remain. Calls that begin after shutdown are rejected. The
cleanup handler covers cancellation inside `pop()`. It does not cover a C++
exception thrown after `pop()` returns. `Dmn_Pipe::read()` throws in that
window; cancel that thread only before the exception starts, or join it
instead.

### Lock-free queue

The live FIFO is a linked list with a dummy head node and atomic head/tail
pointers. Push/pop follow the Michael–Scott helping pattern. The CAS path
takes no mutex and starts no helper thread. An empty pop is not lock-free
progress: it yields, or parks after the spin budget. The constructor argument
`spinBeforeWaitUs` is the busy-spin cap in microseconds for an empty
indefinite pop. `0`, the default, never calls `m_tail.wait()`. The pop loads
the tail and yields until push or shutdown stores a different pointer. A
positive value, such as `1` for one microsecond, is a cap rather than an
exact sleep. Pass it in parentheses. Braces select the initializer-list
constructor when the element type can be built from a long. After that
cap, an indefinite pop calls `m_tail.wait()` on the tail it observed.
`push()` and `shutdown()` store a new tail and then call
`m_tail.notify_all()`. On this libstdc++, `atomic::wait` returns only when
the waited value changes, so a notify that leaves the tail unchanged does
not finish the wait. `wait()` may also return spuriously; the pop checks the
tail again. `pop()` throws when that wait ends with no item. Bulk pop returns
up to `count`, bounded by a positive microsecond timeout; zero waits
indefinitely unless shutdown begins. It does not throw merely because
shutdown began. A positive timeout does not park. `atomic::wait` has no
deadline, and the deadline must not be stored into the tail. That pop keeps
spinning until the timeout ends. The deadline starts at the call, so time
spent taking items counts against it. The spin budget does not shorten it.
`atomic::wait` is not a cancellation point. `testcancel()` runs during the
spin, before a park, and after the park returns. A cancel during the park is
delivered when push, shutdown, or a spurious wake brings the wait back.
Default `0` never parks, so cancel stays prompt. Shutdown nulls the tail,
notifies a parked pop, rejects future pushes, and waits for admitted
in-flight tickets. A later pop does not drain nodes still linked from the
head. The destructor frees them. The initializer constructor copies each
element through `push()`, so it takes the same in-flight ticket as a later
push. It accepts the same spin budget.

Removed head nodes are retired to an epoch bucket associated with the caller's
in-flight ticket and reclaimed only when that bucket is inactive. The epoch
table has 50 buckets; the current epoch advances based on operation counts,
not wall time. This is internal reclamation state and is not an application
visible epoch.

`waitForEmpty()` observes an atomic outstanding-item count rather than
traversing queue nodes. The count includes published items and pushes currently
being published; it is decremented on dequeue or if a push fails. The method
holds an in-flight ticket for teardown coordination and returns when the count
reaches zero or shutdown begins. It returns the cumulative successful push
count. Producers still require external coordination: callers must stop
producers before calling `waitForEmpty()` and keep them stopped until it
returns. Concurrent consumers are safe.

### In-flight guard

`enterInflightGate()` returns a unique ticket or throws if a derived object's
closed predicate is true. The ticket increments the active count, obtains an
optional per-operation value, and calls the matching leave hook at destruction.
`waitForEmptyInflight()` blocks until the count reaches zero. Derived
implementations must close admission before waiting; the guard does not itself
provide a shutdown flag.

## Required invariants and caller expectations

- Do not destroy a queue while another thread may newly call its API. Shutdown
  closes admission and waits for admitted push and pop tickets. The mutex
  queue does not wait for `waitForEmpty()`: that call takes no ticket.
  Shutdown wakes it. Join that caller before destroying the queue.
- Stop and coordinate all producers before calling LF `waitForEmpty()`; it
  waits for consumers to remove outstanding items but does not prevent later
  producers from enqueueing new items after it returns.
- Queue element construction/destruction and moves occur as part of queue
  operations and may throw according to `T`'s behavior.
- Do not infer FIFO order across multiple consumers from the order in which
  concurrently returned values are processed by callers.

## Lock-free queue stress coverage

`dmn-test-blockingqueue-lf-pop-wait` checks the constructor spin budget:
default `0` keeps an empty indefinite pop on the yield loop, a positive
budget parks that pop, shutdown wakes the park, and a positive timeout
still returns a partial batch without parking.

`dmn-test-blockingqueue-lf-stress` exercises repeated epoch-bucket reuse,
concurrent push/pop racing with shutdown, throwing element copy/move operations,
and multiple blocking consumers interrupted by shutdown. It can be run under
AddressSanitizer and UndefinedBehaviorSanitizer with a separate build:

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --target dmn-test-blockingqueue-lf-stress
ctest --test-dir build-asan -R '^dmn-test-blockingqueue-lf-stress$' \
  --output-on-failure
```

ThreadSanitizer requires a separate build using `-fsanitize=thread` in both
compiler and linker flags; it cannot be combined with AddressSanitizer.

## Gaps / improvements

1. The removed bounded queue had referred to the old one-parameter queue base
   and old push/pop signatures; there is no supported bounded-queue variant.
2. A mutex pop that was waiting does not take an item if shutdown is already
   set when the wait returns. The lock-free queue does not drain nodes left
   on the head after shutdown.
3. Timeout accounting differs. The mutex timeout is only the condition wait.
   The lock-free timeout starts at the call and includes time spent taking
   items. A positive lock-free timeout cannot park: `atomic::wait` has no
   deadline.
4. Mutex `waitForEmpty()` takes no in-flight ticket. Lock-free
   `waitForEmpty()` yields until empty, shutdown, or abandon. It does not
   use the spin budget.
5. `push(T&&)` always moves. `move_if_noexcept` applies only when taking an
   item out. A negative timeout and `count == 0` are not a supported
   contract. `count == 0` is an assert that disappears in `NDEBUG`.
