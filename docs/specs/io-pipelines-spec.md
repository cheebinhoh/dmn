<!-- Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved. -->

# I/O interfaces, pipes, and sockets

**Status:** Current behavior is extracted from `Dmn_Io`, `Dmn_Pipe`, and
`Dmn_Socket`. The legacy tee-pipe has been removed.

## `Dmn_Io<T>`

The interface defines `read() -> optional<T>`, bulk `read(count, timeout)`,
copy and move `write()` overloads, and `shutdown()`. It makes no general
thread-safety guarantee. A null optional is an implementation-specific
end/timeout/shutdown indication, so callers must check the concrete adapter
contract. `shutdownUnblocksRead()` defaults to false: `shutdown()` does not
promise to resume a blocked `read()`. An adapter that does resume it must
override the predicate. The default bulk read returns an empty vector;
implementations that support batching must override it.

## `Dmn_Pipe<T, QueueType>`

The pipe combines `Dmn_Io`, a queue implementation, and `Dmn_Proc`. Without a
processing callback, consumers read synchronously. With a callback supplied to
the constructor, a background thread repeatedly dequeues up to the configured
batch count and invokes the callback for each item. Writes enqueue immediately.
In ordinary mode, `waitForEmpty()` first waits on the queue. That snapshot is
the queue pop count. It equals accepted writes only when the queue wait ended
because the FIFO was empty. The pipe then waits for processed accounting to
cover that pop count, unless shutdown or a processing failure ends the wait.
A failure is rethrown and no count is returned. The return is the processed
prefix of that pop-count snapshot, so shutdown can make it 0. Scheduled mode
snapshots accepted writes instead; see below.

`readAndProcess()` performs the dequeue and invokes callbacks before updating
the processed counter. An empty callback throws `std::logic_error` before the
pop, so it does not destroy the batch. That is not the constructor's empty
task, which is valid. If a callback throws, items whose callbacks completed
successfully are accounted; the failed item and any remaining items in that
batch are not. The first processing exception is retained. A background
callback exception stops the worker. `waitForEmpty()` rethrows the retained
exception rather than treating the failed work as finished.
Once that failure is published, `write()` throws `std::runtime_error` and does
not enqueue. That rejection is not the callback exception. The failure does
not shut down the underlying queue, so `read()` can still drain a leftover
FIFO item. `waitForEmpty()` rethrows the original callback exception on every
later call, including when a FIFO item remains. It does not wait for that
leftover to be drained. A blocked `read()` is not told about the failure.
`shutdown()` closes the queue and wakes it before it returns.
`shutdownUnblocksRead()` is true. An empty result closed by shutdown is
`std::runtime_error`, not an empty optional and not the callback exception.
Join that reader. Do not `pthread_cancel` it while the exception is
unwinding: Darwin reports that as `SIGTRAP`. The pipe is not reusable.

The callback is invoked outside the bookkeeping mutex. Bulk reads delegate to
the selected queue; the pipe does not re-arm a timeout after an empty return.
A timed-out bulk read that finds no item, and no shutdown, still returns
empty. A read started after shutdown is rejected by the queue. An
already-admitted blocking read that shutdown wakes with no item is turned into
the same `std::runtime_error` by the pipe.

### Opt-in scheduled writes

`Dmn_Pipe` also has an opt-in constructor mode, enabled by passing `true` as
the final `enable_scheduled_writes` argument, and
`writeAt(steady_clock::time_point, item)` overloads. Existing constructor calls
remain valid and retain their existing behavior because scheduled writes
default to disabled. Scheduled mode starts one worker even when no processing
callback is supplied. It does not start a second thread. Construction throws
if that worker cannot start. An empty callback is valid: due items then
accumulate in the FIFO until the caller reads them. Calling `writeAt()` on a
pipe constructed without scheduled writes enabled throws `std::logic_error`;
use ordinary `write()` for immediate FIFO writes. The batch-count and
pop-timeout arguments apply only to the ordinary worker loop. In scheduled
mode each pass appends every already-due item, then takes at most one FIFO
item. When the callback returns, the next pass starts at once if another item
is waiting. The worker sleeps only when the FIFO is empty and nothing is due.

`write()` still enters the FIFO. `writeAt()` stores the item in a deadline
multimap. Equal deadlines keep submission order. On each wake the worker
appends every already-due item to the FIFO tail, in deadline and submission
order, while holding the pipe mutex. A concurrent `write()` cannot split that
set or jump ahead of it. This happens whether or not a callback is live, so a
continuous FIFO stream cannot defer an already-due item once that wake has
appended it. Items already queued, and items written while the callback is
running, stay ahead until the next wake. With a live callback the worker then
takes one FIFO item, releases the mutex, and calls the callback. That is one
item per pass, not a drain of the FIFO. When the callback returns, the next
pass starts immediately if another item is waiting. `read()` can take an
appended item too, including while the callback is running. Without a
callback, or after the callback has failed, the worker does not pop the FIFO.
The append is not processing. `read()` cannot see an item before that append.
After the append it is an ordinary FIFO item. A later `write()` queues behind
an item that has already been appended. Before the deadline, an ordinary write
can still be consumed first.

The worker waits until a scheduled write becomes the new earliest deadline or
the current deadline is reached. A scheduled write wakes it only when the
inserted item is the new head, so a later or equal deadline does not interrupt
a wait for the current head. Ordinary writes also wake it, because writers use
`notify_all` on the condition variable. That wake does not by itself deliver
or append a future item.

In scheduled mode, `waitForEmpty()` snapshots accepted ordinary and scheduled
writes and waits until that snapshot has been processed, unless shutdown or a
retained exception ends the wait first. Appending an item is not processing,
so the wait includes the deadline and the later read or callback. The return
is how many of those accepted items have had a callback return. If processing
catches up, that equals the snapshot. Shutdown can wake the wait early; the
return is then only that processed prefix, and it can be 0. A discarded
`writeAt()` item was accepted into the snapshot, but it is not in the returned
count. Ordinary `shutdown()` notifies
the accounting wait after setting its flag and before joining. `shutdown()` with a
live processing callback rejects later writes, appends due items as their
deadlines arrive, delivers the FIFO to the callback, and waits through pending
deadlines before closing the FIFO. That join can wait until the latest pending
deadline. Without a processing callback, or after a callback failure, shutdown
does not wait for a future deadline or an external reader: the worker stops,
items not yet appended are destroyed, and the FIFO is closed.
`shutdownDiscardingScheduled()` destroys items not yet taken or appended,
wakes `waitForEmpty()` immediately, and still finishes a callback already
running plus FIFO items already accepted, including items already appended.
Destruction calls `shutdown()`, not the discarding form. `waitForEmpty` still
returns early if shutdown happens while another caller is waiting.

Scheduled writes and shutdown use the pipe mutex to order the shutdown
transition against the write check-and-enqueue operation. The atomic shutdown
flag is set while holding that mutex. The worker is notified after the lock
is released. The FIFO is shut down only after that one worker has joined.

The pipe shutdown flag and underlying queue shutdown flag are separate
lifecycles. The queue's in-flight guard checks its own shutdown state, so
setting the pipe flag does not prematurely reject a non-blocking FIFO poll.
The scheduled worker does not block inside a queue pop, so shutdown can wake
it without closing the FIFO first. On an orderly shutdown wake it appends
already-due items before taking one FIFO item. A discard stop with a live
task skips that append, because those items were already removed. It does not
hand a due item to the callback directly.

A processing callback exception stops further calls to that callback. The
first exception is retained. `waitForEmpty()` wakes immediately and rethrows
it, including when FIFO or scheduled items remain. Later calls rethrow the
same exception. Later `write()` and `writeAt()` throw `std::runtime_error`
and do not enqueue; that rejection is not the callback exception. The failure
does not shut down the FIFO. The same worker keeps appending already-due
items, so `read()` can drain a leftover FIFO item and an item appended after
the failure. A not-yet-due item stays invisible until its deadline or until
shutdown destroys it. The pipe is not reusable. If the worker cannot be
started, construction throws rather than returning an object that would
accept work it cannot deliver or append.

## `Dmn_Socket`

The public class implements `Dmn_Io<std::string>` and owns one file descriptor.
The implementation creates an `AF_INET` `SOCK_DGRAM` socket, enables
broadcast, and binds to the configured address/port unless `write_only` is
true. IPv4 literals and ports are validated before socket creation. Read-mode
sockets allow an empty address for wildcard binding and port 0 for an
OS-assigned local port; write-only sockets require a destination address and a
nonzero port. Writing through a wildcard-bound or port-zero socket is rejected
because neither has a configured datagram destination.

`read()` receives one datagram into a `BUFSIZ` buffer and returns an engaged
optional, including an empty string for a valid zero-length datagram. UDP
datagram boundaries are preserved; framing within a datagram is
application-defined. Receive errors throw `std::system_error`; oversized
datagrams are consumed, discarded, and reported as
`std::errc::message_size`, not returned as partial strings. `write()` throws
`std::system_error` on send failure. The rvalue write overload delegates to
the const overload and does not transfer socket ownership. If socket creation
succeeds but configuration or binding fails, construction closes the
descriptor before propagating the exception.

`Dmn_Socket` is not thread-safe: callers must externally serialize operations
when sharing an instance. `read()` may block indefinitely, and the inherited
`Dmn_Io::shutdown()` is a no-op for this adapter; it does not interrupt a
blocked receive. Callers must stop and join all I/O threads before destroying
the socket. Closing its descriptor during destruction is not a supported way
to cancel another thread's blocked read. `shutdownUnblocksRead()` stays
false, so `Dmn_DMesgNet` cancels and joins its owned socket reader before
releasing the adapter.

This is message-oriented UDP, not TCP: there is no stream framing, connection
handshake, retry, delivery guarantee, or peer authentication. The receiver's
address binding and the sender's destination are currently derived from the
same `ip4` argument.

## Removed legacy tee-pipe

`Dmn_TeePipe` was removed because it depended on the obsolete bounded-queue
API and was not part of the supported `Dmn_Io`/`Dmn_Pipe` interfaces. No
tee-pipe type is currently provided by this library.
