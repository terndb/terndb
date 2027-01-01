# The buffer pool

`sh/sysl/terndb/buffer_pool.sysl` is the page cache between the engine and page I/O (`page_io.sysl`), the first
piece of the durable store. It holds a fixed number of 16 KiB frames; a page is **fixed** into a frame under a
latch, read through its segment's `PageIo` on a miss, used, and **unfixed**. Nothing in the engine's statement path
uses it yet: the in-memory store (`store.md`) still runs on `mem_store`. Its tests are `buffer_pool_tests.sysl`
(each edge case by name) and `buffer_pool_property_tests.sysl` (a seeded model test under injected faults).

## Structure

- **Frames.** `buffer_pool(capacity, source, wal)` allocates `capacity` frames (at least one) in one buffer, and a
  **frame descriptor** beside each: the PID it holds, its pin count, whether its one fix is exclusive, whether it
  is dirty, its `rec_lsn`, and the clock's reference bit. The latch and the eviction state live in the descriptor,
  never in the page's bytes (`on-disk-format.md` §3.1). A page table maps each resident PID to its frame.
- **Segments.** A PID names its page space and page number (§2.1); `segment_of(pid)` is the key
  `space << 60 | segment`, the segment being the data page number `>> 16` or the undo page number `>> 12`, and
  `pid_slot` the page within it. The pool asks a `SegmentSource` for each segment's device the first time it needs
  it and keeps one `PageIo` per segment. `FileSegments(dir, generation)` is the source over the host's files, named
  as §2 gives: `data.<gen>/<n:08x>.tseg` and `undo.<gen>/<n:012x>.tund` (`segment_path`). It opens files that
  exist; creating a segment, and syncing its directory (§2 rule 3), belong to the code that extends the file set.
- **The log.** The pool sees the WAL only through `WalHorizon`: `durable_lsn`, and `flush_to(lsn)`, which makes the
  log durable at least that far or fails.

## Fixing and latching

- `fix(pid, mode)` answers a `PageFix` (PID, frame, mode). A hit sets the reference bit and adds a pin. A miss
  takes a victim frame (below), reads the page into it through `PageIo.read`, which checks the checksum and the PID
  (§3.1 rule 1), and enters it in the page table.
- `fix_new(pid)` is for a page being created: it takes a frame without reading, zeroes it, writes the PID into the
  header (`PageIo.write` requires the header to name the PID it is written as) and fixes it exclusively. A page
  that has been allocated but never written reads as zeros, which fail the checksum, so a new page must come
  through here and not through `fix`. A PID already resident is a contract violation.
- **Latches.** `LatchShared` admits any number of fixes; `LatchExclusive` admits one. The pool is single-threaded,
  like the store (`store.md` § Concurrency), so a conflicting request comes from the thread that holds the latch
  and would wait for ever: it **stops the program** rather than deadlocking. This covers a shared or exclusive fix
  of a page fixed exclusively, and an exclusive fix of a page fixed at all.
- `page(h)` is the page's bytes; `page_mut(h)` is for an exclusive fix only.
- `unfix(h)` hands back a fix that changed nothing. `unfix_dirty(h, lsn)` hands back an exclusive fix that applied
  the log record at `lsn`: the page's `page_lsn` becomes `lsn` (§6.5 rule 4), the frame is dirty, and `rec_lsn`
  is set if the frame was clean, so `rec_lsn` is the LSN that first dirtied the page since it was last written (a
  checkpoint's dirty page table). An LSN below the page's own is a contract violation, since LSNs only increase
  (§9 D19).
- Handing back a fix the pool does not hold stops the program: a frame past the pool, a frame now holding another
  page, a frame with no pins, or a mode the frame is not latched in. Pins are counted, not tracked per fix, so a
  second unfix of one shared fix while another shared fix of the page is live is not detected.

## Eviction

The policy is the **clock**: the spec names none, and the clock keeps the eviction state to one bit in the
descriptor. The hand sweeps the frames from where it last stopped. It passes over a fixed frame, so **a fixed page
is never evicted**. It takes a free frame at once, clears a set reference bit and moves on (a second chance), and
otherwise takes the frame. Two full sweeps that find nothing mean every frame is fixed, and the fix fails with
**`resource_exhausted` (`T1008`)** and detail `frames`: the spec has no waiting, and a single thread waiting for its
own pins would wait for ever. A refused fix reads nothing and evicts nothing.

A dirty victim is written before its frame is reused. If that write fails, or the log refuses to flush for it, the
fix fails with that error and the victim stays resident and dirty.

## Writing pages back

- **The WAL rule.** Before any page is written, the pool makes the log durable up to its `page_lsn` (§6.5 rule 1,
  §9 D5): if `durable_lsn` is below it, it calls `flush_to`. A failed flush fails the write, which is not attempted:
  the page stays dirty. A log that reports success but is still short stops the program.
- The write is made from a copy of the frame, and the copy is what `PageIo` seals with the checksum, so the frame's
  own bytes are never changed by a write (§3.1 rule 3). The same copy is where swizzled references would be
  replaced by PIDs (§3.8 rule 4).
- `flush_page(pid)` writes one page if it is resident and dirty. `flush_all()` first makes the log durable to the
  highest `page_lsn` among the dirty pages (one log flush), then writes every dirty page in frame order, then syncs.
  Flushing a page fixed exclusively stops the program: its caller is in the middle of changing it. A shared fix
  does not stop a flush.
- `sync()` syncs every segment written since its last sync, in segment-key order. A write leaves its segment owing
  a sync even when the write fails, since a device may have taken part of it.

## Errors

| what | code | details |
|---|---|---|
| a read the device failed, a segment that cannot be opened, a write that failed | `D4004` `io_error` | `errno`, `file`, and `pid` for a page |
| a page whose checksum or PID is wrong, a swizzled PID, a PID of a reserved space | `D1001` `data_corrupted` | `pid` |
| every frame fixed | `T1008` `resource_exhausted` | `frames` |

A read that fails, either way, leaves the frame free and the page not resident; the next fix of it tries again
(§9 D15). A PID that names no segment is refused before any victim is chosen.

**A failed sync is fatal** (§9 D14). From then on every I/O of the pool, on every segment and not only the one that
failed, is refused with `io_error`: a miss, an eviction that must write, a flush and a sync. A hit needs no I/O and
still succeeds, and a new page may still take a free frame; neither can reach the disk. The engine is to stop and
recover from storage.

## Swizzling

`BufferPool` does not swizzle; the page pool below does. §3.8 makes swizzling a MAY: the buffer manager *may* replace
a child reference by its frame's address. `BufferPool` never does, so every page in a frame holds PIDs and rule 4 holds trivially; a tree on top
of the pool finds its children through `fix`. Adding it later is local: the write already goes through a copy,
which is where unswizzling happens, and the descriptor already records its PID (§3.8 rule 3).

## The page pool

`PagePool` (`page_pool.sysl`) serves the trees and the undo log of a database kept on disk. Its frames are
`PageFrame`s, the ones the in-memory mode uses, so a tree reaches a pooled page exactly as an in-memory one. It never
evicts (Q675). Its tests are `page_pool_tests.sysl`, and `page_reserve_tests.sysl` for pages that cannot be made.

- `fix(pid)` reads the page from its segment on its first fix, checks it as `PageIo.read` does, and counts the fix in
  `PageFrame.fixes`. The errors are those of the table above; a page never written reads as zeros and is `D1001`,
  and one past its segment's end is `D4004`. Either leaves the page not resident.
- `fix_child(parent, c)` follows a swizzled reference with no probe of the frame table; a PID is fixed and the
  reference swizzled (§3.8 rule 2). A fix that fails leaves the PID in place.
- `fix_new(pid)` makes the page's segment hold it, logging each file change first (§2.3, Q676), and answers a zeroed
  frame.
- `make_room(pid)` is the part of `fix_new` that can fail, on its own: afterwards `has_room(pid)` holds and `fix_new`
  of the page cannot fail. Every resident page has room. A change reserves all the pages it can take before it changes
  any, so a refusal (`D4004`) leaves nothing half made (§6.3 rule 4, Q677): `PageSpace.reserve(count)` makes room for
  the next `count` pages `take` will hand out and the bitmap page of any segment they open, and `UndoSpace.reserve(n)`
  for the page a record of `n` bytes would take. In memory mode both do nothing.
- Who reserves what: `BTree.insert_in` and `update_in` the pages of their splits (`pages_for`), `btree` and
  `secondary_btree` the root, `write_chain` its chain, `UndoSpace.append_for` its page. A change made of several of
  these reserves the sum first, so the inner reservations find their room: `UndoRows.write_row` (undo record, tree,
  chains, split), `sec_change` (index tree, split, undo record), `write_catalog_diff` (every new tree). A new page
  made without a reservation stops the program (`pooled_new_frame`), as a fault of the caller's.
- `unfix(f)` hands back one fix; a frame no fix holds is left alone and answered false (Q677). `drop(pid)` removes a
  page freed or truncated away; a fixed one stops the program.
- `page_space_pooled` and `undo_space_pooled` build a data and an undo space whose frames come from a pool. A space
  keeps each frame in its own map and holds no fix on it.
- `open_page_space_pooled` opens the data space the segment files already hold: it loads each segment's bitmap page
  and nothing else (Q691). A tree loads the rest as it reaches them: `PageSpace.page_frame` finds a root by its PID and
  `PageSpace.child_frame` a child, whose reference it swizzles. Each hands its fix straight back, which the pool's
  never evicting makes safe, so no tree operation leaves a page fixed. A page that cannot be loaded fails the operation
  that reached it, is not kept, and is read again at the next use (D15, Q690); a rollback, a purge and a drop have rules
  of their own (Q696, Q697). `pool_tree_tests.sysl` runs the B+tree over all of this.
- Overflow pages and undo pages are loaded the same way (Q706). `chain_pages` finds each page of a chain through
  `PageSpace.overflow_frame`, which checks its type and owner, so a chain is resident whole before anything reads or
  frees it. `UndoSpace.page` finds an undo page; `UndoSpace.pages` has a slot for every live page, empty until the page
  is loaded. `UndoSpace.reserve` loads the lane's page as well as making room for the next.
- `open_undo_space_pooled(pool, low, end)` opens the undo space the segment files already hold. `undo_low` and the
  log's end are all its state, and it loads nothing. What a purge, a drop and a rollback do with a chain or an undo page
  they cannot read is Q707 and Q708. `pool_chain_tests.sysl` and `pool_undo_tests.sysl` test chains and undo, and
  `pool_rows_model_tests.sysl` a random run of both with failing reads against a model.
- Recovery runs over the pool (`recover_store_pooled`, `recovery_open.sysl`). `redo_frame(pid, whole)` gives redo a page
  as its segment holds it, zeros where none was written or, for an `FPI` or a `PAGE_INIT`, where it fails its checks.
  `rows_from_pool` then opens both spaces over the pool and `keep_live` drops the freed and truncated pages redo
  brought back. Child references stay PIDs until a descent swizzles them.
- `peek(pid, scratch)` reads a page to look at without making it resident. `UndoRows.free_unnamed` looks through every
  allocated page this way for those of a relation a loser created (Q711).
- Pages are written to their segments by checkpoints alone (`write_back`, below).
- A loaded frame's `crc` is 0, as every frame's is: the checksum belongs to the page as written (§3.1 rule 3).

## Checkpoints

A database kept on disk writes its pages back in fuzzy checkpoints (§6.8). `checkpoint.sysl` has the dirty page table
and the sink that fills it, `PagePool` the writes, and `DataDir` the steps: `checkpoint_begin`, `checkpoint_step(n)`,
`checkpoint_finish(stop)`, `checkpoint_end`, and `checkpoint` for all of them. Memory mode's snapshot has the same
shape, and shares the record of what was captured (`checkpoint_record`), the triggers (`SnapshotTrigger`) and the
server's call at the end of a turn (`DataDir.snapshot_tick`).

- **The dirty page table** (`DirtyPages`) maps a PID to its `rec_lsn` and to the end of the last mini-transaction that
  changed it. `page_pool` wraps the sink it is given in a `DirtySink`, which every space over the pool takes, so each
  committed mini-transaction enters its pages. `rec_lsn` is the mini-transaction's first LSN. A page that is freed or
  truncated away leaves the table with its frame (`PagePool.drop`). Redo enters every page a record names, applied or
  skipped (`RedoPages.apply`, Q715): a page already as new as the record may only read back, its write's sync having
  failed.
- **`write_back(pid, B)`** writes a page dirty since before B. It first waits for the log through the page's last
  mini-transaction, not merely past its `page_lsn`: a page holding half of a mini-transaction the log then lost could
  not be put right. The write is of a copy, unswizzled and sealed. The page leaves the dirty table and is kept in
  `unsynced` until its segment is synced.
- **`sync_segments`** syncs every segment written since its last sync, whichever checkpoint wrote it and whether or not
  the write succeeded. A failure is kept, and nothing is written or synced after it (D14).
- **A growth's sync** is made outside `sync_segments`. When it fails, the kernel may have dropped the pages a checkpoint
  wrote to the segment before it and report the checkpoint's own sync good, so those pages go back from `unsynced` to
  the dirty table with the `rec_lsn` they had (Q723), and `checkpoint_finish` looks again for pages dirty since before B
  until there are none.

### Why the order is safe

`checkpoint_begin` appends `CHECKPOINT_BEGIN` at B, sets the horizon to B, captures the counters and the active
transactions, and takes the list of dirty pages, all between two mini-transactions. The store runs on one thread, so
nothing comes between these four.

1. *Each page changed below B is on the list or clean.* A mini-transaction enters its pages as it commits, and none is
   open at B. So every change below B is in the segments once the listed pages are written and synced, and redo may
   begin at B.
2. *Each page's first record from B on is an `FPI` or a `PAGE_INIT` (D7).* Every `page_lsn` is below B when the horizon
   moves, and a mini-transaction reads the horizon as it begins, which is after the move. So a write torn by this
   checkpoint is put right from the log when `redo_lsn` is B: a page not changed since B was synced whole before
   `CONTROL` named B.
3. *A write torn while `CONTROL` still names the older `redo_lsn` R is put right too.* A dirty page was changed at or
   after R (its `rec_lsn` is not below R, or an earlier checkpoint would have written it), so its image in the log at or
   after R was made under the horizon R. A higher horizon only adds images.
4. *Changes made while the checkpoint runs need no copy.* A page is written as it is then, changes above B
   included. They are durable in the log first, redo skips them by `page_lsn`, and a page changed again later is in the
   dirty table with a `rec_lsn` above B. A snapshot copies pages because it must hold one instant; redo from B needs
   none.
5. *A page freed after B need not be written.* Until its `PAGE_FREE` or `UNDO_TRUNCATE` is durable, a crash would
   find it still in use, with changes below B that no segment has. `CHECKPOINT_END` is appended after that record and
   made durable before `CONTROL` names B, so whenever `redo_lsn` is B the page is free.
6. *Undo stays reachable.* A loser's undo records are on undo pages, which are pages like any other: those below B
   are in their segments, and `CHECKPOINT_END` holds each active transaction's newest undo address. The log can go.
7. *The log goes last.* A segment is recycled only once `CONTROL` is durable, so the slot an open finds always names a
   `redo_lsn` whose log is there.

With several threads step 1 would need mini-transactions held off for these four actions, or each mini-transaction to
compare the horizon again as it appends and to make its images over, as Postgres does.

`redo_lsn` is B rather than the lowest `rec_lsn` left in the dirty table. That can be higher, but a page changed between
B and it, and written, would then have a next change with no image in the redo range, against D7.

## Deferred

- Threads: shared latches that really wait, optimistic latching with a version word, and a concurrent page
  table. The pool is single-threaded, as the store is.
- A background writer: the server's one thread writes a checkpoint's pages, a bounded share a turn. `BufferPool` keeps a
  `rec_lsn` for each frame that nothing reads; the checkpoints are the page pool's.
- Eviction from the page pool: every page an open or a statement reaches stays in memory.
- An index whose root page cannot be read fails the open, since the open reads each root for its tree's id.