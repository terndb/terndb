# The engine behind a server session

`sh/sysl/terndb/engine.sysl` joins the session layer to the database. An **`Engine`** is one in-memory database —
the MVCC `Store` (`store.md`), which holds the `MemCatalog` — shared by every connection of a server. An
**`EngineConn`** is one connection of a role, and is the `Executor` a `ServerSession` drives
(`session_executor.sysl`). Its tests (`engine_tests.sysl`, `engine_txn_tests.sysl`) drive a real client and a
real server session joined by real frames, so every statement crosses the wire as an encoded envelope and
parameter block and every result comes back as `Batch` payloads.

## A statement's life

- **`start`** validates: the envelope is decoded (`read_envelope`), checked structurally (`check_errors`) and
  type-checked against the catalog (`type_errors`, `type_envelope`), and a validation error carries every error
  of the first phase that has one (`wire-protocol.md` §8.1 rule 3). The catalog is the one the statement's
  transaction sees (§ Transactional DDL): an explicit transaction's view, at read committed at the statement
  snapshot taken first, or the newest committed catalog for an implicit one. A DDL statement is validated by
  applying it to a copy of that catalog. The parameter block is decoded by the declared types, resolved in the
  catalog. Then the transaction: the explicit one named, or a new implicit one with the invocation's options;
  the statement's catalog read is recorded in it (`ddl.md` §6.2). The `ResultHeader` reports the snapshot.
- **`next`** runs one parameter tuple at a time, its transaction's view installed first — a query or DML
  statement through `run_statement`, a DDL statement through `Store.ddl` — and hands out that tuple's batches
  one per call. Batches are passed
  through as the executor made them unless the request asked for `batch_rows` or `batch_bytes`, or the tuple is
  not the first, in which case they are decoded and encoded again (§6.4 rules 5–6).
- **`finish`** commits an implicit transaction; `cancel` rolls it back, or aborts an explicit one with
  `cancelled`.

Any failure in a transaction aborts it in the store with its code (`isolation.md` §5.1): validation and binding
errors in `start`, runtime, constraint and isolation errors from the store in `next`, a commit's validation in
`finish` or `commit`. The session decides `txn_state` and `retryable`.

## Commits and the log

The engine runs on one thread, and a sync of the log takes about 4 ms (`F_FULLFSYNC` on an Apple SSD). A commit that
waited for its sync on that thread would keep every other commit out of the log meanwhile, and no two could ever share
a sync. So while a server or an embedded database runs, a second thread, the `LogSyncer` (`log_syncer.sysl`), makes the
syncs, started by `Engine.sync_aside` and ended by `sync_inline`:

- **A commit is published and not waited for.** `Store.commit_unanswered` appends the commit record, publishes the
  commit, and answers the end of the log prefix that must be durable before the client is told (`until`). The engine asks
  the syncing thread for it and goes on with the next request.
- **A session alone is synced for on the engine's thread**, at the end of the turn its commits came in (`Engine.end_turn`),
  so that those it sent together still share one sync. Handing a sync to the other thread and back costs one client
  up to a third of its commits per second on a busy machine, and buys nothing when nobody else is there. A session is
  alone when it is the only one connected, or no other has begun or ended anything for 100 ms (`LoneAfterMs`). The first
  request of another waits for the sync running then, one at most, and from there on the syncing thread is used.
- **The session holds the answer.** `Finished`, `Ended` and a `Failure` carry `until`; for one that is not 0 the session
  keeps the terminal message (`Req.ending`) and asks `Executor.may_answer` at each tick. Once it holds one, nothing
  replaces it but the log's failure: no cancel, no timeout, no `Rollback`. A shutdown whose grace is over waits for it.
- **The end of a sync wakes the engine's thread**: the server's poller through its `Waker`, an embedded database's
  condition variable. That tick sends every answer the sync covered.
- **One sync covers what was appended when it began** (`wal.md` § Group commit). The thread syncs as soon as it is asked
  and idle, with no delay, so a client on its own waits for one sync, and under load each sync takes the commits that
  arrived during the one before. Told to stop, it syncs what it was asked for first.
- **An append that overfills the log's buffer flushes it on the engine's thread** (`wal.md` § Appending), after a flush
  the other thread has begun. The commits it covers are told at the next tick, and a failure there is theirs as any is.
- **A checkpoint or a snapshot may begin while commits wait**, and takes them as committed. Its end is made durable, and
  the log before it with it, before the status files and `CONTROL` name them so and the transaction table may forget
  them (`undo.md` § The transaction table); when that sync fails neither happens.
- **What waits for what** is `isolation.md` §6. `Txn.seen` is the end of the newest commit record when the transaction
  last took a snapshot; a transaction that wrote nothing waits for that, and for the newest sequence reservation
  (`CatalogVersions.reserved`), from which it may have drawn.
- **A commit that changed the catalog waits on the engine's thread**, so that its jobs, and every statement validated
  after it, go by a catalog no crash takes back.
- **The outcomes not known yet** are in `Engine.undurable`, kept also when the session has gone, and `TransactionStatus`
  answers `in_progress` for them. When the log fails, each commit that waited is told `commit_unknown` and stays
  `in_progress`; a reader that waited is told so too, and a held error gives way to the log's own.

The two threads share the `Wal` alone, each reaching what is in it under its locks (`wal.md` § Appending); pages,
checkpoints, snapshots and the recycling of segments stay the engine's thread's. Without a syncing thread (an engine
driven directly, or a system that will not start one) each commit makes its own sync before it returns. Under `snapshot`
durability no commit waits for the log, and the thread is never asked.

Tests: `group_commit_tests.sysl` (the engine and both session kinds), `session_held_tests.sysl` (the session's side over
a fake engine), `serve_stop_tests.sysl` (a server stopped by a signal and by a failed sync while commits wait).

## Row-lock waits

The store is single-threaded and answers `Wait(holder)` rather than blocking, having written nothing. The
statement is then **parked**: `next` answers `NotYet` while `holder` is live, and runs the statement again
from its start once it is not. The session asks again at every arrival and every tick, which is
`wire-protocol.md` §7.5. A cycle is refused by the store with `deadlock_detected` before anything parks. A DDL
statement parks the same way on another transaction's catalog lock (`ddl.md` §6.1). A holder that rolls back to
a savepoint lets the locks of the span go while it stays live (`wire-protocol.md` §5.5 rule 5), so a parked
statement also runs again whenever the store's count of such rollbacks (`Store.released`) has moved since it
parked.

The engine is made with a `Clock` (`clock.sysl`: `now_ms`, milliseconds from an origin of its own), which a
server gives as `MonotonicClock`, over `sysl.posix.time.monotonic`; the tests give a `ManualClock` they set by
hand. A statement notes the reading when it first parks, and every `next` that finds it still parked
compares the time since with its transaction's `lock_timeout_ms` — `Begin`'s for an explicit transaction,
the statement's implicit options otherwise, both already filled from the connection's defaults. A wait that
long fails with `lock_timeout` and aborts the transaction through `Store.abort_with`, which a retryable code
rolls back whole (`wire-protocol.md` §7.5 rule 5). The wait goes on across runs again until a run gets past
the lock, and a cycle is still refused before anything parks, so deadlock detection comes first. Tests:
`engine_lock_timeout_tests.sysl`.

## Savepoints

`savepoint`, `rollback_to` and `release` are the store's (`store.md` § Savepoints); the session keeps the names
and refuses an unknown one with `W2012` before the engine sees it, and a failure the store answers aborts the
transaction like any error. Tests: `engine_savepoint_tests.sysl`.

## Transactional DDL

The catalog is versioned under MVCC in the store (`store.md` § The versioned catalog), so DDL obeys its
transaction (`ddl.md` §9): it is visible to its own transaction at once and to others from its commit, and a
rollback — asked for, or by any error — takes it back with the rows written under it. The store's `catalog` is
the catalog of the operation in progress, so the engine installs the right one before every use: `Store.enter(t)`
for a statement of `t`, `enter_latest` for `Prepare` and for a statement that will begin an implicit
transaction. `catalog_version` (in `Ready` and `Prepared`) is the newest committed catalog's. Tests:
`engine_ddl_txn_tests.sysl`.

The jobs a commit starts have ended when it returns (`store.md` § Jobs). `AwaitJobs { txid }` therefore answers at
once with the store's record of them, one row per job in the `ddl.md` §3.2 rule 4 shape, its result type in its
`ResultHeader` and its row count in `Complete`; it changes no catalog, and inside an explicit transaction it is
`Q6010`, which aborts that transaction like any refusal. Tests: `engine_jobs_tests.sysl`, and the jobs
themselves `store_validate_tests.sysl` and `store_index_build_tests.sysl`.

The **plan cache** keys an entry by the version of the catalog it was validated against; no two catalogs share a
version, a transaction's own view included. A lookup by digest (`cached(shape, txid)`) installs the catalog
`txid` sees and validates an entry of another version again, dropping it if it fails or its result type
changed, so a statement cached under one transaction's uncommitted table is `W2004` to everyone else.

## Roles and privileges

A connection runs as the role it authenticated as: the server session calls `Executor.authenticated(user)` once
the handshake succeeds, before `Ready`, and `EngineConn` takes that user as its role, for DDL, for the privilege
checks and for its plan-cache key. The user directory is `CatalogAuthority` (`engine_authority.sysl`): it wraps
the server's own credentials and answers a verifier, a token's user or a peer login only for a role the newest
committed catalog holds with `login`, so any other user fails as an unknown one does (`W3001`); which methods are
permitted is left to the credentials, so it says nothing about which roles exist (`ddl.md` §2.10 rule 1).

Privileges are checked at validation (`statement_privileges`, `ddl.md` §2.10 rules 4 and 8) against the catalog
the statement's transaction sees, so a `Grant` or `Revoke` is seen by its own transaction at once, by others
from its commit, and not at all once rolled back; at serializable a revoke committed during a transaction is
not seen by it, at read committed it is seen by the next statement, and it never aborts a transaction by
itself. Tests: `engine_privileges_tests.sysl`.

## The server

`sh/sysl/terndb/server.sysl` is the `Server`: one `Engine` shared by every connection and one `ServerSession`
per connection, on **one thread** with non-blocking sockets and one `sysl.io.poll` poller, because the store is
single-threaded; only the syncs of the log for commits are another's (§ Commits and the log). Each turn of the
loop (`Server.turn`) waits for readiness, reads what arrived on each connection into its reassembler and hands
the arrivals to its session, then **ticks every session** at the engine clock's reading, and writes what the
sessions answered; output a socket will not take yet waits for writability. The tick is what resumes a parked statement once its holder, on another connection, has ended,
and what ends one whose `lock_timeout_ms` is spent, so a parked statement is served no later than the next
turn (`wire-protocol.md` §7.5 rules 2 and 5). `Server.run` turns every 10 ms while any request is in flight and
every second otherwise. The engine's statement time (`Engine.now`) is set from the wall clock each turn. A
connection whose transport ends has its session `lost`, which rolls back its open transactions (§5.1 rule 3)
and releases their locks; a session that asks to close is closed once its output is written. On SIGINT or
SIGTERM (`Server.signalled`) the listeners close and the socket file is removed, every session gets `Goodbye`
with the `--shutdown-grace` (default five seconds, decision Q180), a session with nothing in flight closes at
once, a request arriving later is refused with `W4001`, and what is still in flight when the grace ends is
cancelled with `details.reason = "shutdown"` (§3.4 rule 5); `serve` exits 0 once every connection is closed.
A TCP connection still deciding or still in its TLS handshake is closed at once, as a session that has not
reached `Ready` is, so no handshake finishes into a login after `Goodbye` (Q395). Closing over unread input
resets a connection, and a reset throws away the last frames and the close-notify still on their way, so a
TLS connection that has written everything shuts its sending side and lingers, discarding input, until the
peer ends its side or two seconds pass; any other socket discards what has already arrived, up to 256 KiB,
before it closes (Q395).
A second signal ends the grace at once (Q181). `serve` listens for both signals (`sysl.signal.listen`) before
the server starts and hands the listeners to `Server.stop_on`, whose poller watches their descriptors, so a
signal ends the loop's wait the moment it arrives, idle or not (Q325). The signals are read after every wait
and before anything that arrived is served.

**Transports.** The Unix-domain socket serves the protocol in full (§1.1 rule 4). TCP is direct TLS 1.3 with
ALPN `terndb` (§1.1 rule 2), through the `openssl` package driven over memory buffers (`tls.sysl`), so the
socket stays `server.sysl`'s. A TCP listener is a `TcpListen`, an address and a `TlsIdentity` together, so
plaintext TCP cannot be configured. The first octet of a connection decides it (§1.1 rule 3): a TLS record
starts the handshake, `T` is answered with `W3003` on stream 0, anything else is closed without a response.
Until its handshake finishes the connection is a probe; a ClientHello without `terndb` in ALPN is refused with
alert 120. Then it becomes a connection whose session runs `OverTls` with the 32-octet `tls-exporter` channel
binding (RFC 9266), so `scram-sha-256-plus` works; its frames are sealed into records, and it ends with a
close-notify. A probe is closed at the handshake deadline, which counts from accept, as the session's does
(`decisions.md` Q315–Q324).

**Credentials.** The server's `Authority` (`ServerCredentials`, narrowed by `CatalogAuthority`) holds one SCRAM
verifier, the bootstrap role's (`terndb`), made at start from the configured password with a salt from the
operating system's generator and 4,096 iterations; every other role fails as an unknown user does, since no
verifier is stored in the catalog. Each connection's SCRAM server nonce is 18 random octets in hex. No token
is accepted, since nothing issues one. A `peer` login needs the peer's operating-system user from the socket,
which `sysl.net` does not report yet, so `peer` fails (`W3001`).

**Configuration** is the command line, since the specs name no configuration file:

```
TERNDB_PASSWORD=… terndb serve [--socket <path>] [--listen <host:port>] [--tls-cert <path>] [--tls-key <path>]
    [--database <name>] [--password-file <path>] [--shutdown-grace <ms>] [--data <dir>]
    [--mode disk|memory] [--memory-limit <octets>] [--durability log|snapshot] [--snapshot-interval <ms>]
```

`--data` names the database's directory (`on-disk-format.md` §2): created if absent, locked (a second server on
it is `D4001`), recovered from its log before anything listens, and durable there at each commit's
`synchronous` level (Q615, Q616). Without it the database is anonymous and in memory, gone at exit (Q200).

`--mode` says how that database is kept, and the line printed at the start names it:

- **`memory`**: the whole database is in memory, and the directory holds snapshots of it with the log since the last
  (§8). `--durability` (default `log`) and `--snapshot-interval` (default 60000) are for this mode.
- **`disk`**, the mode of a new directory when none is named: the database is in the directory's page files, read as
  they are needed. Checkpoints write its changed pages back and truncate its log (§6.8, Q720), and a stop takes a last
  one, so the start after it redoes nothing. `--memory-limit`, the `memory_limit` of `c-api.md` §4.1, is how many
  octets of its pages are in memory at once: 1 GiB at 0, the default, and never under 1 MiB (Q730). Memory mode
  accepts it and ignores it. Giving `--durability` or `--snapshot-interval` is refused with `C1002` (Q718).

Without `--mode`, an existing directory opens in the mode it is in (Q717) and a new one is made on disk (Q201), a
creation that did not finish counting as new. `--durability` or `--snapshot-interval` for a new directory therefore
needs `--mode memory` beside it: without it the start is refused with `C1002`, naming that option, and makes nothing
(Q760). An existing memory-mode directory takes them with no mode named. Naming the other mode changes the
directory to it, before anything listens, and the line printed at the start says so (`disk mode, changed from memory
mode, after a clean shutdown, …`); the settings given with it are those of the mode asked for
(`durable-serve-plan.md` § A change of mode, Q750-Q755). Every refusal of the open leaves the directory as it was and
exits 1. A word other than `disk` or `memory`, no word, `--mode` given twice (Q719) or without `--data` exits 2.
`open_serve_dir` (`serve_data.sysl`) is the open; `serve_data_tests.sysl` tests it, and
`tests/acceptance/serve_mode.sh` the program, with `mode_change_sigkill.sh` for servers killed as they change the
mode.

`--socket` defaults to `terndb.sock` in the working directory (a file left there by an earlier run is
replaced); `--database` is the one database's name, default `terndb`; the password comes from
`--password-file` (its trailing whitespace dropped) or else `TERNDB_PASSWORD`, and there is no default. `--listen`
opens the TCP listener described above at `host:port` (`host` alone takes port 7365; `[v6]:port` for IPv6; a
name is resolved), and needs `--tls-cert` and `--tls-key`, the PEM certificate chain (leaf first) and its key;
the two files without `--listen` listen on `127.0.0.1:7365`. `--shutdown-grace` is the grace at SIGINT or SIGTERM,
a whole number of milliseconds, default 5000 (anything else exits 2). The connection limits it announces are
`max_frame_size` 1 MiB,
`max_in_flight` 64, `max_open_txns` 16 and `max_message_size` 16 MiB; wire 1.0 and the tree version of
`qtree.sysl`; no compression; a 10-second handshake deadline and no idle limit.

The program is `terndb serve`, in `cli/` (its own `sysl.hocon`, depending on the package by path), built with
`sysl build cli`; the same binary is the shell (`docs/design/shell.md`). Tests: `server_tests.sysl` and `server_tls_tests.sysl`, which run wire clients over a real Unix socket
and real TLS connections on TCP against a server in the same process, turning its loop by hand on a
`ManualClock`; and `tls_tests.sysl`, which drives `tls.sysl` against an OpenSSL client with no socket.

## What it does not do yet

- **`peer`** (§ The server): a `peer` login fails until a socket's peer credentials are passed to the session.

- **Reconciliation** (`ddl.md` §6.4) covers added unique keys and the guards of completed conversions only. A writer that commits after a DDL it did not
  see which added a check, not-null or referencing foreign-key constraint, a column whose default is not its fill
  (or a generated or filling column), or a foreign key referencing a table it removed or changed rows of, aborts
  with `schema_changed` instead of being reconciled. An added unique key is reconciled whatever its kind: over
  columns, partial, or over expressions, which the store evaluates as definition expressions (`store.md`).
- **`rebuild_table`** does not run (`store.md` § Jobs; below and `ddl.md` §8.11). `build_index`,
  `validate_constraint`, `convert_column` and `fill_column` do; the engine's commit runs a commit's `fill_column`
  jobs right after the store's commit answers, since they evaluate definitions as statements do. Jobs run to their end before the commit that started
  them returns (`ddl.md` §7 rule 7), so `CancelJob` finds none to cancel (`Q6003`), and `catalog.jobs` is not
  served.
- **A retype of a primary-key column** (`ddl.md` §8.5 rule 3) is a table rebuild (§8.11), which does not run: the
  column is left `converting` in its old type, and no `convert_column` job runs for it.
- **Replacement indexes** (`ddl.md` §8.5 rule 2) are not catalog objects: the store computes every secondary index
  over a converted column, unique or not, again from every row once the conversion completes, and the
  `convert_column` job checks that a unique one's converted values hold no value twice, failing with `unique_violation` if they do (`store.md` § Jobs). Since
  the job runs at the commit of its retype, only the retyping transaction ever sees the column `converting`; its
  writes then are checked against the guard by the executor, not against a `building` replacement.
- **Credentials** are the server's own `Authority`: `CatalogAuthority` narrows it to the roles the newest committed
  catalog holds with `login`, but no SCRAM verifier or token hash is stored in the database, and nothing issues a
  token yet.
- **Runtime errors name a node only where the tree the client sent was planned**: an `R…` error names the
  innermost expression whose evaluation raised it (`wire-protocol.md` §8.1 rule 2); a frame, `lag`/`lead` or
  `Limit` offset error names the offset expression; an aggregate or window call's own error (a `sum` that
  overflows) names its `Aggregate` or `Window`, since a call is no node. Each compiled expression keeps its
  pre-order index from planning, the error records it, and the engine turns it into a path (`node_paths`) only
  when the statement fails; the span then follows as for validation errors (§8.1 rule 4). An error names no
  node, and so carries no span, when it is raised in a tree the client did not send: a query that unnesting
  rewrote (any decorrelated subquery), or a view's stored query. Operator errors with no expression to blame
  (a single join's second match, a recursive CTE that does not end, a DML write of one row twice) name none.
