# A durable `terndb serve`

`terndb serve` (`cli/main.sysl`) serves one anonymous in-memory database: `engine(sql_catalog(), …)` builds an
`Engine` over `mem_store(catalog)`, and nothing reaches a file. An avin server using TernDB through `terndb-avin`
needs its data to survive a restart. This plan takes the server to `on-disk-format.md` (DISK) as written: the
§2 data directory, the §6 physical WAL, §6.9 recovery, §8 memory mode with `log` durability and then on-disk mode
through the buffer pool. Decisions are Q200–Q219 in `docs/decisions.md`.

## Where things stand

| piece | file | what it does | tested by | under the store? |
|---|---|---|---|---|
| table store | `store.sysl`, `undo.sysl`, `btree.sysl`, `page.sysl` | MVCC rows in §4 row format in one B+tree per table over 16 KiB in-memory frames (§8.1); old versions in the §5 undo space; PIDs from in-memory allocation bitmaps | `store_*_tests`, `undo_*_tests`, `btree_*_tests` | yes |
| page map | `page_map.sysl` | persistent radix tree PID → frame (§8.1 rule 4) | `page_map_tests`, `page_map_fuzz_tests` | yes (inside `PageSpace`) |
| catalog | `catalog*.sysl`, `catalog_mvcc.sysl` | `MemCatalog` objects and `CatalogVersions`: a heap structure, not §3.9 trees | `catalog_*_tests` | yes |
| secondary indexes | `store_index.sysl` | sorted `Buf[IxEntry]` in memory, not §4.9 trees | `store_constraint_tests`, `store_index_build_tests` | yes |
| WAL records | `wal_record.sysl` | every §6.4 kind, encode/decode/frame check | `wal_record_tests` | no |
| WAL writer/reader | `wal.sysl`, `wal_segment.sysl`, `wal_reader.sysl` | appends, mini-transactions, group commit, segments, recycling, end of log, reopen (§6.1–§6.7, §6.9 end rule) over host files or `SimWalDir` | `wal_tests`, `wal_crash_tests`, `wal_group_tests`, `wal_property_tests` | no |
| block device, page I/O | `block_device.sysl`, `page_io.sysl`, `sim_disk.sysl` | page reads/writes/syncs with checksums and PIDs, fault simulator | `block_device_tests`, `page_io_tests`, `sim_disk_*` | no |
| buffer pool | `buffer_pool.sysl` | fix/unfix, eviction, WAL-before-data via `WalHorizon`, segment files via `SegmentSource` | `buffer_pool_tests`, `buffer_pool_property_tests` | no |

## The gaps

1. **No data directory.** Nothing creates or opens §2's layout, reads or writes `CONTROL` (§2.2), takes the §2
   rule 4 lock, refuses a newer format (§7.2), deletes a stale generation (§2 rule 2) or syncs a directory after a
   create (§2 rule 3).
2. **No page change is logged.** `PageSpace`, the B+tree and the undo space change frame bytes directly. §6.3
   requires every change as one-page records grouped in mini-transactions, and no redo applier exists.
3. **The catalog is not on pages.** §3.9 puts it in `sys.*` B+trees at PIDs 1–8 whose rows are versioned by undo;
   today it is a heap structure with nothing to write or read back.
4. **Secondary indexes are not on pages** (§4.9); unique keys and indexes are in-memory sorted buffers.
5. **Commit is not durable.** No `TXN_COMMIT` is written, so nothing waits for `durable_lsn` (§6.5 rule 2,
   `isolation.md` §6).
6. **No recovery** (§6.9 analysis, redo, undo of losers with COMPENSATION records) and no rebuilding of the
   store's own state (transaction counter, horizon, `TableData`) from what was recovered.
7. **No snapshot or checkpoint** (§8.2 for memory mode, §6.8 for disk mode), so the WAL grows without bound and
   recovery replays from LSN 4,096.
8. **The buffer pool is not under the store.** On-disk mode (§8.3 promotion, D23) needs the store's trees reached
   through `fix`/`unfix`, FPIs (§6.5 rule 3) and `FILE_*` records.
9. **The server has no startup or shutdown path**: no `--data`, no clean close (`c-api.md` §4.3), no fatal-sync
   stop (D14).

No sysl capability is missing for any of this: `flock` (`File.try_lock`), `full_sync`/`sync_data`, directory sync,
`O_EXCL` creation (`open_with(…create_new())`) and CRC32C are all in sysl 0.20.0.

## Stages

Each stage is one landable item with its own tests and acceptance check. Until stage 5, `terndb serve` is
unchanged; `--data` arrives with the first stage at which a committed row survives a restart, so the server never
offers a directory that does not keep its data.

### Stage 1 — the data directory (`data_dir.sysl`)

`open_data_dir(path, create)` and `DataDir.close()`. The §2 layout for a new database: the directory (its parent
must exist), `CONTROL`, `data.0/`, `undo.0/`, `wal/` with segment 0; every create followed by a sync of its parent
(§2 rule 3). `CONTROL` encode/decode with both slots, CRC32C, newest valid slot wins (§2.2, D13). The exclusive
`flock` on `CONTROL` for the life of the open, `D4001` when held — by another process or another open in this one
(§2 rule 4, CAPI §4.2 rule 7). `create = never | if_missing | always` with `D4002`/`D4003` (CAPI §4.2 rule 2).
Refusals: `format_current` above this release's, an unknown feature flag, a page size other than 16,384 →
`D3001`; neither slot valid, or `format_min` above `format_current` → `D1001`; any I/O failure → `D4004` naming
the file. A `data.<g>`/`undo.<g>` of another generation is deleted (§2 rule 2); unknown files are left alone. The
WAL is created or reopened through `wal_create`/`wal_open` (§6.9's reopen: later segments removed, the end's
segment padded). `state` is written 1 on open and 0 on a clean close; `sequence` rises on every write.
**Tests:** an empty directory, a missing one under each create mode, an existing database under each create mode,
a reopen keeping `db_uuid` and raising `sequence`, a clean close writing `state` 0, an unclean one leaving 1, the
newer format, unknown flag, wrong page size, both slots torn, either slot torn alone (the other wins), a stale
generation deleted and an unknown file kept, two opens of one directory (`D4001`) and a reopen after the first
closes, a zero-length `CONTROL` left by a crash during creation, the WAL appended to across a reopen, and a torn
WAL tail truncated at every byte of its last record reopening at that record's start.
**Acceptance:** `sysl test . --file data_dir_tests.sysl` green; `error_registry_tests` green.

### Stage 2 — page changes as WAL records (`mtr.sysl`, `redo.sysl`)

A `Mtr` (mini-transaction) that every frame mutation of `PageSpace`, `btree.sysl` and `undo.sysl` goes through,
emitting the §6.4 page records (`PAGE_INIT`, `PAGE_ALLOC`/`PAGE_FREE` on bitmaps, `NODE_INSERT`, `NODE_DELETE`,
`NODE_PATCH`, `ROW_HEADER`, `NODE_SLOT_FLAGS`, `NODE_TRUNCATE`, `NODE_BULK`, `NODE_SET_EXTRA`, `NODE_COMPACT`,
`UNDO_APPEND`) into a `RedoSink`: the WAL, or a null sink for an anonymous database, which then pays nothing (Q205).
`redo_apply(frame, record)` applies each kind deterministically (§6.4 last paragraph) and sets `page_lsn` (§6.5
rule 4). A freed page is not reused before the commit that freed it is durable (`page.sysl` notes this; §3.7
rule 3). **Tests:** per kind, apply-equals-mutate on a page; a property test over random store workloads (inserts,
updates, deletes, splits, merges, rollbacks, savepoints) whose log replayed onto zero frames gives byte-identical
pages to the live ones (D8, D9), and replayed twice gives the same again. **Acceptance:** the property test over
80 seeds, every existing store/btree/undo suite still green with the null sink and with the WAL sink.

**The API as built** (`mtr.sysl`, `redo.sysl`), for the stages that log through it:

- `trait RedoSink`: `logging(self) -> bool` (false: no record is built, `append` is never called);
  `append(*self, recs: []const WalRecord) -> Result[WalAppended, CodecError]` (one mini-transaction, contiguous;
  the first failure is kept and every later append refused); `committed(*self, pages: []const *PageFrame)` (after a
  successful append, the stamped frames); `durable_lsn(*self) -> u64`; `failure(*self) -> Option[CodecError]`.
- Sinks: `null_sink()` (keeps nothing; `durable_lsn` is the maximum, so freed pages are reusable at once);
  `wal_sink(wal: &Wal)` (appends through `Wal.append_mtr`); `checked_sink()` (a log of its own in a simulated
  directory, flushed and recycled per mini-transaction, each record encoded, decoded and applied to a shadow page that
  must equal the live frame byte for byte, else it panics); `default_redo_sink()` (`checked_sink()` under
  `--option redo_wal=true`, else `null_sink()`), which page and undo spaces built without a sink use
  (`page_space()`; `page_space_with(sink)`, `undo_space_with(sink)` and `undo_rows_with(sink)` take one).
- `mtr(sink: &RedoSink, txn: u64) -> Mtr` (`txn` 0 for page records; undo appends carry their transaction). Every
  frame change goes through a `*self` method of `Mtr`: `init_page(p, ty, owner)` (`PAGE_INIT`, undo and bitmap
  pages); `write_node(p, owner, img: NodeImage, secondary = false)` (`PAGE_INIT`, then `NODE_BULK` when it has
  entries and `NODE_SET_EXTRA` when it has an upper child);
  `insert(p, slot, suffix, value) -> bool` (false: does not fit, nothing changed or logged); `remove(p, slot)`;
  `patch_value(p, slot, value)` (same length only; `NODE_PATCH` of the changed runs); `set_child(p, c, r)`;
  `set_row_header(p, slot, txn, undo, flags)`; `set_slot_flags(p, slot, flags)`;
  `truncate(p, from, upper: Buf[u8], extra)`; `bulk(p, entries: []const BtEntry)`; `set_extra(p, extra)`;
  `compact(p)`; `undo_append(p, offset, bytes)`; `allocate(space: *PageSpace) -> u64` and
  `free(space: *PageSpace, pid)` (`PAGE_ALLOC`/`PAGE_FREE` on the bitmap, `PAGE_INIT` of a new segment's bitmap);
  `commit()` (appends the records as one mini-transaction, stamps each surviving page's `page_lsn` with its last
  record's LSN, and holds the pages it freed as `FreedPage(pid, lsn)` until `durable_lsn` passes them; a failed
  append leaves the frames changed and unstamped, the failure kept in the sink).
- `redo.sysl`: `redo_apply(p: *PageFrame, rec: WalRecord) -> Result[bool, CodecError]` (`Ok(false)` when
  `page_lsn >= rec.lsn` already, otherwise applies and stamps); `redo_pages() -> &RedoPages` (zero frames on demand;
  `apply(rec)`, `frame(pid)`); `page_image(p) -> Buf[u8]` (the page as written out, child references as PIDs);
  `page_difference(a, b) -> Option[string]`.

**The WAL-sink acceptance run:** `sysl test . --option redo_wal=true --file btree_tests --file btree_model_tests
--file btree_fuzz_tests --file undo_tests --file undo_leaf_tests --file undo_lock_tests --file undo_model_tests
--file store_tests` and every other `store_*_tests` file.

### Stage 3 — the catalog on pages (`catalog_pages.sysl`)

The catalog as §3.9's `sys.*` trees at PIDs 1–8, rows in the §4 row format versioned by undo like any table, so
DDL is transactional on disk exactly as it is in memory. A DDL commit writes its changed objects, columns, names,
dependencies, grants, jobs and sequence state as row writes of the same transaction; `sys.sequence_state` is
written outside versioning (`ddl.md` §2.7 rules 5–6). `CatalogVersions` is rebuilt from the trees at open: the
newest committed catalog plus the versions a recovered snapshot can see (none at open). The initial catalog of a
new database (`sql_catalog()`, with the `terndb` superuser role, CAPI §4.2 rule 2) is the first committed
transaction (Q215). **Tests:** a round trip of every catalog object kind in the existing catalog corpora, old
schema versions kept while rows carry them (§3.9), a rolled-back DDL leaving the trees as they were, oids never
reused across a reopen (D19). **Acceptance:** round-trip suites green; DDL suites green with the trees under them.

### Stage 4 — secondary indexes on pages

Unique keys and secondary indexes as §4.9 B+trees with SECONDARY undo records and delete marks, replacing the
sorted buffers (`store.md` § Deferred), their page changes logged through stage 2. **Tests:** the constraint and
index-build suites, plus index trees checked by D22 after random workloads. **Acceptance:** those suites green
with the buffers gone.

### Stage 5 — durable commit and recovery in memory mode; `terndb serve --data`

Memory mode with `log` durability (§8.1). Commit appends `TXN_COMMIT` (commit time, last undo, commit sequence,
the `CATALOG` flag) and, at `synchronous = on`, waits for `durable_lsn` past it before answering (§6.7 rule 2,
`isolation.md` §6, Q202); `off` answers once published. Rollback writes COMPENSATION records and `TXN_ABORT`
(§6.10).
**Built:** the commit and rollback records. `Store.commit(t, sync)` appends `TXN_COMMIT` through `UndoRows.commit`
(or `commit_at`, for a transaction with an empty write set, Q450) and waits through `RedoSink.wait_durable` at every
level but `off`; a log that fails answers as Q452 says. `UndoRows.abort` and `rollback_to` set each step on the sink
with `RedoSink.compensate` (a `Compensation`), and `abort` appends `TXN_ABORT` for a transaction that wrote undo
records.
**Built:** open in memory mode. `recover_store` (`recovery_open.sysl`) runs §6.9 over a log: analysis from
`redo_lsn`, seeded by a `CHECKPOINT_END`; redo onto zero pages; a log holding no database opens as a new one;
otherwise `rows_from_pages` rebuilds the data and undo spaces and the transaction table (Q537),
`open_store_attached` reads the catalog back and attaches every tree, `recovery_undo` frees the relations losers
created (Q538) and undoes the rest of their writes (Q534), and the indexes are synced and cut `build_index` jobs
resumed (Q536). `recovery_open_tests.sysl` covers committed rows after a reopen, losers' rows and DDL gone with
their pages freed and handed out again, counters never lowered, two reopens in a row, a clean shutdown, an empty
log, a checkpoint begun and never ended, and a commit lost before its flush.
**Built:** `serve --data`. `terndb serve --data <dir>` opens the directory (creating it when new) through
`serve_engine`, which recovers the log and flushes what recovery wrote before serving (Q615); without `--data` the
server stays the anonymous in-memory one (Q200, Q201). Each transaction commits at its session's `synchronous`
(Q616), and a read-only commit waits for a sequence reservation it drew (Q618). Open loads the current snapshot
generation's frames before redo (stage 6, Q622). `serve_data_tests.sysl` covers
a committed INSERT surviving a restart and a clean shutdown; uncommitted and rolled-back transactions gone after
one; a crash mid-commit simulated by truncating the WAL at every byte boundary of the last record (the commit
present only when its record is whole); DDL and an empty database surviving a restart; sequences never repeating a
value; a second server on the same directory refused; `on` commits surviving a crash and `off` ones allowed to be
lost; a crash during recovery's undo recovering again to the same state (D9); and the D-invariants of §9 that
apply, under `SimWalDir` crashes at every flush point.
**Built:** the two-process acceptance check, `tests/acceptance/serve_data_sigkill.sh <terndb binary> [scratch
dir]`: a real `terndb serve --data` killed with SIGKILL after an acknowledged commit serves the row on restart; a
transaction left open over the PostgreSQL listener (psql) at the kill is gone after it; and a second server on the
directory while the first runs is refused.

### Stage 6 — snapshots as checkpoints

§8.2 generations: barrier, copy-on-write by epoch, stream every allocated page into `data.<g+1>`/`undo.<g+1>`,
seal with `CHECKPOINT_END`, CONTROL, then delete the old generation and recycle WAL below `snapshot_lsn`. Taken
every `snapshot_interval_ms` (60 s) or after 1 GiB of WAL, and on close (Q209). Undo truncation and the purge
horizon logged (`UNDO_TRUNCATE`, `PURGE_HORIZON`). **Tests:** a crash at each step of a snapshot recovers from the
previous one (D24); recovery after a snapshot replays only what followed it; WAL below the bound is recycled.
**Built:** the snapshot and the open over it. `DataDir.snapshot()` (`data_dir.sysl`) records the active-transaction
table, writes the bitmaps and every allocated data and undo page, unswizzled and checksummed, into
`data.<g+1>`/`undo.<g+1>`, syncs them, appends and flushes `CHECKPOINT_END`, writes CONTROL, deletes the other
generations and recycles WAL below the snapshot (Q619). A snapshot takes a brief barrier and then runs stepwise,
copy-on-write by epoch, so writes happen between steps (Q650): `DataDir.snapshot_begin`, `snapshot_step(n)`,
`snapshot_finish(stop)` and `snapshot_end()`, with `CowSink` (`snapshot_cow.sysl`) copying a page before its first
change (Q651–Q653). `redo_lsn` and `snapshot_lsn` are the barrier's WAL end, `checkpoint_lsn` is the
`CHECKPOINT_END` record, and WAL is recycled below the barrier (Q654); pages go out in map order, each to its own
slot (Q624). A clean close snapshots (Q209). Open loads the generation
into frames (`load_generation`, `snapshot.sysl`) and `recover_store_over` redoes only from the snapshot (Q622).
`snapshot_tests.sysl` covers the next generation written and the old one deleted; recovery replaying nothing from
before a snapshot and only what followed it; writes after a snapshot surviving a crash; WAL recycled below it; two
snapshots in a row; an empty database; a transaction open at the snapshot rolled back after a crash; a stale
generation deleted at open; a clean close leaving nothing to redo; and a crash after each step
(`snapshot_until`, abandoning the store on a real directory, Q623): half the pages written, the generation written,
the seal, CONTROL, the deletion. `tests/acceptance/serve_data_sigkill.sh` also stops a real server with SIGTERM and
checks the row is served after the restart.
**Built:** the triggers and the `snapshot` durability mode. `SnapshotTrigger` (`snapshot_trigger.sysl`) makes a
snapshot due every `snapshot_interval_ms` (60 s; 0: no timer) if the WAL grew or a transaction committed since the
last (Q642, Q643), and after 1 GiB of WAL since the last whatever the interval (Q641); any snapshot and the open
restart both. `DataDir.snapshot_tick` takes a due one; the server calls it at the end of each turn
(`Server.snapshots_of`), the Q620 barrier, and an open transaction does not delay it (Q644). Under `snapshot`
durability (`DataDir.durability`, `serve --durability snapshot`) recovery's records are flushed and nothing after
is logged (`UndoRows.log_into`), each snapshot writes the durability into CONTROL, and a crash keeps exactly the
last snapshot (Q640). `serve --snapshot-interval <ms>` sets the interval. `snapshot_trigger_tests.sysl` covers the
interval at and just before its end, no snapshot of an unchanged database, the interval restarted by an explicit,
a size and a close-and-open snapshot, the WAL threshold exactly at, one octet under and over (1 GiB on the trigger,
an insert's size on a directory), an interval of 0, a snapshot due with a transaction open, and `snapshot`
durability logging no commit, losing exactly the commits after the last snapshot, keeping each snapshot's, rolling
back a transaction open at the snapshot, keeping everything over a clean close, and switching to and from `log`.
A due snapshot runs stepwise across turns (Q665–Q667): the tick that finds it due begins it and streams
`step_pages` pages (256), each later turn streams the next 256 with writes landing in the WAL between them, the
turn that leaves none finishes it, and no second begins while one runs; the triggers restart at the barrier
(Q666). A failed begin, step or finish ends it and goes to `Server.data_failure`; a clean close gives a running one
up for a last one of its own (Q774). `snapshot_trigger_tests.sysl` also covers a snapshot spanning several ticks with
writes between them that survive a crash mid-snapshot, the step bound per tick, no second snapshot begun while one
runs, and an unwritable directory failing the tick, stopping the server and leaving `data_failure`.
Undo truncation and the purge horizon are logged: `UndoSpace.truncate_to` appends `UNDO_TRUNCATE` before it drops
a page, only when `undo_low` advances (Q645); purge appends `PURGE_HORIZON` when a round's horizon passes the last
one, and `CHECKPOINT_END` carries it as `purge_horizon` (Q646). Analysis keeps the largest of each, a lower record
ignored (Q648); the rebuilt undo space raises `undo_low` to it, drops the pages below, never lowers the high-water
mark, and purge's horizon comes back (Q647; past the end is `D1001`, Q649). `undo_truncate_log_tests.sysl` covers
the codec at 0 and the largest values, analysis over several records, lower ones and the checkpoint's, the order
and values logged, truncation of nothing, below `undo_low` and of the whole log, a loser holding `undo_low` back,
recovery with the pages redo rebuilt dropped again, a crash before the record was durable, deleted rows staying
purged, snapshots after truncation (with an empty undo space, writes after, and a loser), and a property test
against the state before the crash.
**Built:** torn page writes inside a snapshot step. `DataDir.snap_sim` puts a snapshot's segment files on simulated
disks (`SimSnapDisks`, `snapshot.sysl`) that tear a chosen page write or crash at a chosen sync; what the crash left
on the media is written back to the real files and the directory is opened again (Q683). `snapshot_torn_tests.sysl`
covers a tear at the first, a middle and the last page of a step and of the snapshot, in an undo page, with no
sector and every sector written; a tear after writes between steps, with commits after it, with a transaction open
across it, in a database's first snapshot, in two snapshots in a row and under `snapshot` durability; a crash and a
failed sync at the first and the last segment sync; a crash at the seal with the generation on disk; a torn
`CONTROL` write; a complete snapshot leaving nothing unsynced; a torn page in the live generation refused by the
open; and a property test of random writes and steps with a fault at a random point. A torn `CHECKPOINT_END` is a
torn WAL tail: the log ends before it and `CONTROL` still names the previous generation, as `wal_tests.sysl`
(`a_torn_final_record_is_not_read`), `wal_crash_tests.sysl` and
`a_crash_at_the_seal_with_the_generation_on_disk_recovers_the_previous_generation` cover.

### Stage 7 — on-disk mode through the buffer pool

Six slices, each landable with its tests:
1. **FPIs.** A mini-transaction's first change to a page whose `page_lsn` is below the sink's `fpi_horizon` logs an
   `FPI` of the page first (§6.5 rule 3, D7, Q655); the horizon is 0 in memory mode. **Tests:** the image exactly on
   the first change and not the second, the boundary LSNs, a new horizon, `PAGE_INIT` pages, refused changes, inner
   nodes imaged with PIDs, a torn page rebuilt from the image.
2. **Pool-backed page space.** Pool frames are `PageFrame`s; the data and undo spaces reach pages through
   `fix`/`unfix`, with no limit until the eviction of item 5, swizzling a child reference on fix (`buffer.md` § Swizzling);
   `FILE_CREATE`/`FILE_EXTEND` when allocation opens a segment. **Tests:** empty database, one page, splits and
   merges through the pool, fix of an unloaded page, fix/unfix balance.
3. **`--mode disk|memory`.** The disk-mode open reads CONTROL, redoes over the pool and sets the horizon; `--data`
   opens a directory in its own mode (Q717) and makes a new one on disk (Q201).
   **Tests:** every stage-5 restart test in both modes.
4. **The fuzzy checkpoint** of §6.8: the dirty page table from `rec_lsn`, `redo_lsn` its minimum, the horizon moved.
   **Tests:** a crash at each checkpoint step; redo starting at `redo_lsn`.
5. **Eviction.** Unswizzling on evict, WAL-before-data (D5). **Tests:** a pool far smaller than the data; torn page
   writes restored from FPIs (D11).
6. **Promotion both ways** (§8.3, D23). **Tests:** memory to disk and back, each followed by a restart.

**Built:** slice 1. `Mtr.before` (`mtr.sysl`) logs the image; `RedoSink.fpi_horizon`/`set_fpi_horizon` carry the
horizon (Q655). `fpi_tests.sysl` covers the cases above.

Slice 2 is built in pieces, each landing with its tests:
- **a. Segment files and the redo of `FILE_CREATE`/`FILE_EXTEND`** (built). `SegmentFiles` (`segment_files.sysl`)
  creates a segment, says whether one exists and opens it, over the host's files (`FileSegments`) or simulated
  disks (`SimSegments`); `segment_grow` extends a segment with zeros and syncs it; `redo_file_record` applies a
  file record idempotently (Q660–Q662). `segment_files_tests.sysl` covers it.
- **b. Logging them at run time** (built). `log_and_create_segment` and `log_and_grow_segment` (`segment_files.sysl`)
  append `FILE_CREATE`/`FILE_EXTEND` through a `RedoSink`, wait until it is durable, then change the file; an
  existing segment or one long enough logs nothing (Q670–Q672). Recovery's redo (`recovery_redo`,
  `recovery_redo_records`, `recover_store_over`) applies file records through `redo_file_record` in log order
  among the page records onto the given `SegmentFiles` (Q673). `PagePool.fix_new` calls them when a new page needs
  room. `segment_logging_tests.sysl` covers it.
- **c. Pool frames behind the page space** (built). `PagePool` (`page_pool.sysl`, `buffer.md` § The page pool) holds
  `PageFrame`s with a fix count (Q675): `fix`, `unfix`, `fix_child` swizzling a child reference on
  fix, `fix_new` creating and growing the page's segment through piece b (Q676), `drop` (Q677). `page_space_pooled`
  and `undo_space_pooled` take every frame of the data and undo spaces from it. A page that cannot be made refuses the
  change that needs it before it begins (Q677). `page_pool_tests.sysl` and `page_reserve_tests.sysl` cover it.
- **d. Trees through the pool** (built, and so slice 2). `open_page_space_pooled` opens the data space of existing
  segments, and a descent loads the root and each child it reaches (`PageSpace.page_frame`, `child_frame`, Q690,
  Q691). `pool_tree_tests.sysl` covers the empty tree, one page, splits and merges at every level, scans both ways,
  trees read back from their segments, fix/unfix balance, and a randomized run against a model and memory mode.
  A page that cannot be loaded fails the operation that reached it, with nothing changed (D15, Q690); what a rollback,
  a purge and a drop do is Q696 and Q697 (`page_load_rows_tests.sysl`). Overflow chains and undo pages are loaded on
  demand too, and `open_undo_space_pooled` opens the undo space of existing segments (Q706–Q708,
  `pool_chain_tests.sysl`, `pool_undo_tests.sysl`, `pool_rows_model_tests.sysl`).

Slice 3 (built): `open_data_dir_over` takes the mode, or finds it (Q717), and a directory in
`ControlModeDisk` is created, recovered, served and closed through the pool (`DataDir.recover`,
`recover_store_pooled`). `disk_recovery_tests.sysl` recovers each history in both modes and compares every page;
`data_dir_disk_tests.sysl` runs the directory. `terndb serve --data <dir> --mode disk|memory` opens it through
`open_serve_dir` (`serve_data.sysl`), which makes a new directory in `NewDatabaseMode`, on disk, when no mode is named
(Q201), and refuses a memory-mode setting for a database on disk (Q718, Q760). The restart tests
of `serve_data_tests.sysl`, `serve_stop_tests.sysl`, `server_tests.sysl` and `data_dir_tests.sysl` run in both modes, as do
those of a failed commit in `data_dir_sync_failure_tests.sysl`; the ones about snapshots and generations are for memory
mode alone. `tests/acceptance/serve_mode.sh` tests the option on the program, and `serve_data_sigkill.sh` takes the
mode to run in. The C ABI opens a directory by the same rules (`open_serve_dir`), on the database's engine thread, which
takes its snapshots and checkpoints between requests (`capi/capi_dir.sysl`, Q742-Q747); `tests/capi/driver.c` runs it in
both modes.

Slice 4 is built (`buffer.md` § Checkpoints, which has the argument for its order): `DataDir.checkpoint_begin`, `_step`,
`_finish` and `_end` over `PagePool.write_back` and `sync_segments`, with the dirty page table of `checkpoint.sysl`. It
runs on the snapshot's triggers, a share a turn (Q720), and a clean close takes a last one and writes `state` 0 (Q710,
Q722). `checkpoint_tests.sysl` covers the steps, writers, drops, growth and open transactions beside a checkpoint,
truncation, the close and the triggers; `checkpoint_fault_tests.sysl` a crash at every I/O on every device, every page
torn, failed writes and syncs, and a random run against a model and memory mode.

Slice 5 is built (`buffer.md` § Eviction from the page pool, which has the argument for what keeps a page resident and
for the order of its writes): `PagePool` takes a limit, `DataDir.memory_limit` (Q730), and evicts with a clock.
`pool_evict_tests.sysl` covers the pool, trees, cursors, chains, undo, the smallest pool, failures and every step of a
checkpoint; `pool_evict_model_tests.sysl` a crash at every I/O, torn writes, and a random run with a tiny pool, crashes
and checkpoints against a model and memory mode.

Slice 6 is built: § A change of mode.

The outcomes of ended transactions are kept in status files (`on-disk-format.md` §2.4, Q770-Q773), which
`txn_status.sysl` writes at the end of each checkpoint and snapshot. `txn_status_tests.sysl` covers the files alone over
a simulated directory, and a database in each mode and at each durability: closes, crashes, changes of mode, a fault at
every I/O of a checkpoint, a snapshot and a close, and 24 hours on a clock the test sets.

#### A change of mode

An open that names the other mode than `CONTROL`'s changes the directory in `DataDir.recover` (`to_disk`, `to_memory`;
the pages are read and copied by `mode_switch.sysl`), which the server and the library both reach through
`open_serve_dir`. The spec has the steps (§8.3); this is why D23 holds at each.

**When the mode changes.** At the one write of `CONTROL` that names the new mode. A slot is written whole or not at all
(§2.2), so an open finds the directory before that write or after it, and never between.

**To disk.** Let `CONTROL` name generation g and redo from R.

- *Before the write, whatever has been done is invisible or harmless.* The copies are in generation g + 1, which an
  open deletes, since `CONTROL` names g. Generation g is only read. The log has grown by what recovery and the
  checkpoint appended: compensations and aborts of the losers, page images, `FILE_*` and `CHECKPOINT_*` records. To an
  open in memory mode this is a log that goes on from R: an `FPI` holds the page as redo has it at that point,
  compensations are what its own undo would write, `FILE_*` records change nothing there, and a checkpoint counts
  only when `CONTROL` names it. A loser is rolled back in the log or not at all, and an undo cut short goes on
  from where its compensations end (§6.9).
- *A second attempt meets the log of the first.* It copies g again and redoes from the same R, so each `FILE_EXTEND`
  finds the segment as the first attempt had it, and redo by `page_lsn` does the rest.
- *At the write, generation g + 1 is whole and synced and its `CHECKPOINT_END` durable*, with nothing owed below its
  `redo_lsn` B. From here it is a database on disk that has just been checkpointed (`buffer.md` § Checkpoints).
- *After it, a page written in place can be torn, and its image is in the log.* The horizon is B, so the first change
  of each page after B logs an `FPI`, and no redo begins below B. This is why the copies are needed: writing g's own
  pages would need an image for each, and the memory-mode log between R and B has none.
- *Generation g is deleted and the log below B recycled only after the write is durable*, when no slot an open can
  choose names them (Q705).

**To memory mode.** The directory is recovered and checkpointed on disk, so `CONTROL` (mode on disk) names generation g
and redo from B, with every page in use in g as of B, whole.

- *Before the write* the pages have only been read. Opening the store over them may log, and an open on disk may have to
  redo that, so its first change of a page after B logs the image, as on disk.
- *At the write* the mode becomes memory, and g and B stay. Memory mode loads the pages in use of g and redoes from B:
  the same pages and the same log an open on disk would have begun with.
- *After it* g is never written (D24), so no image is needed, and the horizon is 0. The first snapshot makes g + 1, and
  deletes g once `CONTROL` names g + 1, like any other.

**Which pages are in use.** A segment that was worked on in place keeps what a generation written by a snapshot never
holds: freed pages, and undo below `undo_low`. Either may be torn, since neither is owed to a checkpoint. The bitmaps
and the checkpoint's undo bounds say which pages count (`live_pages`), and the others are not looked at.

**What can fail.** A failure before the write lets the directory go in its old mode, and deletes the copies. A failure
of the write itself may leave either, so both generations are kept: the next open reads `CONTROL`, and deletes the one
it does not name. A failure after it (deleting g, recycling the log) is an error of an open whose mode has changed.
A database that does not fit in memory is refused memory mode (Q753).

`mode_switch_tests.sysl` takes each kind of database both ways, with restarts, clean and crashed endings, damaged pages
that are not in use, the memory check and a directory that cannot be written. `mode_switch_fault_tests.sysl` has a fault
at every I/O of every device (`SimFuse`) in each change and in the first checkpoint and the first snapshot after it, and
a random run that changes modes between writes, captures, faults and crashes, against a model.
`tests/acceptance/mode_change_sigkill.sh` kills real servers as they change it, and `tests/capi/driver.c`
(`dir_mode_change`, `dir_sigkill_mode_change`) does the same to the library.

### Stage 8 — startup, shutdown and failure in the server

SIGINT/SIGTERM close every session (`T1007`, reason `shutdown`), take the final snapshot or checkpoint, write
`state` 0 and release the lock (CAPI §4.3); a second signal exits at once, which recovery makes safe (Q210). A
failed sync stops the server: the commit it covered answers `T2001` and commits after it `D4004` (Q452), nothing
is retried, the process exits non-zero (D14, Q217). Startup prints the directory, mode, recovered LSN range and time taken. **Tests:** the server-level
suite (`server_tests.sysl`) over a data directory, a sync failure injected through `SimWalDir`, a clean stop
followed by an open that runs no redo.
**Built:** the stop and the start of `terndb serve --data`. `finish_serving` (`serve_data.sysl`) ends the process
once `Server.run` has answered: after one signal it releases the server's signal handlers
(`Server.release_signals`), so a signal during the close ends the process at once, then closes the directory
cleanly (final snapshot, `state` 0, the lock released) and exits 0, or 1 with the close's error and `state` left
as a crash would leave it. A second signal, during the grace or after `run`, abandons the directory with no final
snapshot and exits 1 (Q635). A failed append or sync of the log stops the server at once with no grace: the
failing commit answers `T2001`, other commits in that turn `D4004`, sessions close with reason `shutdown` and
nothing is retried; `finish_serving` abandons the directory and exits 1 (Q636, `Server.log_failure`,
`stop_count`). `startup_line` prints the directory, mode, how the open found it, the recovered LSN range with what
was redone and rolled back, and the milliseconds taken (Q637). `cli/main.sysl` prints that line and ends through
`finish_serving`. `serve_stop_tests.sysl` covers one signal closing cleanly with an open after it that redoes
nothing, on an empty database too; a transaction open at the signal rolled back; a commit racing the signal
durable exactly when it answered `committed`; a second signal and a late one after `run` leaving the directory to
recovery; the handlers released after finishing; a failed sync answering the commit `T2001`, later commits
`D4004`, none retried, the server stopped without a signal and the process exiting 1 without the final snapshot;
a failed log during the grace; a final snapshot that fails (the directory refusing new entries) exiting 1 without
`state` 0, with and without data; and each form of the startup line.
**Built:** the server-level suite. `server_tests.sysl` runs its login, query, lock-wait, lock-timeout and
dropped-connection cases over both an in-memory store and a data directory (`SvStore`); over a data directory
each ends by letting go of it as a crash would (`DataDir.abandon`), opening it again and comparing the doctors'
rows with what the server held. Cases over a data directory alone crash and reopen it: a commit survives, the
reopened directory serves it and keeps a later commit through a second crash; a rolled-back transaction and one
open at the crash are absent; interleaved sessions recover exactly what committed; an open transaction's writes
that another session's commit made durable are undone, and a second crash changes nothing; a committed delete
stays and an uncommitted one is undone; a rollback to a savepoint holds whether the transaction then commits or
is open at the crash; a statement that fails part way, and one parked on a lock, are not applied. The plaintext
TCP case runs in memory only, since it reads nothing from the store.
**Built:** a failed sync over a data directory. `open_data_dir_over` runs a `DataDir` with its log in a given
`WalDir`, and the tests give it a `SimWalDir` whose sync fails at a chosen moment (Q693). A failure met by a
snapshot's seal is the log's failure for every commit and for the server, which then stops with no grace; a failure
during a signal's grace ends the grace; and `DataDir.close` and `snapshot_begin` write nothing on a failed log
(Q694). `data_dir_sync_failure_tests.sysl` fails the sync of a commit, of one spanning many blocks, of a new
segment, of a snapshot's seal, of the clean close, of creation, of the open and of recovery, with none, all or some
of what it covered kept, and reopens after a crash: every acknowledged commit is there, the unknown one whole or
absent, the refused ones absent, and the database goes on through a commit, a snapshot and another crash. A flush
cut short can end the log between an undo record and its row change, which recovery's undo passes over (Q695).
`serve_stop_tests.sysl` fails syncs through the server and `finish_serving`.
**To build:** the final checkpoint of disk mode, with stage 7.

## Open design questions (answered in `docs/decisions.md`)

| Id | Question | Recommended answer |
|---|---|---|
| Q200 | What does `terndb serve` do without `--data`? | The anonymous in-memory database, as today (memory mode, `durability = none`, CAPI §4.2 rule 3). |
| Q201 | Which mode does `--data` open? | `disk` for a new directory, as CAPI §4.1, and an existing one in its own mode, with `--mode` to choose. |
| Q202 | The fsync policy | `synchronous = on` waits for the commit record to be durable through group commit; `off` answers once published; the sync is `F_FULLFSYNC` on macOS and `fdatasync` elsewhere, as `block_device.sysl` already does. |
| Q203 | How is a new database created without a race? | `CONTROL` is opened create-if-missing without truncation and locked before it is read; a zero-length `CONTROL` under the lock is a creation that never finished and is created again. |
| Q204 | What does a new database's directory hold? | `CONTROL`, empty `data.0/` and `undo.0/`, and `wal/` with segment 0: generation 0 is an empty image. |
| Q205 | Who pays for logging in an anonymous database? | Nobody: the mini-transaction writes into a null sink. |
| Q206 | Secondary indexes before durable restart? | §4.9 trees land first (stage 4); no rebuild-at-open interim. |
| Q207 | How are recovery's losers undone? | With the store's own rollback over `UndoRows`, emitting COMPENSATION records, not a second undo path. |
| Q208 | Where do the store's counters come from after a restart? | `CHECKPOINT_END` and CONTROL as lower bounds, raised by analysis over every value seen (D19). |
| Q209 | When is a snapshot taken? | Every `snapshot_interval_ms` (60 s), after 1 GiB of WAL since the last, and on close. |
| Q210 | How does `serve` stop? | First signal: clean close with a final snapshot or checkpoint; second: immediate exit. |
| Q211 | When does recovery run? | Memory mode always loads the generation and replays from `redo_lsn` (empty after a clean close); disk mode runs §6.9 when `state` ≠ 0. |
| Q212 | What does creation write in `CONTROL`? | Slot 0 with `sequence` 1 and slot 1 all zeros, so exactly one slot is valid. |
| Q213 | Where does `db_uuid` come from? | 16 random octets from the operating system (`random_octets`). |
| Q214 | Is the WAL segment size configurable? | No: 64 MiB, the format's. Only tests pass a smaller one, through the internal open. |
| Q215 | What is a new database's catalog? | `sql_catalog()`'s, the one the anonymous server starts from, with the `terndb` superuser role, committed as the first transaction. |
| Q216 | What does open do with files it does not know? | Leaves them; deletes only a `data.<g>`/`undo.<g>` of another generation, then syncs the directory. |
| Q217 | What does the server do when a sync fails? | Stops: the commit the sync covered answers `T2001`, later ones `D4004` (Q452), nothing is retried, exit non-zero; the next start recovers. |
| Q218 | Does `--data` create missing parents? | No. It creates the directory itself (`create = if_missing`); a missing parent is `D4004`. `--create never|if_missing|always` mirrors CAPI. |
| Q219 | Which `CONTROL` contents refuse an open, with which code? | `format_current` above this release's, an unknown feature-flag bit, or a page size other than 16,384: `D3001`. Neither slot valid, or `format_min` above `format_current`: `D1001`. |
