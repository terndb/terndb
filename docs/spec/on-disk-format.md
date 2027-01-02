# TernDB on-disk format

**Status: normative.** This document defines every byte TernDB writes to stable storage: the data and undo
segments, the write-ahead log, the control file and the memory-mode snapshot. Code follows this spec, and a change
to the format changes this spec in the same commit.

The key words MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are used as in RFC 2119. Every MUST is meant to be
checkable, either by a reader of the bytes or by the deterministic simulation that §9 describes.

Visibility rules (which version a snapshot sees, lock conflicts, isolation levels) belong to `isolation.md`. This
document defines only the stored fields those rules read.

---

## 1. Conventions

1. All multi-byte integers in page headers, slots, row values, undo records, WAL records and the control file are
   **little-endian**. Key bytes are the one exception: they use the order-preserving encoding of §4.6.
2. `uN` is an unsigned N-bit integer and `iN` is a two's-complement N-bit integer. Fields are packed with no implicit
   alignment padding. Every offset in a table is a byte offset from the start of the enclosing structure.
3. **Reserved** fields MUST be written as zero, and a reader MUST ignore them. A later format version may assign
   them, and the assignment then bumps the format version (§7).
4. **CRC32C** is the Castagnoli polynomial (0x1EDC6F41, reflected), with an initial value of 0xFFFFFFFF and a final
   XOR of 0xFFFFFFFF. "CRC over [a, b)" means the CRC of exactly those bytes.
5. The **page size** is 16,384 bytes (16 KiB) and is fixed for the life of a database. The **I/O block** is 4,096
   bytes. Every write the engine issues is a whole multiple of 4,096 bytes at an offset that is a multiple of 4,096.
6. The storage device is assumed to make a single aligned 4 KiB block write atomic and **nothing larger**. A 16 KiB
   page write MAY therefore tear at any 4 KiB boundary, and a multi-block WAL write MAY persist any subset of its
   blocks.
7. "Durable" means written and covered by a successful sync. On Linux the sync is `fdatasync` (or `O_DSYNC` writes);
   on macOS it MUST be `fcntl(F_FULLFSYNC)`, because plain `fsync` there does not flush the drive cache.
8. A value of 0 in any LSN, page id, undo address or transaction id field means "none".
9. The errors this document raises are the `D` codes of `errors.md` §6, cited here by name.

---

## 2. The file set

A database is a directory. Its contents:

```
<db>/
  CONTROL                               the control file (§2.2)
  data.<gen>/                           data space, generation <gen> (§2.3)
    00000000.tseg  00000001.tseg  …     data segments, 1 GiB each
  undo.<gen>/                           undo space, same generation
    000000000000.tund  …                undo segments, 64 MiB each
  wal/
    <timeline>-<first lsn>.twal  …      WAL segments, 64 MiB each (§6.6)
    <timeline>.thist  …                 timeline history files (`replication.md` §1.2)
  status/
    <number>.tstat  …                   the outcomes of ended transactions (§2.4)
  archive/                              optional: WAL kept for backup and PITR
  slots/                                replication slots (`replication.md` §5.8)
    <name>.tslot  …
```

1. File names are lowercase hexadecimal, zero-padded to the widths shown: data segment number 8 digits, undo
   segment number 12 digits, WAL timeline 8 digits, WAL first-LSN 16 digits and status file number 12 digits.
2. A file not named here MUST be ignored on open, with one exception: a `data.<g>` or `undo.<g>` directory whose
   generation is not the one in CONTROL is garbage from an interrupted snapshot (§8.2) or change of mode (§8.3) and
   MUST be deleted on open.
   `<g>` is lowercase hexadecimal; a name that does not parse as one (`data.x`, `data.0.bak`) is not a generation.
3. Every create, rename or delete of a file MUST be followed by a sync of its parent directory before the change is
   relied on.
4. Only one process may open a database read-write. It MUST hold an exclusive advisory lock (`flock`) on `CONTROL`
   for as long as it is open. The lock is taken before any byte of `CONTROL` is read: an opener opens `CONTROL`,
   creating it when missing but never truncating it, and takes the lock without waiting (a held lock is
   `database_locked`). A zero-length `CONTROL` under the lock is a creation that did not finish, and the opener
   creates the database again.
5. A new database is created as generation 0: `CONTROL`, empty `data.0/` and `undo.0/`, and `wal/` holding its
   first segment.

### 2.1 Page ids and the two page spaces

A **page id** (PID) is a `u64`:

| bits  | meaning |
|-------|---------|
| 63    | swizzle tag. It MUST be 0 in every stored byte (§3.8) |
| 62–60 | space: 0 = data, 1 = undo, 2–7 reserved |
| 59–0  | page number within the space |

The data page number `n` lives in segment `n >> 16`, at byte offset `(n & 0xFFFF) × 16384`. The undo page number
`n` lives in undo segment `n >> 12`, at offset `(n & 0xFFF) × 16384`.

*Rationale:* one global page space per kind, like InnoDB's system tablespace, makes a PID self-locating with no
per-relation file map, and fixed-size segments make a reflink clone or a backup a plain per-file operation.
Postgres's one-file-per-relation was rejected because it makes a PID two-dimensional and DDL a file operation.

### 2.2 The control file

`CONTROL` is 8,192 bytes long and holds **two slots** of 4,096 bytes, at offsets 0 and 4,096. A writer writes the
slot that does *not* hold the current highest sequence, then syncs. A reader validates both slots and uses the valid
one with the higher `sequence`. If neither is valid, the open MUST fail.

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 0   | 4  | `crc` | CRC32C over [4, 4096) of the slot |
| 4   | 8  | `magic` | ASCII `TERNCTL1` |
| 12  | 2  | `format_current` | the format every new page is written in (§7) |
| 14  | 2  | `format_min` | the oldest format any stored page may still have |
| 16  | 8  | `sequence` | incremented on every control write |
| 24  | 16 | `db_uuid` | random, fixed at creation; also in every segment header |
| 40  | 1  | `mode` | 0 = on-disk, 1 = in-memory |
| 41  | 1  | `durability` | memory mode only: 0 = none, 1 = snapshot, 2 = log. On-disk mode writes 2 |
| 42  | 2  | reserved | |
| 44  | 4  | `page_size` | 16384 |
| 48  | 4  | `generation` | the live `data.<gen>` / `undo.<gen>` |
| 52  | 4  | `timeline` | the WAL timeline being written (§6.11) |
| 56  | 8  | `checkpoint_lsn` | LSN of the last completed CHECKPOINT_END record (0 when none) |
| 64  | 8  | `redo_lsn` | that checkpoint's redo start |
| 72  | 8  | `next_txn_id` | a lower bound on the next transaction id; recovery raises it |
| 80  | 8  | `next_oid` | a lower bound on the next object id |
| 88  | 8  | `undo_low` | the oldest undo address still retained (§5.5) |
| 96  | 8  | `min_recovery_lsn` | a replica or restored backup is not consistent before this LSN |
| 104 | 8  | `snapshot_lsn` | memory mode: the LSN at which the live generation was captured, which is `redo_lsn`; on-disk mode: 0 |
| 112 | 1  | `state` | 0 = shut down cleanly, 1 = open, 2 = in recovery, 3 = replica |
| 113 | 7  | reserved | |
| 120 | 8  | `feature_flags` | bit 0 = columnar projections present (reserved, §3.10); bit 1 = encryption at rest (reserved, §3.1); others reserved |
| 128 | 4  | `fence_term` | the highest term this node has accepted to exist (`replication.md` §10.1); at least `timeline` |
| 132 | 16 | `fence_promotion_id` | the `promotion_id` of the term in `fence_term` |
| 148 | 8  | `txn_id_limit` | no transaction id at or above this was given to a client; the next open gives out none below it (below). 0 when no id was ever given out |
| 156 | 8  | `status_file` | the number of the last status file (§2.4), 0 when there is none |
| 164 | 8  | `status_len` | how many octets of that file are valid, a multiple of 4,096 |
| 172 | 8  | `open_ms` | how long the database has been open in all, in milliseconds (§2.4) |
| 180 | 3916 | reserved | |

A slot is valid when its CRC holds and its `magic` is `TERNCTL1`. Creation writes slot 0 with `sequence` 1 and
leaves slot 1 all zeros. Neither slot valid is `data_corrupted`, as is a valid slot whose `format_min` exceeds its
`format_current` or whose `mode`, `durability` or `state` is outside the values above. A `format_current` above the
release's (§7.2), a `feature_flags` bit the release does not know, or a `page_size` other than 16,384 is
`format_unsupported`.

An open MUST write the slot it reads again, the same bytes at the same offset, and sync it before it relies on it:
before it deletes the generation the other slot may name (§2 rule 2) and before it writes the other slot. The slot
may otherwise only read back, its own sync having failed (D14), and a power loss would then leave the older slot
naming a generation that is gone (Q705).

**Transaction ids are never given out twice.** A client may hold the id of a transaction that left no durable record:
one that only read, or one whose records a crash lost. Were that id given to another transaction after the crash,
`transaction_status` would answer the first client with the second one's outcome. So before the engine gives a client
an id at or above `txn_id_limit`, it writes CONTROL with a higher limit and syncs it, and an open starts from the larger
of `txn_id_limit` and the `next_txn_id` recovery finds. The limit is raised to the next id plus the number of ids
this open has given out, at least 16,384 and at most 1,048,576, so a raise costs one sync among that many
transactions and a crash skips at most as many ids. A failed raise gives out no id and is not tried again (D14). A
clean close writes the next id itself, and skips none (Q772).

*Rationale:* the two alternating slots give an atomic control update without a rename, as in InnoDB's doublewritten
header and SQLite's two-step journal header.

### 2.3 Segment files

A data segment is up to 65,536 pages (1 GiB). Page 0 of every data segment is its **allocation bitmap page**
(§3.7). A segment MAY be shorter than 1 GiB; it grows by `FILE_EXTEND` (§6.4) in steps of at least 64 MiB, which
SHOULD be preallocated with `fallocate`/`F_PREALLOCATE`. A new page needs its segment to hold at
least the smallest multiple of 4,096 pages (64 MiB) that includes it: a missing segment is created, and a shorter one
grown to that size by one `FILE_EXTEND` (Q676). Both changes are logged and made (§6.9) before the page's own
`PAGE_INIT` is logged.

An undo segment is exactly 4,096 pages (64 MiB) and has no bitmap, because the undo space is append-only. It is
grown to that whole size when its first page is taken.

A page that has been allocated but never written reads as all zeros. A zero page is **only** valid where it is
unallocated, or where the next redo record for it is a `PAGE_INIT` or `FPI` (§6.9).

A data segment is made before its bitmap page is logged, so a crash, or a change refused between the two, can leave one
whose page 0 was never written. Such a segment is **not opened**: after redo the data space ends before the first
segment above 0 whose page 0 is all zeros or missing, and the next allocation that needs the segment opens it. A
segment 0 like that, or one followed by a segment whose bitmap page was written, is an error (`io_error` when the
page is missing, else `data_corrupted`; Q712).

### 2.4 Status files

`status/` holds how each transaction of at least the last 24 hours ended, for `transaction_status` (`isolation.md`
§5.4). The WAL already holds every commit and abort since the checkpoint, so a transaction's end logs nothing more and
waits for nothing more. A checkpoint or a snapshot moves the redo start past those records, and it is what
writes the outcomes, in both modes: it takes them at its begin (§6.8 step 1) or barrier (§8.2 step 1), appends them
to the last status file once its `CHECKPOINT_END` is durable, syncs the file, and then writes CONTROL, whose
`status_file` and `status_len` make them count. Octets past `status_len` and files past `status_file` are a
checkpoint that did not finish; they MUST NOT be read. So the files hold exactly the outcomes of the transactions
below the checkpoint's `next_txn_id`, as of its capture, and the log from `redo_lsn` holds the rest (Q770). The
directory is made when the database is opened, if it is not there.

A status file is a header block of 4,096 octets, then **chunks**, each starting at a multiple of 4,096 and padded with
zeros to the next. The header:

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 0  | 4  | `crc` | CRC32C over [4, 4096) |
| 4  | 8  | `magic` | ASCII `TERNTST1` |
| 12 | 2  | `status_format` | 1 |
| 14 | 2  | reserved | |
| 16 | 16 | `db_uuid` | CONTROL's |
| 32 | 8  | `number` | this file's number |
| 40 | 8  | `prev_number` | the file before this one, 0 when there is none |
| 48 | 8  | `prev_len` | how many octets of that file are valid |
| 56 | 4040 | reserved | |

A chunk's header, before its payload:

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 0  | 4  | `crc` | CRC32C over [4, 64) |
| 4  | 4  | `payload_crc` | CRC32C over the payload |
| 8  | 8  | `offset` | where in the file this chunk starts |
| 16 | 8  | `first_id` | |
| 24 | 8  | `end_id` | the chunk is of ids in [`first_id`, `end_id`) |
| 32 | 8  | `base_seq` | the commit sequence number the payload counts from |
| 40 | 8  | `open_ms` | CONTROL's `open_ms` when the chunk was taken |
| 48 | 4  | `payload_len` | |
| 52 | 1  | `kind` | 1 = span, 2 = late |
| 53 | 11 | reserved | |

1. A **span** chunk says how each id of its range stood, at most 65,536 of them, as runs in id order. A run is
   `uvar((n − 1) << 2 | code)` for `n` ids, the code being 0 open at the capture, 1 aborted, 2 committed with an empty
   write set, which has no commit sequence number, and 3 committed. A run of code 3 is of consecutive
   numbers, and is followed by `svar(s − e)`, where `s` is its first number and `e` the one after the run of code 3
   before it (`base_seq` for the first). The spans of successive checkpoints follow one another with no id between them.
2. A **late** chunk says how transactions that were open at an earlier capture ended, at most 65,536, in id order: for
   each, `uvar` of its id less the one before it (`first_id` for the first), then `uvar(code)`, and after code 3
   `svar(s − base_seq)`.
3. An id whose span says open and that no late chunk names was open when the database stopped and is not committed: every
   commit found in the log of such a transaction is a late entry of the next checkpoint. It is `aborted`. This
   holds only while every chunk after the span is there to be read.
4. An id no span covers, and one in or before a part of the files that is missing or damaged and would be needed to
   tell, is not known (`status_horizon_passed`). A chunk whose header is whole and whose payload is not is
   `data_corrupted` when it is asked for. Neither stops an open.

**Trimming.** A new file is begun when the last holds 64 MiB or its first chunk is an hour old, and a file is deleted,
oldest first, once the newest chunk of it is 24 hours old. Age is measured in `open_ms`, which counts only time the
database was open, by a monotonic clock, and which goes back by what was not yet written to CONTROL when a crash comes.
It therefore never runs ahead of real time, and no change of the wall clock touches it: an outcome is kept for at least 24
hours after its checkpoint, and longer by the time the database was closed, in which no transaction
ran (Q771).

**Size.** One octet a run, and one or two more for where a run of commits begins: 2 octets a transaction when
each commits out of id order among fewer than 64 others, next to nothing when they commit in order, and 3 at worst
among fewer than 8,192. At 5,000 commits a second that is at most 864 MB for 24 hours with fewer than 64 sessions
committing at once. Each checkpoint adds at most one partly filled block a chunk, which is 6 MB a day.

A database that has never written a status file has `status_file` 0, and its outcomes begin at the `next_txn_id` of the
checkpoint it opened from.

---

## 3. Pages

### 3.1 The common page header (32 bytes)

Every page in either space begins with this header.

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 0  | 4 | `crc` | CRC32C over [4, 16384) |
| 4  | 2 | `format` | the page's format version (§7) |
| 6  | 1 | `type` | the page type (§3.2) |
| 7  | 1 | `flags` | type-specific, below |
| 8  | 8 | `page_lsn` | LSN of the last WAL record applied to this page |
| 16 | 8 | `pid` | this page's own PID |
| 24 | 6 | `owner` | the object id (below 2⁴⁸, §3.9) of the tree or table this page belongs to; 0 = system |
| 30 | 2 | `key_version` | reserved for encryption at rest: the key version that encrypted the page body. v1 writes 0 (not encrypted) |

1. A reader MUST reject a page whose `crc` does not match, or whose `pid` differs from the PID it asked for (a
   misdirected write), before using any other field. A rejected page that cannot be rebuilt from the WAL is
   reported as `data_corrupted`.
2. **Encryption at rest is reserved, not designed.** CONTROL `feature_flags` bit 1, the page `key_version` and the
   WAL segment `key_version` (§6.6) are held for it so that it needs no format bump. A v1 reader MUST refuse to
   open a database whose bit 1 is set (`format_unsupported`).
3. The CRC is computed when the page is written and checked when it is read. It is not maintained in memory.

**The latch version is not persisted.** The optimistic latch word (version counter plus lock bits) and the
eviction state live in the in-memory **frame descriptor** beside the page, never in the page's bytes. *Rationale:*
the version is meaningful only to threads of one process, and persisting it would make every latch acquisition
dirty a page. LeanStore keeps the latch in the buffer frame for the same reason.

The descriptor also counts the page's **fixes** (`PageFrame.fixes`): a fix adds one, an unfix takes one away, and a
page MUST NOT leave memory while its count is above 0. The count is in-memory state only, and is always 0 in the
in-memory mode, which fixes nothing (Q675).

### 3.2 Page types

| type | page |
|-----:|------|
| 0x00 | invalid. Only a zero page has it |
| 0x01 | allocation bitmap |
| 0x02 | B+tree inner node |
| 0x03 | B+tree leaf node |
| 0x04 | overflow |
| 0x05 | undo |
| 0x40–0x4F | reserved for columnar projections (§3.10) |
| 0xF0–0xFF | reserved for tests; a production build MUST reject them |

Any other type MUST be rejected as corruption.

### 3.3 B+tree node header (bytes 32–127)

Tables, secondary indexes and the catalog all use one B+tree node format. Level 0 is a leaf.

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 32  | 2 | `level` | 0 = leaf |
| 34  | 2 | `slot_count` | number of entries |
| 36  | 2 | `heap_top` | the lowest offset in use by the heap; the heap grows down from 16384 |
| 38  | 2 | `frag_bytes` | bytes inside the heap that belong to no live entry |
| 40  | 2 | `prefix_len` | the length of the common key prefix (§3.5) |
| 42  | 2 | `lower_fence_off` | heap offset of the lower fence key |
| 44  | 2 | `lower_fence_len` | |
| 46  | 2 | `upper_fence_off` | heap offset of the upper fence key |
| 48  | 2 | `upper_fence_len` | |
| 50  | 2 | reserved | |
| 52  | 4 | reserved | |
| 56  | 8 | `extra` | inner: the **upper child** reference (keys ≥ the last separator). Secondary leaf: `max_txn` (§4.9). Clustered leaf: 0 |
| 64  | 64 | `hints` | 16 × `u32` key heads (§3.5) |
| 128 | … | slot directory | `slot_count` × 12 bytes |

The page `flags` byte for a node:

| bit | meaning |
|----:|---------|
| 0 | lower fence is −∞ (`lower_fence_len` is then 0) |
| 1 | upper fence is +∞ |
| 2 | `hints` are valid. A writer that does not maintain the hints MUST clear the bit |
| 3 | secondary index node |
| 4–7 | reserved |

Free space is `heap_top − (128 + 12 × slot_count)`. A node is **compacted** (the heap rewritten, `frag_bytes` set
to 0) when an insert needs the fragmented space.

**Fence keys, not sibling links.** Every node stores the full lower and upper bound of its key range in its heap.
A node has no sibling pointers; a range scan finds the next leaf by descending again from the parent with the
current leaf's upper fence. *Rationale:* without sibling links a split or merge latches only the parent and its
children, which keeps optimistic latch coupling simple and the redo record single-page (§6.3). This follows
LeanStore and Umbra.

**Root stability.** A tree's root PID never changes. A root split moves the root's entries into two new children
and leaves the root, one level higher, in place. The catalog records a root once (§3.9). This is what InnoDB does.

### 3.4 The slot directory

Slots are sorted by key and grow upward from offset 128. Each slot is 12 bytes:

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 0 | 2 | `offset` | heap offset of the entry. The key suffix starts there and the value follows it at once |
| 2 | 2 | `key_len` | length of the key **suffix** (the key minus the node prefix) |
| 4 | 2 | `value_len` | length of the value |
| 6 | 2 | `flags` | bit 0 = delete-marked (secondary index only, §4.9); others reserved |
| 8 | 4 | `head` | the first 4 bytes of the key suffix read **big-endian**, zero-padded when shorter |

In an inner node every value is exactly 8 bytes: a child reference (§3.8). Slot `i`'s child holds keys in
`[key(i−1), key(i))`, and the upper child holds keys ≥ the last key. In a leaf the value is a row (§4) or a secondary
index payload (§4.9).

### 3.5 Prefix compression and hints

1. `prefix_len` MUST equal the length of the longest common prefix of the lower and upper fence keys (0 when either
   fence is infinite). The prefix is not stored separately: it is the first `prefix_len` bytes of the lower fence.
2. Every key in the node MUST begin with that prefix, and is stored **without** it.
3. Inner-node separators MUST be **suffix-truncated** on split: the separator is the shortest byte string `s` with
   `left_max < s ≤ right_min`. An inner node splits around its middle separator, which moves up to the parent
   unchanged: the left half keeps that separator's child as its upper child, and no shorter string is known to lie
   above every key in it. *Rationale:* shorter separators raise fan-out (Bayer and Unterauer; LeanStore).
4. When `flags` bit 2 is set, `hints[j]` (for j = 0..15) MUST equal the `head` of slot
   `⌊(j + 1) × slot_count / 17⌋`. A search MAY use the hints to narrow the binary search before it reads slots. A node
   with no slots has no slot for a hint to name, so its bit 2 MUST be clear and its `hints` zero.

### 3.6 Size limits

| quantity | limit | reason |
|----------|------:|--------|
| encoded key (full, before prefix removal) | 1,024 bytes | two fences plus three maximal entries fit a page |
| leaf entry inline (key + value) | 4,000 bytes | a leaf holds at least 3 entries |
| inner fan-out | ≥ 13 | from the key limit |

A key longer than 1,024 bytes MUST be refused at insert time with `key_too_long`. It is never moved out of line.

### 3.7 Allocation bitmap pages (the free-space map)

Page 0 of each data segment:

| off | size | field |
|----:|-----:|-------|
| 0    | 32   | common header, `type` 0x01, `owner` 0 |
| 32   | 16   | `db_uuid` |
| 48   | 4    | `segment_no` |
| 52   | 4    | `allocated_count` |
| 56   | 8    | reserved |
| 64   | 8192 | the bitmap: bit `i` (byte `i >> 3`, bit `i & 7`) is 1 when page `i` of this segment is allocated |
| 8256 | 8128 | reserved |

1. Bit 0 (the bitmap page itself) MUST always be 1.
2. `allocated_count` MUST equal the population count of the bitmap.
3. A freed page MUST NOT be reused until (a) its `PAGE_FREE` record is durable and (b) no in-memory optimistic
   reader can still hold a reference to it (epoch-based reclamation, as in LeanStore). Condition (b) is in-memory
   state only. After a restart no reader exists, so the bitmap alone is the truth.

4. **Only data segments have one.** An undo page (§5.1) has no allocation bitmap and no bitmap page of its own:
   undo pages are taken at the undo high-water mark and freed only by truncation below `undo_low` (§5.5), and
   addresses are never reused, so the pages in use are always the one run from the page holding `undo_low` up to
   the high-water mark, and that run is the whole allocation state. Truncation is what returns undo pages to the
   page space. The rules above (bit 0, `allocated_count`, reuse after `PAGE_FREE`) apply to data segments only.

B+tree pages need no per-page free-space tracking, because placement in a clustered tree is decided by the key.
*Rationale:* this is why TernDB has no Postgres-style FSM fork. Only the allocation state is persisted.

### 3.8 Page references and swizzling

A **child reference** is the 8-byte value of an inner-node slot, or the inner node's `extra` field.

1. **On disk, a child reference MUST be a PID**, with bit 63 clear.
2. In memory, the buffer manager MAY replace it with a **swizzled** reference: bit 63 set and bits 62–0 the address
   of the child's frame. Frame addresses MUST therefore fit in 63 bits.
3. Every frame descriptor MUST record its page's PID, so unswizzling is one load from the frame, with no lookup.
4. A page image written to disk MUST have every swizzled reference replaced by its child's PID. The writer copies
   the page into the I/O buffer and unswizzles in the copy; the frame's own bytes keep their swizzled pointers.
5. No reference other than a child reference is ever swizzled. Overflow PIDs, undo addresses and the catalog's
   root PIDs always resolve through the page table.
6. A page that leaves memory MUST first have every swizzled reference to it replaced by its PID. A page that an
   operation, an open mini-transaction or a cursor still points into MUST NOT leave.

*Rationale:* a single tag bit makes "is it in memory?" one test on the hot path and makes unswizzling a bit-clear
plus a load (LeanStore, Umbra). Clearing the tag in the write copy (rule 4) means a swizzled child never blocks
writing its parent.

### 3.9 Catalog pages

The catalog is a set of ordinary B+trees whose roots have fixed PIDs in data segment 0:

| PID | tree | key | 
|----:|------|-----|
| 1 | `sys.objects` | `oid` (u64) |
| 2 | `sys.columns` | (`table_oid` u64, `schema_version` u16, `ordinal` u16) |
| 3 | `sys.names` | (`namespace_oid` u64, `name` text) → `oid` i64. This is a unique secondary index of `sys.objects` (below) |
| 4 | `sys.depends` | (`oid` u64, `ref_oid` u64) → `kind` i8, `ref_kind` i8 (the two objects' `sys.objects.kind`): `oid`'s definition refers to `ref_oid` (`ddl.md` §2.11) |
| 5 | `sys.grants` | (`object_oid` u64, `grantee_oid` u64, `privilege` u8) → `object_kind` i8, `grantable` bool, `grantor_oid` i64 (`ddl.md` §2.10) |
| 6 | `sys.jobs` | `job_id` u64 → `txid` i64, `kind` text, `object_oid` i64, `state` i8 (0 succeeded, 1 failed, 2 queued, 3 cancelled), `code` text, `message` text, `column_id` u32 (the column a `convert_column` or `fill_column` job works on, 0 for a job of a whole object; Q600) (`ddl.md` §7) |
| 7 | `sys.sequence_state` | `oid` u64 → `next` i64, `cached_to` i64, `exhausted` u8 (`ddl.md` §2.7 rules 5–6; below) |
| 8 | `sys.statistics` | (`object_oid` u64, `column_id` u32, `type_epoch` u32, `kind` u8, `path` text, `ordinal` u32) (`ddl.md` §4.2; below) |
| 9–15 | reserved for later system trees |

Catalog rows use the row format of §4 and are versioned by the undo log like any table, so DDL is transactional.
Each tree is a system table with a fixed definition at schema version 1, its key the leading columns listed
above, and is owned (the page header's `owner`, §3.1) by oid 1000 + its PID: 1001–1008. A DDL commit writes the
difference between the newest committed catalog and the one it publishes as row writes of the committing
transaction. Object ids 1–1023 are reserved for system objects: the bootstrap roles and namespaces take 1–4, the
trees 1001–1008, the role and collation name spaces of `sys.names` 1009 and 1010, the two counter rows of
`sys.sequence_state` 1011 and 1012; the first user object is 1024. Every object id is below 2⁴⁸, so that it fits
the page header's `owner` (§3.1). Object ids are never reused: open takes the next oid as the larger of the
counter row and the largest oid in `sys.objects` plus one.

A new database's trees are created first in an empty data space, so they get PIDs 1–8, and its first committed
transaction writes the rows of the bootstrap catalog. Open attaches the trees, reads every row visible at the
newest commit back into a catalog (objects in oid order), attaches each table's tree at its `root_pid`, and
declares every retained schema version's layout.

A secondary index's row (and a `unique` constraint's with no index object) names its tree's root too (Q510). The
root is set when the row is first written, as a table's is: the tree the index already has, or an empty one made
then, which its build fills (`ddl.md` §8.9). It never moves: a tree computed again later (after a conversion or a
collation change, a failed build, or a rebuild at open) has its root moved onto it, as a root collapse moves a child
into the root (§3.3). Each commit that changes the catalog brings the trees in line with it before it returns, so
the root a row names holds what the catalog defines, and a dropped index's tree is freed with that commit. Open
attaches each such tree at its `root_pid`, with the tree id its root page's `owner` holds (§3.1); a ready index
whose every component is a column and which has no predicate is taken as it is. A `building` index's tree was not
finished by a committed build, and the rows an index over expressions or with a predicate could not be evaluated
over are kept in memory only, so each of those is computed again into the same root. A failed index's row names
no root.

`sys.names` keys tables, views, sequences, types, indexes and constraints by their namespace's oid (they share one
name space per namespace); a namespace is under 0, a role under 1009 and a collation under 1010. An index backing a
constraint has no entry of its own: its name is the constraint's.

`sys.objects` non-key columns, in order:

| column | type | meaning |
|--------|------|---------|
| `kind` | i8 | 1 table, 2 secondary index, 3 sequence, 4 named type, 5 namespace, 6 constraint, 7 view, 8 role, 9 collation; 0x40–0x4F reserved for projections |
| `namespace_oid` | i64 | 0 for a namespace or a role |
| `name` | text | |
| `parent_oid` | i64 | for an index or a constraint, its table; else 0 |
| `root_pid` | i64 | the tree's root PID (a table's, an index's, or a `unique` constraint's with no index object); 0 when there is no tree |
| `schema_version` | u16 | the current version of a table's columns |
| `key_spec` | bytes | for a table or index: n × (`ordinal` u16, `flags` u8: bit 0 = descending, bit 1 = unique, bit 2 = collated, reserved: v1 writes 0, §4.6); an expression key component has `ordinal` 0xFFFF and its expression in `definition` |
| `definition` | bytes | a catalog record: a format octet (1), then the object's state beyond the typed columns in `query-tree.md` §12.1 primitives (booleans, counts, oids and enum ordinals as `uvar`s, signed integers as `svar`s, an embedded expression or statement as its encoding behind a `uvar` length). Types are §12.3 encodings with named references kept; a view's query is `encode_statement(Query(…))`; a named type's structure and definition are `encode_statement(CreateType(…))`, its fills a self-describing tagged value encoding, and its attribute stamps and due checks follow; an index holds its keys, predicate, state and backing constraint; a constraint its kind, validation state and backing index; a sequence its type and options (its position lives only in `sys.sequence_state`); a role its flags and memberships; a collation its locale and determinism; a table its primary key by column id and its next column id; a namespace's is empty. The `ddl.md` §3 definition record alone cannot rebuild what the catalog derived |
| `state` | i8 | 0 ready; 1 building; 2 not validated; 3 failed (`ddl.md` §2) |
| `owner_oid` | i64 | the owning role; 0 for system objects |

`sys.columns` non-key columns, in order: `column_id` u32 (stable across versions and renames, never reused within
the table), `name` text, `type` bytes (a type descriptor, §4.3, of the non-null type), `nullable` bool,
`type_oid` i64 (the named type the column was declared with, `ddl.md` §2.8, or 0), `default` bytes (an encoded
`query-tree.md` expression, or empty), `fill` bytes (the value a row of an older version reads for this column,
in the `query-tree.md` §12.6 encoding of the column's type; empty means null), `generated` bytes (an encoded
expression, or empty), `identity` i8 (0 none, 1 always, 2 by default), `state` i8 (0 ready, 1 filling,
2 converting; `ddl.md` §2.3), `sequence_oid` i64 (an identity column's sequence, or 0), `collation` text or null,
`target` bytes (a converting column's target type, or empty), `using` bytes (its conversion expression, or empty),
`completes` bool (this version completes the column's conversion). A table's current columns, when they differ
from its newest version's (a rename or a new default changes them without a new version), are stored under
`schema_version` 0; each retained version is stored under its number, versions starting at 1.

`sys.sequence_state` is written outside versioning: a draw that reaches a sequence's stored `cached_to` rewrites
its row in place with no undo record, keeping the row's existing header, with `cached_to` = value + `cache` ×
`increment`; open resumes drawing at `cached_to`. A new sequence's row is a versioned insert at its creating
commit and a dropped one's a versioned delete. Two reserved rows sit outside any sequence: oid 1011, whose
`next` is the catalog's next oid, rewritten whenever a DDL statement hands out oids, whether or not it commits,
and oid 1012, the catalog version counter.

A column dropped in a version is absent from that version's list. Every column list (old versions included) stays
in `sys.columns` while any stored row or undo record still carries that `schema_version` (§4.1), so a row is always
decodable by the version it was written in. This is what makes `ADD COLUMN` and `DROP COLUMN` instant, as in
InnoDB's instant DDL. How a row of one version is read under a later one is `ddl.md` §5.

`sys.statistics` holds the optimizer's statistics (`optimizer.md` §6.2). It is **not part of any catalog
version's definitions**: a write to it is not DDL, takes no catalog-row lock and changes no catalog version
(`optimizer.md` §6.7). Its rows use the row format of §4 and are versioned by the undo log like any table's, and
they are WAL-logged like any page change, so a replica receives them by replay. Its key identifies one statistic:

| key part | type | meaning |
|----------|------|---------|
| `object_oid` | u64 | the table or index the statistic describes; for a declared statistics object (`ddl.md` §2.14), the object's own oid |
| `column_id` | u32 | the column's `sys.columns.column_id` (stable across renames and reorderings); 0 for a statistic of the object as a whole; for an expression-index component, its ordinal in `key_spec` plus 0x8000_0000 |
| `type_epoch` | u32 | the column's type epoch, bumped by each retype (`ddl.md` §8.5); 0 where `column_id` is 0 |
| `kind` | u8 | what the payload holds, below |
| `path` | text | the field path (`a.b.c`) of a record or union column's statistic, or of a relation column's nested statistic; empty for the column itself |
| `ordinal` | u32 | the prefix length of a `prefix_ndv`; the index of the column combination within a declared `ndistinct`; else 0 |

Non-key columns, in order: `payload` bytes, `commit` u64 (the commit sequence number of the transaction that last
wrote the row, which is the entry's commit number in the in-memory `StatsStore`).

`kind` values:

| kind | name | payload |
|-----:|------|---------|
| 1 | `table` | `rows` i64, `slots` i64, `mods` i64, `pages` i64, `avg_row_width` u32, `analyzed_at` i64 (µs since the epoch), `rows_at_analyze` i64, `epoch` u64 |
| 2 | `column` | `nulls` i64, `avg_width` u32, `correlation` f64 (NaN when unknown), `type_class` u8 (1 fixed-width scalar, 2 variable-width scalar, 3 boxed), `min` and `max` each a presence octet then a value |
| 3 | `ndv` | one HyperLogLog++ sketch at precision 12 in its serialised form, version 1, as `stats_hll.sysl`'s module comment and `optimizer.md` §6.3 define it (its own CRC-32C included) |
| 4 | `mcv` | count n, then n × (value, frequency f64) |
| 5 | `histogram` | the bucket count b, the rows the buckets cover i64, then b + 1 bounds, as values |
| 6 | `sample` | the backing reservoir (`optimizer.md` §6.4): the sample size k, the rows seen at its last redraw i64, then k values |
| 7 | `index` | `entries` i64, `distinct_rows` i64, `leaf_pages` i64, `unindexed` i64 |
| 8 | `prefix_ndv` | one sketch as kind 3; `ordinal` is the prefix length (1 to the number of components), over the hash of the prefix's values combined (`optimizer.md` §6.5) |
| 9 | `declared_ndistinct` | one sketch as kind 3, for the combination `ordinal` of the declared object's members, numbered in increasing order of their member bitmask |
| 10 | `declared_dependencies` | count n, then n × (determinant bitmask u32, dependent member u8, degree f64) |
| 11 | `declared_mcv` | count n, then n × (one value per member, frequency f64) |
| 12 | `nested` | for a relation column or a field path: presence fraction f64, fan-out (average f64, null count i64, equi-depth histogram of element counts), and for a union the frequency of each tag (`optimizer.md` §6.9) |
| 13–127 | reserved | |
| 128–255 | reserved for extensions | a reader skips a kind it does not know |

"Value" means the `query-tree.md` §12.6 encoding of a value of the column's type (the encoding `fill` uses),
length-prefixed with a u32 so a reader can skip it. Every integer is little-endian. A payload that would exceed
the in-place limit of §4.7 (a 3,000-value sample, a 100-bucket histogram of wide values) is stored out of line
like any long value (§4.7, §4.8).
Every payload begins with a format octet, 1 in this version; a reader that finds a payload format it does not
read, or a sketch of an unknown version or precision, is `D3001` for that statistic; a payload that does not decode
(a short payload, a count that overruns it, a failed sketch checksum) is `D1001` for it. Statistics only guide
plans, so neither stops the server serving the table: the optimizer ignores that statistic (estimating as for a
column with none), and the table is queued for auto-analyze, which rebuilds the row.

Writers: the commit that merges a transaction's statistics delta (`optimizer.md` §6.4) writes kinds 1, 2, 3 and 7
(the counters, coalesced, so one row per object and kind however many commits touched it; recovery adds the
deltas of the commits it replays, so the counters are exact after a crash); `ANALYZE`, auto-analyze and the sample
recompute write the rest, each `ANALYZE` as one versioned write of every row it rebuilds (`optimizer.md` §6.6,
§6.7). The rows of an object are deleted when the catalog version that last had the object is retired; the rows
of a column under a type epoch other than its current one are never read and are deleted by the retype's job.

### 3.10 The columnar hook

v1 writes no columnar projection, and a v1 reader MUST refuse to open a database whose `feature_flags` bit 0 is set
(`format_unsupported`).
Page types 0x40–0x4F, object kinds 0x40–0x4F and WAL kinds 0x40–0x4F are reserved for projections. A projection's
design MUST place its pages in the data space and log them through the WAL kinds of §6, so recovery, replication
and backup need no new mechanism.

---

## 4. The row format

A clustered-leaf entry is (key, value). The **key** is the primary key in the order-preserving encoding (§4.6). The
**value** is a row, laid out as follows. A primary-key column is stored in the key, and the row repeats it only as
the column's **copy** (§4.2): a stored column that a primary-key column has when its type's key encoding can lose
part of a value that equality ignores, and that holds the value only where the key alone would not give it back.

**A stored value reads back exactly as it was stored, from every column, key columns included.** The key holds a
value only up to equality (§4.6): `numeric` `1.50` and `1.5` have one key, and so do float `-0` and `+0`. The copy
holds the rest, so a key column reads back as PostgreSQL's does, while order, equality and uniqueness stay those of
the key (`1.5` and `1.50` are one key, so inserting one where the other is is `T3001`). The types whose key can lose
part of a value are `numeric` (its display scale), `float32` and `float64` (negative zero, and a NaN's bits),
`decfloat` (its cohort), `jsonb` (a number's display scale), and an array, range or multirange of any of these; a
domain or distinct type is its base's. Every other key encoding gives back every value it
encodes (§4.6). *Rationale:* the copy keeps the key the one identity a B+tree compares, so key order, prefix
compression, suffix truncation and the secondary indexes' primary-key pointers (§4.9) are untouched. A suffix on the
key that took no part in comparison would have needed a comparison length in every key, and a residue of the
display scale alone a further encoding for each type and for arrays; the copy is the column's own row encoding
(§4.4), and it is null, so one bitmap bit and one offset, for every value whose key gives it back.

### 4.1 Row header (20 bytes)

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 0  | 8 | `txn` | the transaction that wrote this version, or that holds the row's write lock (`LOCK_ONLY`) |
| 8  | 8 | `undo` | the undo address of the record that rebuilds the previous version; 0 = none |
| 16 | 2 | `flags` | below |
| 18 | 2 | `schema_version` | the column list this row was encoded with (§3.9) |

`flags`:

| bit | name | meaning |
|----:|------|---------|
| 0 | `DELETED` | a ghost: the row is deleted as of `txn`, and stays until purge (§5.6) |
| 1 | `LOCK_ONLY` | `txn` holds the write lock without having changed the row. The version's writer is the `prev_txn` of the LOCK undo record at `undo`, or, where that record's flag bit 2 says the version under it was lock-only too, of the first LOCK record down the version chain without bit 2 (§5.2, §5.4) |
| 2 | `HAS_EXTERNAL` | an external bitmap follows the null bitmap (§4.2) |
| 3–15 | reserved | |

**The write lock is the `txn` field.** A row is write-locked by transaction T exactly when `txn = T` and T is
active. There is no lock table. A writer that finds an active foreign `txn` MUST wait for that transaction to end
(or fail, per `isolation.md`). After recovery every id below `next_txn_id` is either committed or rolled back,
so a stored `txn` of a transaction that is not active never means "locked". *Rationale:* this is InnoDB's implicit
lock. It keeps lock state on the page the writer already latches, and it lets rows of a crashed transaction stay
locked while it is rolled back in the background (§6.10).

**What an old `txn` means.** A row keeps its writer's id for ever, and the engine keeps no list of every id. An id
given out of which the engine holds nothing is of a transaction that every snapshot sees. That holds because the
engine MUST NOT let go of an id while it is anything else: active, its rollback not finished; committed after the
horizon of the last `PURGE_HORIZON` (§5.6); or rolled back with records of its rollback chain at or above
`undo_low`, which purge must pass without acting on them. No row, index entry or catalog row names a transaction
whose rollback has finished (§5.5), so for a reader "nothing is held" is never an aborted one. How it ended, for
`transaction_status`, is a question of its own, which the status files answer (§2.4): an id whose outcome is in the
log alone is not let go of either (Q780).

### 4.2 Row body

After the header, in order:

1. **Null bitmap**: ⌈n / 8⌉ bytes, where n is the number of stored columns in `schema_version`. Bit i (byte
   `i >> 3`, bit `i & 7`) is 1 when column i is NULL. The **stored columns** are numbered as follows: every
   non-key column in `ordinal` order, then the copy of each primary-key column whose type's key can lose part of a
   value (§4), in key order. Every number below that says "column i" or "the non-key columns" means this
   numbering, copies included.
   - A copy is a column of its primary-key column's type, nullable whatever that column is. It MUST be NULL
     when decoding the row's key gives back a value with the same row encoding (§4.4) as the column's value, and
     MUST otherwise hold the column's value. `numeric` `1.5` has a NULL copy and `1.50` a copy holding `1.50`;
     float `+0` has a NULL copy and `-0` a copy holding `-0`.
   - A reader takes a key column's value from its copy when the copy is not NULL, and from the key otherwise. A
     copy whose own key encoding is not the key's component is `data_corrupted`.
   - `CREATE TABLE` counts each copy among the row's columns at its row width in the limits of §4.7 and
     `ddl.md` §2.2.
2. **External bitmap**, present only when `HAS_EXTERNAL`: the same size as the null bitmap, and **indexed the same
   way**: bit i (byte `i >> 3`, bit `i & 7`) refers to column i, **the column's number among the stored columns as
   item 1 numbers them, fixed-width columns included**, and is 1 when that column is variable-width and stored out
   of line (§4.7). It is not the column's position among the variable-width columns. A set bit on a fixed-width
   column, on a NULL column, or at or past n is `data_corrupted`. The number is that of the row's `schema_version`:
   a dropped column has no number there, and the columns after it are numbered without it.
3. **Fixed area**: every fixed-width stored column (§4.4), in the order of item 1, at its full width. A NULL column still takes
   its width and MUST be zero-filled. *Rationale:* fixed positions make an in-place update of a fixed column a
   byte overwrite and a small redo record.
4. **Variable offsets**: one `u16` per variable-width stored column, in the order of item 1: the end of that column's bytes,
   relative to the start of the variable area. A NULL column has length 0 (its end equals the previous end).
5. **Variable area**: the bytes of the variable columns, concatenated.

The same layout, with the header omitted and `u32` variable offsets in place of `u16`, is a **record**. Records
are the values of record type, the payloads of unions and the elements of relations of records (§4.5).

### 4.3 Type descriptors

A column type is stored in `sys.columns.type` as a descriptor, a tag byte followed by its parameters. The type set
is owned by `query-tree.md` §2, and the descriptors correspond to it **one to one**: every type there has exactly
one descriptor, every descriptor denotes exactly one type, and the type column below uses `query-tree.md`'s names.

| tag | type (`query-tree.md` §2) | parameters |
|----:|------|------------|
| 0x01 | `bool` | |
| 0x02–0x06 | `int8`, `int16`, `int32`, `int64`, `int128` | |
| 0x07, 0x08 | `float32`, `float64` | |
| 0x09 | `decimal(p, s)` | `p` u8 (1–38), `s` u8 (0–`p`) |
| 0x0A | `text` | |
| 0x0B | `bytes` | |
| 0x0C | `date` | |
| 0x0D | `time` | |
| 0x0E | `timestamp` (civil, no zone; alias `datetime`) | |
| 0x0F | `timestamptz` (an instant) | |
| 0x10 | `interval` | |
| 0x11 | `uuid` | |
| 0x12 | reserved; never assigned | |
| 0x13–0x16 | `uint8`, `uint16`, `uint32`, `uint64` | |
| 0x17 | `json` | |
| 0x18 | `numeric` | |
| 0x19 | `jsonb` | |
| 0x1A | `xml` | |
| 0x1B | `money` | |
| 0x1C, 0x1D | `inet`, `cidr` | |
| 0x1E, 0x1F | `macaddr`, `macaddr8` | |
| 0x20 | relation, `bag<E>` or `list<E>` | `ordered` u8 (0 = bag, 1 = list), `nullable` u8 (1 when `E` is nullable), then `E`'s descriptor: a record (0x23), a union (0x21), a scalar, an array (0x30) or a relation (0x20) |
| 0x21 | union `union<t₁: R₁, …>` | `n` u32 (1–65,536), then n × (`name_len` u16, tag UTF-8, the payload's record descriptor, tag 0x23) |
| 0x22 | reserved; never assigned | |
| 0x23 | record `{n₁: T₁, …}` | `n` u16 (0–65,535), then n × (`name_len` u16, name UTF-8, `nullable` u8, the field's descriptor) |
| 0x24, 0x25 | `varchar(n)`, `char(n)` | `n` u32 |
| 0x26, 0x27 | `varbinary(n)`, `binary(n)` | `n` u32 |
| 0x28 | `decimal(p, s)` with `39 ≤ p ≤ 1000` | `p` u16, `s` u16 (0–`p`) |
| 0x29 | `decfloat(p)` | `p` u8 (16 or 34) |
| 0x2A–0x2C | `time(p)`, `timestamp(p)`, `timestamptz(p)` with `p < 6` | `p` u8 (0–5) |
| 0x2D | `timetz(p)` | `p` u8 (0–6) |
| 0x2E | `interval_ym(q, l)` | `q` u8, `l` u8 (`query-tree.md` §12.3 kind 73's numbering) |
| 0x2F | `interval_dt(q, l, p)` | `q` u8, `l` u8, `p` u8 (kind 74's numbering) |
| 0x30 | `array<E, m>` | `m` u32 (0 for no bound), `nullable` u8 (1 when `E` is nullable), then `E`'s descriptor (any descriptor) |
| 0x31, 0x32 | `range<T>`, `multirange<T>` | `T`'s descriptor |
| 0x33, 0x34 | `bit(n)`, `varbit(n)` | `n` u32 (`varbit`: 0 for no bound) |
| 0x35–0x3F | reserved for scalar and constructed types | |

1. **Nullability.** A column's own nullability is `sys.columns.nullable`, and its descriptor is of the non-null
   type. Inside a descriptor, nullability is the `nullable` octet of a record field, a relation element or an
   array element. These are every place a type can occur in a stored type, because a union payload is a non-null
   record (`query-tree.md` §2.4), a relation or array element's own nullability is that octet (§2.5, §2.13),
   and a range's subtype is a non-null scalar (§2.19). A relation whose element is a relation stores each
   element as a nested relation value (§4.5 rule 3). The nullable wrapper (kind 20 of
   `query-tree.md` §12.3) therefore has no tag of its own.
2. **Structural.** A descriptor never names a catalog object. A column declared with a named type (`ddl.md`
   §2.8) stores the structure the name denotes, and the name is kept beside it in `sys.columns.type_oid`.
   An enum is a union whose payloads are all `{}` and is stored as one. A domain stores its base type's
   descriptor, a distinct type its source's, and a structured type its structure, a union (`query-tree.md`
   §2.20); `type_oid` keeps the name, which for a distinct or structured type is also its identity.
   `decimal(p, s)` is tag 0x09 for `p ≤ 38` and 0x28 above, and the precision-6 `time`, `timestamp` and
   `timestamptz` are 0x0D–0x0F, never 0x2A–0x2C, so the correspondence stays one to one.
3. **Canonical.** Names are non-empty and unique within their record or union, and a `nullable` or `ordered` octet
   is 0 or 1. A reader MUST treat an unknown or reserved tag, or a descriptor that breaks these rules, as
   `data_corrupted`.
4. A record type with more than 65,535 fields cannot be stored; `ddl.md` refuses it at definition.
5. A type that `query-tree.md` gains MUST get a tag and an encoding here before a value of that type is stored.

### 4.4 Scalar encodings (in the row value)

| type | width | encoding |
|------|------:|----------|
| `bool` | 1 | 0 or 1; any other byte is corruption |
| `int8` … `int128` | N/8 | two's complement |
| `uint8` … `uint64` | N/8 | unsigned |
| `float32`, `float64` | 4, 8 | IEEE 754 binary32 / binary64 bits |
| `decimal` p ≤ 18 | 8 | `i64` unscaled value |
| `decimal` 19 ≤ p ≤ 38 | 16 | `i128` unscaled value |
| `text` | variable | UTF-8. A writer MUST store valid UTF-8 and a reader MAY verify it |
| `json` | variable | its canonical form (`query-tree.md` §3.5), UTF-8 |
| `bytes` | variable | raw |
| `date` | 4 | `i32` days since 1970-01-01 (proleptic Gregorian); `i32` min and max are `-infinity` and `infinity`, as `i64` min and max are for every timestamp type below (`query-tree.md` §2.11 rule 9), so keys order them first and last with no special case |
| `time` | 8 | `i64` microseconds since midnight |
| `timestamp` | 8 | `i64` microseconds since 1970-01-01T00:00:00 civil time, with no zone |
| `timestamptz` | 8 | `i64` microseconds since the Unix epoch, 1970-01-01T00:00:00Z |
| `time(p)`, `timestamp(p)`, `timestamptz(p)` | 8 | as the type of precision 6; the value is a multiple of 10^(6 − p) µs |
| `timetz(p)` | 12 | `i64` microseconds since midnight, then `i32` offset in seconds east of UTC |
| `interval` | 16 | `i32` months, `i32` days, `i64` microseconds |
| `interval_ym` | 4 | `i32` months |
| `interval_dt` | 8 | `i64` microseconds |
| `uuid` | 16 | the 16 bytes in RFC 9562 order |
| `varchar(n)` | variable | UTF-8, as `text` |
| `char(n)` | variable | UTF-8 **without** its trailing U+0020; a reader pads to `n` code points. A stored value ending in U+0020, or longer than `n` code points, is corruption |
| `varbinary(n)`, `binary(n)` | variable | raw; `binary(n)` exactly `n` bytes |
| `xml` | variable | UTF-8, the text as given |
| `numeric`, `decimal` 39 ≤ p ≤ 1000 | variable | `u8` class (0 finite, 1 NaN, 2 +∞, 3 −∞), then for a finite value `u8` sign (0 or 1), `u16` display scale, `i16` weight (the power of 10,000 of the first digit group), and the base-10,000 digit groups as `u16`, most significant first, without leading or trailing zero groups (zero has none and sign 0) |
| `decfloat(16)`, `decfloat(34)` | 8, 16 | IEEE 754-2008 BID encoding; the canonical quiet NaN only |
| `money` | 8 | `i64` hundredths |
| `inet`, `cidr` | 18 | family (4 or 6), prefix length, 16 address bytes (IPv4 in the first 4, the rest zero) |
| `macaddr`, `macaddr8` | 6, 8 | the octets |
| `bit(n)`, `varbit(n)` | variable | `u32` bit count, then ⌈count/8⌉ bytes, most significant bit first, padding bits zero |
| `jsonb` | variable | one value: `u8` tag (0 null, 1 false, 2 true, 3 number, 4 string, 5 array, 6 object), then a number's `numeric` encoding (`u32` length first), a string's `u32` length and UTF-8, or an array's or object's `u32` count, `u32` end offset per element (per member, for an object), and the elements (for an object, each member a key — `u32` length, UTF-8 — then a value), objects' members in key order (`query-tree.md` §2.16). Every length, count and offset is a little-endian `u32`; an end offset counts octets from the start of the first element (member), so element *i* spans from the previous end (0 for the first) to its own; a reader refuses an end that disagrees with what it read as corruption |
| array | variable | as a relation value (§4.5), each element its type's encoding |
| range | variable | `u8` flags (`query-tree.md` §2.19 rule 6), then each finite bound, a variable-width bound preceded by its `u32` length |
| multirange | variable | `u32` count, `u32` end offset per range, the ranges |
| record | variable | §4.5 |
| relation | variable | §4.5 |
| union | variable | §4.5 |

Every fixed-width encoding above is the one `query-tree.md` §12.6 gives the same scalar, so a value moves between a
row, a parameter and a result column without conversion.

### 4.5 Nested relations and unions

A **relation value** (a column of type `relation`, at any depth):

| off | size | field |
|----:|-----:|-------|
| 0 | 1 | `form`: 0 = inline records; 1 reserved for an out-of-line subtree, not written in v1 |
| 1 | 3 | reserved |
| 4 | 4 | `count` (u32) |
| 8 | 4 × count | end offset of each element (u32), relative to the first element |
| … | … | the elements, each the encoding of the element type: a **record** (§4.2) for a record element, a union value (below) for a union element, a relation value for a relation or array element, the §4.4
encoding for a scalar element. When the element type is nullable, each element is preceded by one byte, 0 = null or 1 = value, and a null element has nothing after that byte |

1. A `list` relation keeps its elements in order. A `bag` relation stores them in insertion order and promises no
   order.
2. Element columns are stored in declared order. A nested relation has no key and no MVCC header: it is versioned
   with the row that holds it, and an update to any element is an update to the containing column.
3. Nesting is recursive: an element column of type `relation` is a relation value inside that record's variable
   area.

A **record value** (a column, field or element of record type) is a record (§4.2) over the type's fields, in
declared order. A record column is always variable-width, even when all its fields are fixed-width.

A **union value**: a `u16` discriminant (the variant's 0-based index in the descriptor, `query-tree.md` §2.4), then
the payload, a record value of the variant's payload type. A payload of type `{}` is zero bytes, so an enum's
value is its two-byte discriminant. A union column is always variable-width. A relation whose element type is a
union is how tagged-union elements are stored.

### 4.6 Key encoding (order-preserving)

Keys MUST compare correctly with `memcmp`, so that prefix compression, `head` and suffix truncation work on bytes.

| type | encoding |
|------|----------|
| `intN`, `date`, `time`, `timestamp`, `timestamptz` (any precision), `decimal` p ≤ 38, `money`, `interval_ym`, `interval_dt` | big-endian with the sign bit inverted |
| `bool`, `uintN` | big-endian unsigned |
| an enum: a union whose payloads are all `{}` | its discriminant as a big-endian `u16`, so keys order by declaration order (`query-tree.md` §3.3) |
| `float32`, `float64` | big-endian bits; when the sign is 1 invert all bits, else invert the sign bit. −0 MUST be stored as +0, and every NaN as the one canonical quiet NaN, which sorts last; a primary-key row keeps −0 and a NaN's own bits in the column's copy (§4.2) |
| `uuid` | the 16 bytes |
| `interval` | months, days, microseconds, each as `iN` above |
| `text`, `bytes` | the bytes with each 0x00 escaped as 0x00 0xFF, then the terminator 0x00 0x00 |
| `varchar(n)`, `varbinary(n)`, `binary(n)` | as `text` and `bytes` |
| `char(n)` | the value **padded** to `n` code points, as `text`: padded values of one length order by code points exactly as PAD SPACE compares them (`query-tree.md` §2.8 rule 4) |
| `numeric`, `decimal` 39 ≤ p ≤ 1000, `decfloat` | a class byte: 0x00 −∞, 0x01 negative, 0x02 zero, 0x03 positive, 0x04 +∞, 0x05 NaN. A non-zero finite value, normalised to digits `d₁d₂…dₖ` (`d₁ ≠ 0`, no trailing zero) and exponent `E` with value `0.d₁…dₖ × 10^E`, follows with `E` as a big-endian `i32` with the sign bit inverted, then the digits in pairs, each pair `10a + b` (the last padded with 0) written as the byte `pair + 1`, then 0x00; for a negative value every byte after the class byte is inverted. Equal values of different scales or cohorts encode alike, so a key holds no display scale: decoded alone, a `numeric` key gives the least scale that holds its digits, and a primary-key row keeps the value's own display scale in the column's copy (§4.2). A `decimal` key decodes at its type's scale, which every stored value of the type has (§4.4), so it gives back every stored value |
| `timetz` | the UTC time (µs minus offset × 10⁶) as a big-endian `i64`, then the offset as a big-endian `i32`, each with the sign bit inverted |
| `inet`, `cidr` | the family byte, the address with the bits past the prefix zeroed (4 or 16 bytes), the prefix length, the whole address |
| `macaddr`, `macaddr8` | the octets |
| `bit(n)`, `varbit(n)` | the packed bytes escaped and terminated as `bytes`, then the bit count as a big-endian `u32` |
| array | for each element 0x01, then (when the element type is nullable) 0x00 for null or 0x01 and the element's key encoding, or just the element's key encoding; then 0x00 |
| record | each field's key encoding in order, a nullable field prefixed as rule 1 prefixes a nullable component |
| range | 0x00 for empty; else 0x01, the lower bound (0x00 when −∞, else 0x01, the value's encoding, then 0x01 inclusive or 0x02 exclusive), the upper bound (0x01, the value's encoding, then 0x01 exclusive or 0x02 inclusive; or 0x02 when +∞) |
| multirange | each range as 0x01 and its range encoding, then 0x00 |
| `jsonb` | a rank byte (0x01 null, 0x02 string, 0x03 number, 0x04 boolean, 0x05 array, 0x06 object), then: a string as `text`; a number as `numeric`; a boolean 0x00 or 0x01; an array its count as a big-endian `u32` and each element; an object its member count as a big-endian `u32` and each key (as `text`) and value, in stored order |
| a domain, a distinct type | the base's or source's encoding |

1. A nullable component of a secondary-index key is prefixed with 0x00 for NULL (nulls first) or 0x01 for a
   value. Primary-key columns are NOT NULL and have no prefix.
2. A descending component has every byte of its encoding inverted, prefix included.
3. A composite key is the concatenation of its components.
4. A character string component compares by binary UTF-8 under `ucs_basic`, the default. A component under
   another collation (`query-tree.md` §2.21) stores its Unicode Collation Algorithm sort key (for `char(n)`, of
   the padded value) in the `text` encoding above, then the string itself (padded for `char(n)`) as the type's
   encoding above, and sets `key_spec` flag bit 2. Keys so order by the collation and, where it weighs two
   strings alike, by code point, which is the collation's deterministic order (`query-tree.md` §2.21 rule 4),
   and the string reads back from the key; a key whose sort key is not its string's is `data_corrupted`. Under
   a nondeterministic collation (`query-tree.md` §2.21 rule 7) the key is laid out alike, and the string is
   payload: order and uniqueness compare the sort key alone. A secondary index meets this by comparing its
   entries as values under the collation (`ix_cmp`), which reads the sort key's order and ignores the string
   where the keys tie, so no component boundary is needed in the stored bytes. The primary key's B+tree
   orders whole key bytes, which keep every equal key adjacent: two keys equal under the collation share
   their **equality prefix** — the components before the first nondeterministic one, then that
   component's escaped and terminated sort key — so a new key is unique when no row in the range of
   keys beginning with that prefix has an equal key. Where the nondeterministic component is a lone or
   last character string, every key in the range is equal and the range alone decides; otherwise each
   key in it is compared by its **equality key** (the key with each such string encoded as its sort key
   alone). The insert checks only that range, so the cost is one extra seek, and an equality or ordering
   under the component's own collation narrows a scan by the same prefix, as an index key's would. The
   same holds of each character string inside an array component, whose rows are compared by equality
   key over the range of the components before it. The collation is the key column's
   declared one for a primary key, and the index key's own, else its column's, for an index (`ddl.md`
   §2.3 rule 4); the collation's name is in the catalog, and the sort key is computed by the pure-sysl UCA implementation TernDB links (the `unicode` package,
   github.com/sysl-lang/unicode, whose tables are generated from the versions below), so a key never changes under
   a host library upgrade. This format pins **Unicode 18.0.0**
   (the Unicode Character Database used for normalization), the **UCA / DUCET 18.0.0** root table (UTS #10
   revision 55, `allkeys.txt` of `https://www.unicode.org/Public/18.0.0/uca/`) and **CLDR 49** (released
   2026-10-22, the CLDR release for Unicode 18, whose root collation orders every character as DUCET 18.0.0
   does) for the root order and the locale tailorings. Changing any of the three is a format change: every
   collated index is rebuilt.
   Relation values (`bag`, `list`, so multisets), `json`, `xml`, structured types, and unions other than enums
   MUST NOT be key components; a record is one only when every field could be, and an array only when its
   element could be. A bad component is refused
   when the index is defined (`Q6005`).
5. A key component that is an expression (`ddl.md` §2.5) is encoded by its result type, as a column of that type
   would be.

### 4.7 In-place versus out-of-line

1. When the key plus encoded value of an entry is at most **4,000 bytes**, the entry MUST be stored inline.
2. Otherwise the writer MUST move variable columns out of line, **largest first**, considering only columns whose
   encoding is at least 256 bytes, until the entry is at most 4,000 bytes. If that cannot be achieved, the write
   MUST fail with `entry_too_large`. (Fixed areas alone cannot exceed the limit for any table the catalog accepts; `CREATE TABLE` MUST
   refuse a table whose fixed area plus maximum key exceeds 3,000 bytes.)
3. An out-of-line column's bytes in the variable area are a 32-byte **stub**:

| off | size | field |
|----:|-----:|-------|
| 0  | 8 | `first_pid`: the head of its overflow chain |
| 8  | 8 | `raw_len`: the length of the value before compression |
| 16 | 8 | `stored_len`: the length in the chain |
| 24 | 4 | `raw_crc`: CRC32C of the uncompressed value |
| 28 | 1 | `codec`: 0 none, 1 LZ4 block, 2 Zstandard frame; others reserved |
| 29 | 3 | reserved |

4. A nested relation value is moved out of line whole. Its chain holds exactly the §4.5 encoding.

### 4.8 Overflow chains

An overflow page:

| off | size | field |
|----:|-----:|-------|
| 0  | 32 | common header, `type` 0x04, `owner` = the table's oid |
| 32 | 8  | `next_pid`, 0 at the end of the chain |
| 40 | 4  | `used`: payload bytes in this page (1–16,336) |
| 44 | 4  | reserved |
| 48 | 16336 | payload |

1. The value is compressed as a whole by `codec`, then cut into pages in order. A writer SHOULD compress a value of
   2 KiB or more with LZ4, and SHOULD store it uncompressed when compression saves less than 1/8.
2. **A chain is immutable.** It is written once, when its value is written, and is never modified. An update
   writes a new chain, and the old chain is freed by purge once the undo record that names it is truncated (§5.6).
   *Rationale:* an old version's stub in the undo log stays valid with no copy of the value, as with InnoDB's
   externally stored columns.
3. A reader MUST verify `raw_crc` after decompression.
4. **Large values go to the WAL in full.** v1 logs every overflow page of a new chain with `OVERFLOW_WRITE`
   (§6.4), so a large value is written twice, as in Postgres and InnoDB. A chain is never synced directly in
   place of its log records.
5. **A chain is written in its row's mini-transaction**: the `PAGE_INIT`s and `OVERFLOW_WRITE`s of every new chain
   of a row write, and the leaf change that stores their stubs, are one mini-transaction, so recovery never sees a
   stub without its chain nor a chain without its stub. A mini-transaction is at most 2²⁶ bytes (§6.3), so the new
   chains of one row write MUST together hold at most **60 MiB** (62,914,560 bytes) of stored value; a larger write
   fails with `entry_too_large` (D2002) and changes nothing. A schema-changing update that keeps an out-of-line
   value writes it to a new chain, so every chain is named from exactly one place.
6. A large nested relation is one such value: v1 has no per-element storage for it (form 1 of §4.5 is not
   written), so updating one element writes a new chain for the whole value (`isolation.md` §4.5).

### 4.9 Secondary indexes

A secondary index is a B+tree (node `flags` bit 3) whose entries **point at the primary key**, never at a page.

1. Every entry's key, in a unique index as in any other, is (index columns ‖ primary key), so that a deleted row's
   entry, which an older snapshot may still read through, and a new row's entry for the same value coexist (Q380).
   Its value is the 8-byte address of the newest SECONDARY undo record that changed it (§5.2). A uniqueness check
   reads the range of entries that begin with the new value's equality prefix (§4.6 rule 4) and judges each
   entry's row; an entry with a NULL component never conflicts (`ddl.md` §2.5 rule 2), as in the SQL standard and
   Postgres.
2. Secondary entries carry no transaction fields. An update that changes an indexed column delete-marks the old
   entry (slot `flags` bit 0) and inserts the new one. A reader that finds an entry fetches the clustered row,
   rebuilds the version its snapshot sees, and keeps the entry only when that version's index columns equal the
   entry's.
3. A secondary leaf's `extra` is `max_txn`: the highest transaction id that has modified the leaf. A reader whose
   snapshot sees every transaction ≤ `max_txn` MAY trust the leaf's non-delete-marked entries without the clustered
   lookup (an index-only scan).
4. A delete-marked entry is removed only by purge (§5.6). Rollback restores an entry from its SECONDARY records.

*Rationale:* pointing at the key means a page split or a row's move never touches any secondary index (InnoDB,
LeanStore). The extra lookup is the price, and rule 3 avoids it for cold data, as InnoDB's `PAGE_MAX_TRX_ID` does.

---

## 5. The undo log

### 5.1 The undo space

The undo log is one append-only byte space, written through per-core **lanes** (rule 3). An **undo address** is a
`u64` byte position in it. Undo page n holds addresses [n × 16384 + 32, (n + 1) × 16384). An address whose low 14
bits are below 32 is invalid. Addresses increase within a lane's pages and are never reused.

An undo page:

| off | size | field |
|----:|-----:|-------|
| 0  | 32 | common header, `type` 0x05, `owner` 0 |
| 32 | 16352 | records, packed |

1. Undo pages are ordinary pages: buffered, checksummed and written under the WAL rule. **They have no allocation
   bitmap** (§3.7 rule 4): the log is freed by truncation (§5.5), never page by page. Every byte appended to
   one is covered by an `UNDO_APPEND` redo record (§6.4). **The undo log is never synced at commit**; it is
   recovered from the WAL. This is InnoDB's design, and it keeps one sync per commit group.
2. A record MUST NOT span undo pages. The unused tail of a page MUST be covered by a PAD record (kind 0). A PAD
   is its `len` and `kind`, 3 bytes at least, and its other bytes MUST be zero. A writer MUST NOT leave a tail
   of 1 or 2 bytes: a record that would leave one goes to the next page instead.
3. **Lanes.** Each core appends to its own lane: the undo page it currently owns, where it places records with no
   synchronisation. A lane takes its next page from the global undo high-water mark by one atomic fetch-and-add of
   a whole page, and covers the unused tail of the page it leaves with PAD (rule 2). A transaction's records need
   not be contiguous and may lie in several lanes. The truncation horizon (§5.5) is therefore the minimum over the
   lanes: `undo_low` advances past a page only when every lane's records below it qualify.

### 5.2 Undo record format

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 0  | 2 | `len` | the total length of the record |
| 2  | 1 | `kind` | 0 PAD, 1 INSERT, 2 UPDATE, 3 DELETE, 4 LOCK, 5 SECONDARY (index-entry change); others reserved |
| 3  | 1 | `flags` | bit 0 = the old version had `DELETED` set; bit 1 = an old value is out of line; bit 2 = the old version had `LOCK_ONLY` set; bits 3–7 reserved |
| 4  | 2 | `old_schema_version` | |
| 6  | 2 | `key_len` | |
| 8  | 8 | `txn` | the transaction that made the change |
| 16 | 8 | `prev_version` | the old version's `undo` field: the next link of the **version chain** |
| 24 | 8 | `txn_prev` | this transaction's previous undo record: the link of the **rollback chain** |
| 32 | 8 | `prev_txn` | the old version's `txn` field |
| 40 | 8 | `oid` | the table |
| 48 | key_len | key | the row's encoded primary key |
| … | … | payload | by kind, below |

Payloads:

- **INSERT**: none. The previous version is "absent".
- **DELETE**, **LOCK**: none. The old row's contents are unchanged in the leaf; only its header changed.
- **UPDATE**: `n` u16, then n × (`ordinal` u16, `is_null` u8, `len` u32, the old encoded bytes). `is_null` is 0
  for a value, 1 for NULL (`len` 0), and 2 for an out-of-line old value, whose bytes are its 32-byte stub (`len`
  32); other values are corrupt. An out-of-line old value is recorded as its stub, never copied. Ordinals are the stored-column numbers of §4.2 in
  `old_schema_version`, so a primary-key column's copy is versioned like any column. An update
  that writes the row in a different schema version from the one it replaces MUST list every stored column of
  `old_schema_version`, so that applying the record backward rebuilds the old version whole (`ddl.md` §5.4).
- **SECONDARY**: `index_oid` u64, then the index entry's key (at most 1,024 bytes). It records one change to an
  entry (Q381): `flags` bit 4 = the entry was absent and is inserted; bit 3 = the change delete-marks the entry;
  bit 0 = the entry was delete-marked before (the change clears the mark). Exactly one of the three holds; bits
  1–2 and 5–7 are reserved. `prev_version` is the entry's value before the change (0 for an insert) and
  `prev_txn` is 0; any other shape is `data_corrupted`. Rollback removes an inserted entry, or puts back the
  entry's earlier mark and value; purge uses it to remove a delete-marked entry (§5.6). The record is logged before
  the entry changes, and the entry's change stores the record's address as its value in the same mini-transaction
  (§6.9, Q700).

**Lock-only old versions** (flag bit 2). A LOCK, UPDATE or DELETE written over a row whose `LOCK_ONLY` is set (a
lock taken over a committed lock, or a write over a locked row) sets bit 2, so that the old version it rebuilds
is known to be lock-only: its `txn` (the record's `prev_txn`) is a locker, not the version's writer. Bit 2 is
never set with bit 0 (a ghost is never locked) nor on an INSERT, and a LOCK never sets bit 0; any of these is
`data_corrupted`. A LOCK record is written only by a transaction that does not already hold the row: one that
wrote or locked it writes nothing more. A LOCK is a write lock like any other while its transaction is active
(§4.1): a writer finding it waits, and the first-updater-wins rule (`isolation.md` §4.2) treats it as the row's
lock. It is never a version: the version's writer, which the first-updater-wins rule compares with the snapshot,
is found as §4.1 `LOCK_ONLY` says, skipping every LOCK record whose bit 2 is set.

### 5.3 Chaining

Each record sits on two chains:

1. The **version chain** runs from a row's `undo` field through each record's `prev_version`. Following it walks
   the row's versions from newest to oldest. Along the chain, `txn` strictly decreases in commit order, lock-only
   versions (§5.2 flag bit 2) apart: a locker is not a writer, and its place in commit order says nothing.
2. The **rollback chain** runs from a transaction's newest record through `txn_prev`. Following it undoes the
   transaction in reverse order.

### 5.4 Reconstructing a version

A reader with snapshot S looks up the row in the leaf and copies it under the optimistic latch. Then, starting from
that copy:

1. If S sees the version's writer — `txn`, or with `LOCK_ONLY` the `prev_txn` of the record at `undo`, skipping
   down the version chain past each LOCK record whose flag bit 2 is set (§4.1, §5.2) — the current version is the
   answer: absent if `DELETED`, else the row. A writer whose record lies below `undo_low` is seen by every
   snapshot (§5.5 rule 2).
2. Otherwise, if `undo < undo_low` (§5.5), the database is corrupt. Rule D17 forbids this.
3. Otherwise, read the record at `undo` and apply it backward: INSERT gives "absent"; DELETE clears `DELETED`;
   UPDATE restores the listed columns and `old_schema_version`; LOCK changes nothing in the row. `DELETED` and
   `LOCK_ONLY` are then set as the record's flag bits 0 and 2 say. Then set `txn ← prev_txn` and
   `undo ← prev_version`, and repeat from step 1. A LOCK record found under a version without `LOCK_ONLY`, or
   any other kind under one with it, is `data_corrupted`.

Reconstruction reads the undo log only. It never writes, and it never latches the leaf longer than the copy.

### 5.5 Truncation and the horizon

`undo_low` is the lowest undo address the engine retains. The **horizon** is the commit point before which every
live snapshot sees everything. The engine MAY advance `undo_low` to address A only when every record below A
belongs to a committed transaction that every live snapshot sees, or to a transaction whose rollback has finished
(no row names its records any more), and, on a primary with replica feedback enabled,
every replica snapshot. **Replica feedback is opt-in** (`replica_feedback`, default off): with it a replica reports
its oldest snapshot and may hold back the primary's horizon and `undo_low`, within the bounds of `replication.md`
§7.6; without it the primary purges and truncates regardless, and a replica transaction whose versions that removes
is aborted with `replica_conflict` at the `PURGE_HORIZON` record that announced it (§5.6, §6.11,
`replication.md` §7.5).

1. Truncation deletes whole undo segment files below `undo_low`. It is logged as `UNDO_TRUNCATE` and recorded in
   CONTROL at the next checkpoint. The record is appended before any page or file below the new `undo_low` is
   dropped, and only when `undo_low` advances: a truncation to `undo_low` or below it logs nothing and changes
   nothing (Q645). Truncating the whole log leaves `undo_low` at the first address of the page after the last,
   with no undo page left; that page is the high-water mark, so no address below it is handed out again. The
   lane leaves its page first with a PAD, and recovery counts that PAD as covering the rest of its page, so the
   lane never comes back inside it. Purge frees an UPDATE's old overflow chains in a mini-transaction that also
   carries an `UNDO_TRUNCATE` past that record (§5.6), so after a crash the chains are either still allocated with
   the record above `undo_low`, or freed with it below: no purge frees a chain twice. When the lane's page cannot be
   loaded for its PAD (D15), the page stays, with the lane on it and `undo_low` at the lane's position (Q706).
2. A row whose `undo` is below `undo_low` is visible to every snapshot as it stands. The truncation of its undo
   never rewrites the row. *Rationale:* monotonic addresses make "too old to need history" a single comparison,
   with no per-row cleanup.

**A long transaction pins undo, not tables.** A snapshot that stays open holds `undo_low` back, so the undo space
grows while it lives. The tables do not grow: old versions never sit in a leaf, so scans and index sizes are
unaffected. When undo bytes held above `undo_low` exceed the setting `undo_retention_limit` (default 25% of free
disk), the engine SHOULD abort the transaction holding the oldest snapshot with `resource_exhausted`
(`details.reason = "snapshot_too_old"`, `isolation.md` §5.5) rather than run out of space; `max_snapshot_age`
bounds the same thing by time.
This is the trade InnoDB and Oracle make, and it is why TernDB has no VACUUM.

### 5.6 Purge

Purge walks committed transactions' records in address order, at or above `undo_low` and below the horizon, and
for each one:

- **DELETE**: removes the ghost row from the clustered leaf, if its `undo` still equals this record's address
  (else a later writer has reused the key and the ghost is gone).
- **UPDATE** with an out-of-line old value: frees that value's old overflow chain. A record rolled back to a
  savepoint is off its row's version chain and gave the value back to the row, so nothing is freed for it. An engine
  that does not know which records were rolled back, as after a recovery (§6.9), MUST find out from the version chain
  first (Q740).
- **SECONDARY**: removes the entry it names when the entry is delete-marked and its value is this record's
  address, i.e. this record's mark is the entry's newest change (Q383); an entry changed since is left.
- **DELETE** of a `sys.objects` row whose object has a tree (a dropped table or index, or the discarded tree of a
  failed or superseded rebuild, `ddl.md` §8.11): frees the tree's pages before it removes the ghost. The walk
  descends only into pages that are allocated and whose `owner` is the dropped oid, and frees each page with
  `PAGE_FREE` after its children, one mini-transaction per page. Because an oid is never reused, a walk restarted
  after a crash skips what it already freed. No snapshot can still read the tree, because the record is below the
  horizon. The end of a transaction frees such trees before it purges, and an open frees the ones a crash left
  (§6.9, Q724), so the walk finds nothing left to free.

A record whose page cannot be loaded (D15), its own undo page or a page of the row, entry or overflow chain it names,
ends the walk as a record above the horizon does: `undo_low` advances to it and no further, and the next purge begins
there (Q696, Q707). A tree is freed only once every page naming another can be loaded, the chains its rows name
included, and is kept whole until then (Q697, Q707).

Before purge or truncation acts on any record of a transaction whose commit sequence number exceeds the
`horizon` of the last `PURGE_HORIZON` record, it MUST log a new `PURGE_HORIZON` whose `horizon` covers that
transaction and does not exceed the current horizon. `horizon` never decreases. A replica treats the record as the
point at which its older snapshots conflict (`replication.md` §7.5); one record per purge round suffices. The
engine logs it at the start of a round whose horizon is past the last one, before the walk acts on anything; a
round whose horizon is not past it (one asked for a lower horizon included) uses the last one and logs nothing
(Q646).

Purge then advances `undo_low` past the records it has finished. Purge touches only the rows the log names: it is
work proportional to writes, never a table scan.

---

## 6. The write-ahead log

### 6.1 LSNs

An **LSN** is a `u64` byte position in the WAL stream of one timeline. WAL segment k of a timeline covers LSNs
[k × 2²⁶, (k + 1) × 2²⁶), and LSN L is at byte offset `L mod 2²⁶` in segment `L >> 26`. The first 4,096 bytes of
each segment are its header, so records start at offset 4,096 and the first LSN of a database is 4,096.

### 6.2 Record header (32 bytes)

| off | size | field | meaning |
|----:|-----:|-------|---------|
| 0  | 4 | `crc` | CRC32C over [4, `len`) of the record |
| 4  | 4 | `len` | total length, header included, a multiple of 8 |
| 8  | 8 | `lsn` | this record's own LSN |
| 16 | 8 | `txn` | the transaction, or 0 |
| 24 | 1 | `kind` | §6.4 |
| 25 | 1 | `flags` | bit 0 `MTR_CONT`: more records of this mini-transaction follow. Bit 1 `COMPENSATION`: written by rollback (§6.10) |
| 26 | 2 | `rec_format` | the WAL record format version |
| 28 | 4 | reserved | |

1. Records are 8-byte aligned, padded at the end with zeros that are counted in `len`.
2. A record MUST NOT span WAL segments. A record that does not fit in what remains of a segment is preceded by a
   PAD record that fills the segment. Where fewer than 32 bytes remain, too few for a PAD's header, they are left
   zeros and are not a record: the next record is the next segment's first, at offset 4,096, and a reader skips
   them the same way. A record is therefore at most 2²⁶ − 4,096 bytes.
3. The `lsn` field lets a reader reject a stale record left in a recycled segment, whose position does not match
   its stored LSN.

### 6.3 Mini-transactions and the one-page rule

1. **Every redo record modifies at most one page**, and names it in its payload's first 8 bytes (`pid`).
2. A change that touches several pages (a split, an insert plus its allocation, an overflow chain) is a
   **mini-transaction**: its records are reserved contiguously in the WAL buffer, every record but the last has
   `MTR_CONT`, and recovery applies a mini-transaction only when its last record is present and valid. Its
   records lie in one segment with no other record, PAD included, between them: one that does not fit in what
   remains of a segment starts the next, after a PAD (§6.2 rule 2), so a mini-transaction is at most 2²⁶ − 4,096
   bytes. A PAD inside a mini-transaction is corruption (`data_corrupted`).
3. Latches held for a mini-transaction are released only after its records are in the WAL buffer.
4. **A page that cannot be made is refused before the change begins.** Making room for a new page (creating or
   growing its segment, §2.3) can fail, as on a full disk, and a mini-transaction has no way back once it has
   changed a page. So a change that takes new pages MUST first make room for every page it can take: the right
   half of each node it can split, both halves of a root, a new tree's root, every page of its overflow chains,
   the bitmap page of a segment it opens, and the undo page of the record it logs. If that fails, the change is
   refused with `io_error` (`D4004`), and the pages, the allocation bitmaps, the undo log and the WAL's page
   records are as if it had not begun; only a file record already durable, and a segment longer than it was, can
   remain (Q677). A write of a row makes room for its undo record and its row change together, before either.
   In the same way a change MUST first load every page it reaches, the siblings its merges take included, so that one
   that cannot be loaded (D15) refuses it with nothing changed or logged (Q690).

*Rationale:* the one-page rule is what makes redo partitionable by page (§6.9). Grouping is what makes a structure
change atomic without logical redo. The scheme is InnoDB's mini-transaction.

### 6.4 Record kinds

Page records (payload starts with `pid` u64):

| kind | name | payload after `pid` |
|-----:|------|---------------------|
| 1  | `PAGE_INIT` | `type` u8, `flags` u8, `owner` u64, `format` u16, `level` u16, then the lower and the upper fence of a node, each `len` u16 and its bytes; both are empty (`len` 0) for a page that is not a node |
| 2  | `FPI` | `codec` u8 (0 none, 1 LZ4), `len` u16, the image: the full page **before** the change that follows it |
| 3  | `NODE_INSERT` | `slot` u16, `slot_flags` u16, `key_len` u16, `value_len` u16, key suffix, value |
| 4  | `NODE_DELETE` | `slot` u16 |
| 5  | `NODE_PATCH` | `slot` u16, `n` u16, n × (`value_offset` u16, `len` u16, bytes): an in-place byte change |
| 6  | `ROW_HEADER` | `slot` u16, `txn` u64, `undo` u64, `flags` u16 |
| 7  | `NODE_SLOT_FLAGS` | `slot` u16, `flags` u16 |
| 8  | `NODE_TRUNCATE` | `from_slot` u16, new upper fence (len u16, bytes), new `extra` u64: the left half of a split |
| 9  | `NODE_BULK` | `count` u16, then the entries as `NODE_INSERT` bodies: fills a new node |
| 10 | `NODE_SET_EXTRA` | `extra` u64 |
| 11 | `NODE_COMPACT` | none: deterministic compaction |
| 12 | `OVERFLOW_WRITE` | `next_pid` u64, `used` u32, the payload |
| 13 | `UNDO_APPEND` | `offset` u16, `len` u16, bytes. `pid` is in the undo space |
| 14 | `PAGE_ALLOC` | `page_index` u16 (on a bitmap page) |
| 15 | `PAGE_FREE` | `page_index` u16 |
| 16 | `FORMAT_PAGE` | the whole page rewritten in `format_current` (§7.3) |

Other records (no page):

| kind | name | payload |
|-----:|------|---------|
| 0  | `PAD` | zeros |
| 32 | `TXN_COMMIT` | `commit_time` i64 (µs since epoch, wall clock), `last_undo` u64, `commit_seq` u64 (the commit sequence number `c`, `isolation.md` §4.1; a transaction with an empty write set that wrote undo records, locks only, carries its snapshot, `isolation.md` §5.5), `commit_flags` u64 (bit 0 `CATALOG`: the transaction wrote a catalog tree; others zero) |
| 33 | `TXN_ABORT` | none; written after a rollback completes |
| 34 | `CHECKPOINT_BEGIN` | none |
| 35 | `CHECKPOINT_END` | `begin_lsn` u64, `redo_lsn` u64, `next_txn_id` u64, `next_oid` u64, `undo_low` u64, `undo_high` u64, `last_commit_seq` u64, `purge_horizon` u64 (the `horizon` of the last `PURGE_HORIZON` before it, 0 when none; Q646), `n_txn` u32, n_txn × (`txn` u64, `last_undo` u64, `undo_next` u64) |
| 36 | `FILE_CREATE` | `space` u8, `segment_no` u64 |
| 37 | `FILE_EXTEND` | `space` u8, `segment_no` u64, `new_page_count` u32 |
| 38 | `FILE_DELETE` | `space` u8, `segment_no` u64 |
| 39 | `UNDO_TRUNCATE` | `new_undo_low` u64 |
| 40 | `FORMAT_UPGRADE` | `from` u16, `to` u16 |
| 41 | `FORMAT_MIN` | `new_min` u16 |
| 42 | `TIMELINE_SWITCH` | `old_timeline` u32, `new_timeline` u32, `switch_lsn` u64 (this record's own LSN), `last_commit_seq` u64 (of the old timeline in this history), `promotion_id` 16 bytes (`replication.md` §1.2) |
| 43 | `RESTORE_POINT` | `name_len` u16, name |
| 44 | `PURGE_HORIZON` | `horizon` u64: the commit sequence number below or at which purge and truncation may now act (§5.6) |
| 45 | `SYNC_CONFIG` | `quorum` u8, `n` u8, n × (`name_len` u8, name): the synchronous configuration (`replication.md` §6.2) |

Kinds 0x40–0x4F are reserved for projections. A COMPENSATION record carries, after its normal payload, `undo_next`
u64: the rollback chain position still to be undone.

Every page record's effect MUST be a deterministic function of the page's bytes and the record. A record MUST NOT
depend on another page's contents, on memory addresses, or on the time.

### 6.5 The WAL protocol and full-page images

1. **WAL before data:** a page MUST NOT be written to its segment until the WAL is durable through the end of the
   mini-transaction its `page_lsn` lies in: a page holding part of a mini-transaction the log then loses would break
   D4.
2. **Commit:** a transaction is committed when its `TXN_COMMIT` record is durable, and not before. The commit
   order of transactions is the LSN order of their commit records.
3. **Full-page images:** when a mini-transaction first modifies a page whose `page_lsn` is below the current
   checkpoint's `redo_lsn`, it MUST log an `FPI` of the page before the page's first change record, in the same
   mini-transaction. A freshly initialized page needs none, because `PAGE_INIT` is a full description.
4. Applying a record sets the page's `page_lsn` to the record's `lsn`.

*Rationale:* FPIs on the first change after a checkpoint are Postgres's torn-page defence. They cost one image per
page per checkpoint interval, where InnoDB's doublewrite buffer costs a second write on every flush.

### 6.6 WAL segments

Segment files are named `<timeline:08x>-<first lsn:016x>.twal` and are exactly 64 MiB. The header block:

| off | size | field |
|----:|-----:|-------|
| 0  | 4  | `crc`: CRC32C over [4, 4096) |
| 4  | 8  | `magic`: ASCII `TERNWAL1` |
| 12 | 2  | `wal_format` |
| 14 | 2  | `key_version`: reserved for encryption at rest (§3.1); v1 writes 0 |
| 16 | 16 | `db_uuid` |
| 32 | 4  | `timeline` |
| 36 | 4  | `term`: the failover term, which equals `timeline` (`replication.md` §1.2); a reader MUST treat a segment whose `term` differs from its `timeline` as missing |
| 40 | 8  | `first_lsn` |
| 48 | 8  | `prev_segment_crc`: the CRC of the previous segment's header (0 for the first) |
| 56 | 4040 | reserved |

`first_lsn` is the segment's own first LSN, k × 2²⁶, the one its name carries. v1 writes `wal_format` 1 and
`rec_format` 1; a header whose CRC holds but whose `wal_format` or `key_version` this release does not read, or a
record of a newer `rec_format`, is `format_unsupported`, not the end of the log.

A segment MAY be recycled (renamed and rewritten) only once it is below every retention bound: the checkpoint's
`redo_lsn`, the archiver, every replication slot and any running backup. Before a record goes into a segment, new or
recycled, its header, its preallocation and its name in the directory MUST all be synced.

### 6.7 Group commit and the flush rule

1. Writers reserve WAL space by atomic fetch-and-add and copy their records into the shared buffer. A flusher
   writes the filled, contiguous prefix and syncs it. `durable_lsn` is the end of the longest contiguous prefix
   known to be synced.
2. A commit at `synchronous = on` MUST NOT be acknowledged until `durable_lsn` ≥ the end of its commit record. At
   `synchronous = off`, which is TernDB's asynchronous commit (`isolation.md` §6), it MAY be acknowledged before;
   the flush rule is otherwise unchanged, so a crash loses only a WAL suffix. Appending, and so committing, goes on
   while a flush runs: the next flush makes durable together every commit that arrived during it.
3. **No flush rewrites a durable block.** A flush that ends in the middle of a 4 KiB block MUST first pad to the
   block boundary with a PAD record, and the next flush starts in a fresh block. Where fewer than 32 bytes
   remain before the boundary, the PAD runs through the following block as well. *Rationale:* a torn rewrite of a
   partly durable block would destroy commits already acknowledged, which Postgres and InnoDB risk by rewriting
   their last log page. Padding costs at most 4 KiB per sync, which a group amortizes. An open, before its first
   flush, writes the last flush again, byte for byte (§6.9): a torn rewrite of equal bytes changes none of them.
4. Several in-flight writes of one flush MAY complete in any order. `durable_lsn` advances only over a prefix whose
   every block has been written and synced.

### 6.8 Checkpoints

A checkpoint is fuzzy, in the Postgres manner: work continues while it runs.

1. Write `CHECKPOINT_BEGIN` at LSN B, between mini-transactions. From then on the current `redo_lsn` is B, and rule
   6.5.3 is measured against it. No mini-transaction may be open across this step: one that read the older horizon
   and appended its records above B would change a page with no image (Q721).
2. Write every page that was dirty at B (changed by a record below B and not written since), at a rate that spreads
   the I/O, each as it is when it is written. A page freed or truncated away since B is passed over. Then sync every
   segment written to since its last sync, by an earlier checkpoint that failed as well.
3. Write `CHECKPOINT_END` with `begin_lsn` = B and `redo_lsn` = B, and the active-transaction table and counters as
   of B, and make it durable. That makes durable the record that freed each page passed over, too. Then append the
   outcomes as of B to the status files and sync them (§2.4).
4. Write CONTROL with `checkpoint_lsn` = the END record's LSN, `redo_lsn` = B, `undo_low` and the counters, and
   sync it.
5. Only then recycle the WAL segments wholly below B (§6.6).

A checkpoint is **complete** only once step 4 is durable. Recovery always starts from the last complete one.

**The dirty page table** holds each changed page its segment lacks, with its `rec_lsn`, the LSN of the first record
of the mini-transaction that first changed it since it was last written. At step 1 every `rec_lsn` is below B; at
step 4 none may be, so that `redo_lsn` is no later than the lowest `rec_lsn`. It is B and not that lowest value, since
only from B on is each page's first record an `FPI` or a `PAGE_INIT` (D7).

**A failure.** A page write that fails, or a log that does before it, ends the checkpoint: the page stays dirty,
CONTROL is not written, and a later checkpoint writes the page again. A failed sync of a segment or of the log, or
a failed write or sync of CONTROL, stops the engine as well (D14). Where a segment's growth fails its sync, which
refuses only the change that needed the room (§6.3 rule 4), every page written to that segment since its last good
sync is dirty again with the `rec_lsn` it had (Q723).

**Eviction.** A dirty page MAY also be written between checkpoints, or during one, to give its memory to another page.
The write obeys §6.5 rule 1 and carries its checksum as a checkpoint's does, its segment owes a sync, and it never moves
`redo_lsn`. A checkpoint that finds a listed page written this way passes over it, and step 2's syncs cover the write. A
write that fails leaves the page in memory and dirty. Until the segment is synced the engine MUST be able to tell that
such a write was lost: a page that does not read back as it was written, and a growth's sync that fails after it,
stop the engine as a failed sync does (D14), and recovery rebuilds the page from `redo_lsn` (Q732).

**When.** On-disk mode takes a checkpoint 60 seconds after the last one if the WAL grew or a transaction committed
since, after 1 GiB of WAL since the last whatever the time, and at a clean close; a due one is spread over the
server's turns. After a recovery that had pages to redo, the WAL is counted from `redo_lsn` (Q720).

**A clean close** takes a last checkpoint, with nothing running beside it, and its step 4 writes `state` 0: every
page is in its segment and the next open finds nothing to redo. A checkpoint still running is dropped for it. When a
transaction that has written is still open, `state` stays 1, because its undo is still to run (Q710, Q722).

After a recovery, every page that a record at or after `redo_lsn` names is dirty until a checkpoint has written it,
whether redo applied the record or skipped it because the page's `page_lsn` was already as high (§6.9 redo step 3).
Such a page may only read back, the sync of its write having failed (D14), and a checkpoint that passed over it would
move `redo_lsn` past the records that rebuild it. Its write is a new write of the whole page and not a sync alone
(Q715).

### 6.9 Recovery

Recovery runs on open whenever CONTROL `state` is not 0 (clean). An engine MAY run it at every open: after a clean
shutdown it finds nothing to redo and no loser. It has three phases.

**Analysis** (one thread). Read `CHECKPOINT_END` at `checkpoint_lsn` (or start at LSN 4,096 when there is none).
Load its transaction table. Scan forward from `redo_lsn`, maintaining for each transaction its `last_undo` (from
`UNDO_APPEND`) and its `undo_next` (from COMPENSATION records), removing a transaction at its COMMIT or ABORT, and
raising `next_txn_id`, `next_oid` and `undo_high` over every value seen. In detail:

- A transaction enters the table at its first record. Its first COMMIT or ABORT ends it; a later record of
  the same `txn` changes nothing about how it ended (Q532).
- A loser's **resume point** is the `undo_next` of its newest COMPENSATION record when that record's `lsn` is
  above its newest `UNDO_APPEND` of an undo record's start, and otherwise that `UNDO_APPEND`'s position (page
  number × 16,384 + offset). A transaction loaded from the checkpoint's table resumes at its `undo_next` when
  that is non-zero, else at its `last_undo`, until a scanned record of it says otherwise. A resume point of 0
  leaves nothing to undo, only `TXN_ABORT` to write (Q530).
- The checkpoint's counters are lower bounds, raised and never lowered: `next_txn_id` above every `txn` seen,
  `undo_high` to the end of every `UNDO_APPEND`, and `next_oid` above every object id an `UNDO_APPEND` holds
  — the table oid at bytes 40–47 of an undo record (§5.2), and a secondary record's index oid after its key.
  An id from 2⁴⁷ up raises nothing: it is a secondary index's tree id, or all ones, and no object's (Q531, Q716).
- `last_commit_seq` is the **largest** commit sequence among the checkpoint's and every COMMIT scanned, not the
  last COMMIT's: a lock-only commit repeats an older sequence (Q450), so the newest record need not hold the
  largest (Q533).
- `undo_low` is the largest among the checkpoint's and every `UNDO_TRUNCATE`'s `new_undo_low`, and purge's
  horizon the largest among the checkpoint's `purge_horizon` and every `PURGE_HORIZON`'s `horizon`. A record
  lower than the value already found changes nothing; neither ever moves back (Q647, Q648).

**The end of the log** is the first
position where any of these holds: the CRC fails; `lsn` ≠ the position; `len` is less than 32 (0 included), not
a multiple of 8, or runs past the segment; the segment file is missing or too short to hold the record; or its
header fails its CRC, or its `magic`, `db_uuid`, `timeline`, `term` or `first_lsn` is wrong. These are a torn or
unwritten tail, not corruption, except before a position the reader knows was durable (the end of the
`CHECKPOINT_END` it starts from, or a restore's `min_recovery_lsn`): an end before that is `data_corrupted`. A
segment file too short to hold the record ends the log only when it is the last: the records that fit in it are
read, a final page it holds only in part reading as zeros past the file's end; but when the next segment is there
and its header is valid as this log's, the short one is `data_corrupted`, since every segment is preallocated
whole and synced before a record goes into it (§6.6) and no crash leaves one short with a successor. A record whose CRC and `lsn` hold but that does not parse as its kind is `data_corrupted` wherever it lies. A trailing
mini-transaction whose last record lies past the end is discarded whole. Records beyond the end MUST NOT be
applied, even if some of them would validate.

**Redo** (parallel). The dispatcher reads records from `redo_lsn` to the end. A page record goes to worker
`hash(pid) mod N`, so each page's records are applied in LSN order by one worker. File records (`FILE_*`) are
applied by the dispatcher itself after a barrier, before any later page record is dispatched. A file record is
logged before the file change it describes, and the change starts only once the log is durable through the record,
so a failed append or log sync changes no file and a failed change is `io_error` (`D4004`) that redo later completes
(Q671, Q672), the page change that needed it being refused whole (§6.3 rule 4); a segment that already exists, or
already holds the pages asked for, logs nothing and keeps its bytes (Q670). That a segment is there, or is long
enough, may only read back, the sync of its creation or growth having failed (D14). So before either is relied on,
at run time and in redo alike, the directory of an existing segment MUST be synced, and page `new_page_count` − 1 of
one already long enough MUST be written again as it is and the segment synced (Q704); the page pool does so once for
each segment and each growth. With no segment files (the
in-memory mode) redo skips file records (Q673). Its redo is idempotent (Q660): `FILE_CREATE` creates the segment as
an empty file when it is missing and leaves an existing one's bytes untouched; `FILE_EXTEND` grows the segment with zero
pages to `new_page_count` and syncs it when it holds fewer pages, and changes no byte when it holds as many or more,
since a segment never shrinks but by `FILE_DELETE` (Q661). A `FILE_EXTEND` of a segment that does not exist, a
`space` other than 0 or 1, a `segment_no` no PID of the space can name, or a `new_page_count` of 0 or above the
space's segment size (65,536 data, 4,096 undo pages) is `data_corrupted` (Q662). For each page record the worker:

1. reads the page, or takes a zero page if the segment is shorter than it;
2. if the page fails its checks (§3.1) — a torn or misdirected write — and the record is `FPI` or `PAGE_INIT`,
   replaces the page from the record; if the page fails and the record is any other kind, recovery MUST stop with a
   corruption error that names the PID;
3. otherwise applies the record only if `page_lsn` < the record's `lsn`.

**Undo.** Every transaction still in the table is a loser. For each, follow its rollback chain from its resume
point (analysis above), apply each record's inverse as in §5.4, and log that as ordinary page records
flagged COMPENSATION carrying the next `undo_next`. Then write `TXN_ABORT`. The steps of all losers run in one
order: the next step is always the one at the highest position among the losers' current positions, so the
losers' records are undone in the reverse of the order they were appended (undo addresses only grow, D19), as
ARIES undoes in reverse LSN order; a loser whose position is 0 is ended with `TXN_ABORT` at once, those at 0
when undo starts first, in the order analysis met them. The order depends on the positions alone, so a
recovery after a crash during undo takes the remaining steps in the order the interrupted one would have (Q534).
Each step is the run-time rollback's own step (§6.10, Q207). A table or secondary index a loser wrote that the
committed catalog does not name is one a loser created and no reader ever saw: before any step or `TXN_ABORT`,
recovery reads each loser's whole rollback chain for such relations and frees every allocated data page whose
`owner` is one of them, with `PAGE_FREE`, one mini-transaction per page, overflow pages first, then leaves, and then
inner nodes from the lowest level up; the steps on those relations' rows then change nothing (Q538). In on-disk mode it reads
every allocated page to find them, only when there is such a relation; a page that cannot be read or fails its checks
is passed over and stays allocated, and the open goes on (Q711). An undo record is logged in
a mini-transaction before the one that changes its row, so the log can end between them: when a loser's resume point
is its newest undo record and the row is as that record found it (absent for an INSERT, else still naming the
record's `prev_version`), the step changes nothing and logs nothing (Q695). A SECONDARY record is logged before its
index entry changes in the same way, and the same rule holds for the entry (absent for an insert, else still holding
the record's `prev_version` as its value; Q700). Losers' rows stay write-locked by
their `txn` throughout, so the database MAY open for new transactions as soon as redo finishes, with undo running
in the background (as InnoDB does). A crash during undo leaves COMPENSATION records whose `undo_next` keeps undo
from being repeated (ARIES's CLRs).

**What recovery does not give back.** The head of the rollback chain of a transaction that has ended, and which of
its records it rolled back to a savepoint, are in no record: a transaction may have ended before `redo_lsn` with its
undo still above `undo_low`. Nor is it known then whether it committed or rolled back whole, or at which sequence:
it counts as committed at 0, no order holds between two such, and its records are judged as those below.
Nothing needs the head again. Whether a record stands matters to purge (§5.6), and the
rows say it: a row's record stands exactly when its row's version chain holds it. Where the row's table is dropped and its tree
freed, an UPDATE record still names an old overflow chain exactly when the chain's first page is allocated to that
table and no newer record of a committed transaction names it. A structural check holds a recovered transaction
that committed to this: the records that rows and index entries hold are all on the rollback chain of the newest
of them (Q740).

**Dropped relations.** A committed drop frees a tree only once no snapshot can read it, so a process can end between
the two. Every open therefore, after the undo and before it makes any tree, looks at each `sys.objects` row whose
undo record is at or above `undo_low`: a ghost of a dropped table or index stays until its DELETE is purged, which
is never before its tree is freed (one a damaged page kept aside, Q697). Each older version of a row names a `root_pid`; when that page is still
allocated and its `owner` is no tree the committed catalog holds, every allocated page of that owner is freed as a
loser's relation is, the root last, so an open cut short leaves the root for the next to find. A root taken again
since then belongs to an attached tree, and is left (Q724).

**A creation cut short.** The first transaction to commit in a database is the one that writes its first catalog. So
in either mode a log read from LSN 4,096 with no checkpoint and no committed transaction holds no database, whatever
else is in it, and a new one is made over it: the same pages from PID 0, undo from its first address, and
transaction 1 again, logged after the records already there. Each page's first new record is a `PAGE_INIT`, so redo of
both creations gives the second (Q713).

**Opening in on-disk mode** redoes onto the pages the segments hold, each read when a record first names it, with
file records applied to the segments. A segment too short for a page its log names is grown, and the growth logged,
before the engine changes anything. The data space is then the segments' bitmap pages, with those redo changed, and the
undo space runs from analysis' `undo_low` to its `undo_high`; every other page is read on its first use. The horizon of
§6.5 rule 3 is `redo_lsn` before the undo phase changes a page. The transaction table, counters, catalog and trees are as in
memory mode, and the same log and segments recover to the same pages in both. Redo and undo change frames, and no
page is written to a segment until the next checkpoint (§6.8).

**Opening in memory mode** (§8.1) redoes onto zero pages, every page coming from the log. The store
is rebuilt from the redone pages: the data space from each segment's bitmap and the pages it marks allocated; the
undo space from every undo page redo met, `undo_low` at the lowest, then raised to analysis' `undo_low` with
every page wholly below it dropped and the high-water mark at least its page (an `undo_low` past the end of the
undo log is `data_corrupted`; Q647, Q649); the transaction table, each
winner committed at its sequence, each aborted transaction rolled back, each loser active at its resume point, and
of those the log does not name, one from the checkpoint's `next_txn_id` on rolled back (it wrote nothing that
lasted), and one before it seen by every snapshot, with no entry (it ended before `redo_lsn` or wrote nothing, §4.1).
So the table, and the time to make it, are of the size of the log, not of the number of ids ever given out; the
horizon at `last_commit_seq`, with purge's horizon at analysis' (Q537, Q647). The catalog is read back, `next_oid` at least
analysis', and every tree attached at its committed root before undo, since a rollback step finds a row only
through its table's tree; after undo every secondary index is synced and every `build_index` job left `building`
resumed under the transaction whose commit created its index (`ddl.md` §8.9, Q536).

After recovery the engine MUST delete every later segment, and then MUST write a PAD from the end of the log to
the end of its segment and make it durable before it appends. It need not take a checkpoint: `redo_lsn` then stays
where it is, and the next recovery redoes this one's records after those before them (D9). The end here is the start of a trailing mini-transaction that was discarded. *Rationale:* a block
a crashed flush wrote can survive past one it lost, whole and at its own LSN; a PAD only to the next block
boundary would leave it to be read as the log's once new records reach it, and one to the segment's end
overwrites every such block. A later segment may hold such records too, which is why it is deleted rather than
ignored. When the end's segment is itself missing or not this log's, it is deleted and made afresh instead.

**What an open reads is not yet durable.** After a failed sync the operating system may go on serving blocks that
never reached the disk, and count them as written, so that a later sync succeeds without writing them (D14). A
process that starts again without a machine crash reads them as part of the log. So before anything depends on the
log, the open MUST (Q703):

1. delete the later segments, and then sync the log's directory, whether or not it deleted any: a creation, a
   renaming or a removal whose own sync failed only reads back too. This comes before the PAD, after which the log
   leads into the next segment;
2. write the log's **last flush** again, the same bytes at the same offsets as the scan read them, up to the end of
   the log, with the header of every segment that flush began, then the PAD, and sync every segment written.

An earlier flush needs nothing: a flush starts only once every one before it is synced (§6.7), and a log that was
reopened takes a record only once these steps are done. The last flush starts, at the latest, at the end of the last
PAD that has a record other than a PAD after it and that does not reach its segment's end; a PAD to the segment's
end may lie inside a flush, and a PAD followed by nothing but PADs may be what an open whose own sync failed
wrote. Nothing before `redo_lsn`, or before the block holding the checkpoint record CONTROL names, is written again.
The cost is thus one directory sync and about one flush, after a clean close the checkpoint record's own.
The steps may be cut short anywhere and are then done again: a block they were writing holds either what it held or
the same bytes made durable, a torn write mixes equal bytes, and a record that was durable stays so.

### 6.10 Rollback at run time

A rollback at run time is the undo phase for one transaction: the same chain walk, the same COMPENSATION records,
and then `TXN_ABORT`.

A step that gives a row back a longer version may split its leaf. When a page for that cannot be made (§6.3 rule 4),
the rollback ends before the step, and the engine MUST NOT append another record or acknowledge another commit: it
stops as after a failed sync (D14), and the next recovery takes the steps that are left (Q686). Removing an entry
never needs a page: where evening out two nodes would split their parent and its page cannot be made, the nodes are
left as they are (Q687). They are left so too when a rollback or a purge cannot load the sibling it would merge
with. A step whose own undo record, row or entry cannot be read ends the rollback the same way as a page that cannot
be made (Q696). A step that removes a ghost whose DELETE purge has passed goes on when a chain the ghost names cannot
be loaded: the ghost goes, and a later purge frees the chain (Q708).

### 6.11 Backup, PITR and replication

All three consume the WAL defined above, with no second format.

1. **Online backup** copies CONTROL, every segment of the live generation, the status files (§2.4) and the WAL from
   the backup's starting checkpoint `redo_lsn` to the stop LSN. A restore sets `min_recovery_lsn` to the stop LSN,
   and the database MUST NOT accept connections before redo passes it. FPIs make the torn copy of a page that was
   being written during the copy harmless, exactly as for a crash.
2. **PITR** replays archived WAL up to a target: an LSN, a `RESTORE_POINT` or a `commit_time`. It then starts a new
   timeline with `TIMELINE_SWITCH`, so the abandoned future and the new history cannot be confused.
3. **A replica** receives the WAL byte for byte, applies redo continuously and never runs the undo phase. A
   replica's snapshots read undo pages that redo produced, so a replica serves the same versions the primary did.
   Purge and `UNDO_TRUNCATE` arrive in the stream behind a `PURGE_HORIZON` record. A replica with a snapshot older
   than its `horizon` waits up to `max_replay_delay` and then aborts that snapshot's transaction with
   `replica_conflict`; only with opt-in feedback (§5.5) does its horizon hold back the primary's purge. The
   protocol, base backup, promotion and rewind are `replication.md`'s.

---

## 7. Format versioning

### 7.1 What carries a version

| carrier | field | meaning |
|---------|-------|---------|
| every page | `format` | the format this page's bytes follow |
| CONTROL | `format_current`, `format_min` | the database's format range |
| every WAL segment | `wal_format` | the record format of the segment |
| every WAL record | `rec_format` | the record's own format |

The v1 format is 1. A format number increases with every change to any byte layout in this document.

### 7.2 The compatibility promise

1. A release that writes format N MUST read every page in formats N, N−1 and N−2, and MUST replay WAL of formats N
   and N−1. That is enough to recover a crash of the previous release and upgrade in place.
2. A release MUST refuse to open, even read-only, a database whose `format_current` is higher than it knows
   (`format_unsupported`).
3. A release that writes format N MUST also be able to **write format N−1**. It opens a database with
   `format_current` = N−1 read-write and keeps writing pages and WAL in format N−1 until the operator asks for the
   upgrade (`terndb open --upgrade-format`, or the equivalent C-API flag; §7.3). A binary upgrade and a format
   upgrade can therefore be rolled back separately. It is the operator, not the binary, who decides when an old
   release can no longer open the data.
4. A database with `format_current` < N−1 opens **read-only** unless the upgrade is asked for; a write to it is
   `format_read_only`.
5. There is never a dump and restore between formats.

### 7.3 The in-place upgrade

1. Recover fully under the old WAL format, and take a checkpoint.
2. Log `FORMAT_UPGRADE(from, to)`, then write CONTROL with `format_current` = N. From here on every new page is
   written in format N, and every WAL segment in the new `wal_format`.
3. **Lazy conversion:** a page read in an older format is converted to format N in memory. Its first modification
   logs a `FORMAT_PAGE` (or an FPI of the converted image), so the page reaches disk in format N.
4. **Background sweep:** a low-priority task walks every allocated page in PID order and converts each one that is
   still old, through the same `FORMAT_PAGE` path, while the database is online.
5. When the sweep finishes, log `FORMAT_MIN(N)` and set CONTROL `format_min` = N.

A crash at any step is ordinary recovery: the WAL records make each step redoable, and a page is in either format
with its own `format` field saying which.

Schema versions (§3.9) are separate from format versions. An `ALTER TABLE` never changes `format`.

---

## 8. The in-memory mode

### 8.1 What differs

1. Every page lives in a frame allocated from memory. There is no buffer manager on the path: no eviction, no page
   table lookup for child references (every child reference is swizzled), and no page I/O except a snapshot.
2. The frame descriptors, latches, page formats, row format, undo log and MVCC are **identical** to on-disk mode.
   PIDs are still assigned by the allocation bitmaps, which live in memory, so every page has the PID it would have
   on disk.
3. Checksums are computed only when a page is written to a snapshot.
4. Overflow PIDs and table roots resolve through a per-database **page map** (PID → frame). It MUST be a persistent
   radix tree, path-copied on write, so a clone can share it (§8.4).

Per durability setting:

| durability | files written | survives a crash with |
|------------|---------------|-----------------------|
| `none` | none (an explicit `SNAPSHOT TO <dir>` may still write one) | nothing |
| `snapshot` | CONTROL + periodic generations | the last complete snapshot |
| `log` | CONTROL + generations + WAL | every acknowledged commit |

Under `snapshot` durability recovery runs as in `log`, and what it undid is made durable; from then on no
mini-transaction and no transaction end is logged, a commit is acknowledged at once at every `synchronous` level,
and each snapshot writes `durability` 1 into CONTROL. A database switches between `snapshot` and `log` at any open:
the log it holds is recovered first (Q640).

A memory-mode database in `snapshot` or `log` durability snapshots itself every `snapshot_interval_ms` (`c-api.md`
§4.1; 0: never) if it changed since the last snapshot — its WAL grew or a transaction committed — after 1 GiB of WAL
written since the last snapshot whether or not the interval has passed, and on close. Any snapshot restarts both
counts, and so does the open. A snapshot due while a transaction is open is taken; the image holds that
transaction's changes with the undo that removes them (Q209, Q641-Q644).

### 8.2 The snapshot format

**A snapshot is a data generation**: a `data.<g>` and an `undo.<g>` directory in exactly the on-disk layout of §2,
holding every allocated page of both spaces as of one instant. There is no separate snapshot file format.

To take one, fork-free:

1. **Barrier.** Briefly stop page mutation (every writer holds a shared mutation guard for the duration of a
   mini-transaction; the snapshotter takes it exclusively), and record the capture instant: `snapshot_lsn` (the
   WAL end, in `log` mode), the active-transaction table, `next_txn_id`, `next_oid` and `undo_low`. Increment the
   global snapshot epoch E and release the barrier.
2. **Copy-on-write.** The snapshot's page table records the epoch at which each page was last captured: a page still
   waiting to be written is captured below E, and one written or copied is captured at E. A writer about to modify
   a page whose captured epoch is below E MUST first copy the frame's bytes to the snapshotter (or write it itself),
   which captures it at E.
3. **Stream.** The snapshotter writes every allocated page in PID order into the new generation's segments, taking
   each page's pre-E copy where one exists and the live frame (then captured at E) where none does. The page is unswizzled
   and checksummed as in §3.8.
4. **Seal.** It writes a `CHECKPOINT_END` record holding the barrier's active-transaction table and counters, with
   `redo_lsn` = `snapshot_lsn`, appended to the WAL. In `snapshot` mode nothing else is appended after recovery, so
   the seal is the last record and redo from it finds nothing (Q640). It syncs every file of the generation, the WAL
   and the directories, appends the outcomes as of the barrier to the status files and syncs them (§2.4), and only
   then writes CONTROL with `generation` = g, `snapshot_lsn`, `checkpoint_lsn`, `redo_lsn`, the counters and
   `undo_low`. `checkpoint_lsn` is the LSN of the `CHECKPOINT_END` record, while `redo_lsn` stays the barrier's
   `snapshot_lsn`. The previous generation is deleted after CONTROL is durable.

A server streams a running snapshot a bounded number of pages per turn (`step_pages`, 256 by default), its writers
running between turns, and finishes it in the turn that leaves no page (Q665); the snapshot triggers count from the
barrier (Q666). A clean close takes a snapshot that begins after the last commit: a running one is given up, since a
commit made after its barrier is not in it, and in `snapshot` mode not in the log either.

The pages of one generation are therefore the state at a single instant, uncommitted changes included, along with
the undo that can remove them. *Rationale:* a transaction-consistent dump would need a quiescent database; an
instant image plus undo is exactly what crash recovery already handles. HyPer's fork snapshots were rejected
because `fork` stalls on large page tables and doubles memory under heavy writes.

**In `log` mode a snapshot is the checkpoint.** WAL below `snapshot_lsn` MAY be removed once the generation is
sealed. No FPI is ever needed in memory mode, because a generation is written to fresh files and is never live
until it is synced in full, so no page of it can be torn.

### 8.3 Opening, and the promotion invariant

Opening a memory-mode database (in memory mode) loads generation g into frames, then runs recovery exactly as
§6.9 describes: redo from `redo_lsn` (empty in `snapshot` mode), then undo of the transactions in the active table.

**The pages in use.** Only these of a generation are loaded: of the data space, each page its segment's allocation
bitmap marks; of the undo space, each page from the one that holds `undo_low` to the one that holds `undo_high`, both
of the checkpoint CONTROL names. An allocated page that is all zeros was never written and is made by redo. A segment
may hold other pages: a generation that on-disk mode has worked on keeps freed pages and the undo below `undo_low`,
and a crash may have torn any of them. They MUST be passed over, not read as part of the database and not checked.

**Promotion invariant:** a directory written in memory mode, under `snapshot` or `log` durability, MUST open in
on-disk mode with no step its user takes, and MUST then show exactly the committed state memory mode would have
recovered. It holds because the generation is the §2 layout, its pages are in the §3 formats with PIDs and no
swizzled bits, the WAL is the §6 format, and redo over an untorn image with `page_lsn` checks is idempotent. The
reverse (an on-disk database opened in memory mode) MUST also work, as a load of every page in use into frames.

An open asked for the mode that CONTROL's `mode` does not name changes it, and **the mode changes at one atomic write
of CONTROL** (§2.2). Before it the directory is the old mode's and opens in it; after it, the new one's.

*Memory to disk* (Q750). A memory-mode WAL holds no page images, so no page of a memory-mode generation may be written
in place: torn, it could not be restored. The open therefore:

1. Copies the pages in use of generation g into new segments, generation g + 1, and syncs them.
2. Recovers (§6.9) over those copies through the buffer pool.
3. Takes a checkpoint into them: writes every changed page, syncs them and makes its `CHECKPOINT_END` durable.
4. Writes CONTROL with `generation` g + 1, `mode` 0, `durability` 2, `snapshot_lsn` 0 and that checkpoint.
5. Deletes generation g and recycles the WAL below `redo_lsn`.

What steps 2 and 3 log MUST be what recovery in memory mode can redo, since until step 4 that is who would read it.
The status files are the same in both modes: step 3 appends to them as any checkpoint does.
The database need not fit in memory. The files take the space of two generations until step 5.

*Disk to memory* (Q752). The open recovers on disk and takes a checkpoint there; loads the pages in use into frames;
and writes CONTROL with `mode` 1, the `durability` asked for, `snapshot_lsn` = `redo_lsn`, and the same generation and
checkpoint. Until that write, the first change of a page after `redo_lsn` still logs its `FPI` (§6.5 rule 3). No page
of the generation is written again: the first snapshot makes the next one.

A database whose pages in use do not fit in the machine's memory MUST NOT be changed to memory mode: the open is
`out_of_memory` (`C2001`), and the database stays on disk. One that was closed cleanly (`state` 0) is refused before
anything is written when its data pages alone do not fit; another is recovered first and closed cleanly (Q753).

### 8.4 Clones

A **clone** is a new database that starts as an exact copy of another and then diverges.

**Memory mode clones in O(1).** The clone takes the snapshot barrier (§8.2 step 1), shares the source's page map
root and frames, and increments the root's reference count. A frame is immutable while its reference count is
above 1. A writer to a shared frame copies it, and every shared ancestor on its path, before writing (copy-on-write
path copying with reference counts, as in Rodeh's CoW B-trees and LMDB). The copy keeps its PID: the two databases
have separate page maps over the same PID numbers. The clone then rolls back the transactions that were active at
the barrier, as recovery would. The clone's cost is the barrier plus a constant, which is microseconds for a test
fixture of any size.

**On-disk mode clones in O(files).** An on-disk clone MUST take a checkpoint that leaves no dirty page, then
reflink every segment, the WAL from `redo_lsn` and CONTROL into a new directory (`clonefile` on APFS, `FICLONE` on
XFS and Btrfs), with a fresh `db_uuid` written into the clone's CONTROL and segment headers through ordinary logged
page writes on its first open. This is milliseconds, not microseconds, and it fails with `clone_unsupported` on
a filesystem without reflink. Reflink is the only on-disk clone mechanism: on-disk mode has no in-engine
copy-on-write clone, so it keeps no reference counts on disk. A clone of a memory-mode database MAY be promoted like any other.

---

## 9. Durability invariants

These are the properties a deterministic simulation MUST check. The simulation can crash at any instruction, tear
any write at any 4 KiB boundary, drop the unsynced suffix of any file, return an error from any read, write or
sync, and reorder writes issued before one sync. "Recover" means run §6.9 (or §8.3) on what persisted.

**Commit and atomicity**

- **D1.** Every transaction whose commit was acknowledged is present in full after recovery.
- **D2.** No effect of a transaction that did not commit is visible after recovery, including undo records,
  index entries and overflow chains, which purge or rollback MUST reclaim.
- **D3.** After recovery, the committed state equals the state produced by applying the committed transactions in
  the LSN order of their commit records.
- **D4.** A mini-transaction is applied either wholly or not at all. In particular, every B+tree after recovery
  satisfies D20.

**Logging**

- **D5.** No page reaches its segment holding a change of a mini-transaction that ends above the durable WAL end at
  the time of the write.
- **D6.** `durable_lsn` never decreases, and no block wholly below it is ever written again, but
  by an open, with the bytes it already holds (§6.9).
- **D7.** For every page modified after a checkpoint's `redo_lsn`, the first record touching it at or after
  `redo_lsn` is an `FPI` or a `PAGE_INIT`.
- **D8.** Every page record touches exactly one page and depends on no other page's contents.
- **D9.** Redo is idempotent: recovering the same persisted state twice, or crashing during redo and
  recovering again, gives byte-identical pages. Crashing during undo and recovering again gives the pages of
  the undo that was not interrupted, byte-identical but for `page_lsn` and `crc`: the crash leaves the log
  durable to a block boundary (§6.7 rule 3), so the records the next recovery writes have later LSNs.
- **D10.** Parallel redo with any worker count N ≥ 1 gives byte-identical pages to N = 1.

**Torn writes and I/O errors**

- **D11.** A torn data page is always detected (by checksum or PID) before any of its fields is used, and is
  either restored from an FPI or `PAGE_INIT` in the redo range or reported as corruption naming its PID. A torn
  page is never silently used.
- **D12.** A torn or partially persisted WAL tail ends the log at the first invalid record, and loses no
  acknowledged commit.
- **D13.** A torn CONTROL write leaves the other slot valid, and the open uses the newest valid slot.
- **D14.** **A failed sync is fatal.** After any sync of the WAL, a segment or CONTROL returns an error, the engine
  MUST NOT acknowledge any commit that the sync covered, and MUST stop and recover from storage rather than retry
  the sync. (A retried sync may report success over pages the kernel has already dropped.) Those pages may still
  read back, to this process and to the next, so what a file is read to hold MUST NOT be taken as durable after a
  failed sync until it has been written again and synced: the log's last flush and CONTROL's slot at an open (§6.9,
  §2.2), a segment's length before it is relied on (§6.9). A directory's entries have nothing to write again; they
  go through the file system's journal, which stops at a failed write rather than drop it, so a later sync of the
  directory that succeeds covers them.
- **D15.** A read error or checksum failure during normal operation fails the operation that needed the page, with
  an error naming the PID (`io_error`, `D4004`, or `data_corrupted`, `D1001`), and never returns wrong data: a scan
  that fails part way answers the error and not the rows before it as if they were all. Operations that do not need
  the page go on, and one asked again reads the page again (Q690). A page whose checks pass but which is not the
  B+tree node its parent names, not an overflow page of the chain's table, or not an undo page, is `data_corrupted` as
  well (Q706).

**MVCC and undo**

- **D16.** For every snapshot S and every row, reconstruction (§5.4) gives the same version before and after any
  crash and recovery that S survives (a replica snapshot), and the same version at any worker count.
- **D17.** No live snapshot ever needs an undo address below `undo_low`.
- **D18.** After recovery, no row's `txn` names a transaction that is neither committed, nor active, nor a loser
  being rolled back.
- **D19.** Undo addresses, LSNs, transaction ids, commit sequence numbers and object ids are strictly increasing, and survive
  every crash without reuse. (Recovery raises each counter above every value it sees, and the transaction counter
  to `txn_id_limit`, §2.2, since an id may have been given to a client and left nothing to see.)

**Structure**

- **D20.** Every B+tree satisfies: keys strictly increasing within a node; every key within its node's fences;
  `prefix_len` per §3.5; each child's fences equal its parent's bounding separators; all leaves at level 0; and
  every child reference on disk is a PID with bit 63 clear.
- **D21.** Every allocated page is reachable from exactly one place (a tree, an overflow chain, a live undo
  segment, or a bitmap page itself), and every reachable page is allocated. A page lost by a crash between
  allocation and use is a leak that the check MUST report.
- **D22.** Every secondary index entry that is not delete-marked corresponds to a row whose visible version, for
  some live snapshot, has those index columns; and every visible row has its entries in every index whose `state`
  is ready (an index still building is completed by `ddl.md` §8.9).

**Modes and versions**

- **D23.** (Promotion.) For every crash point of a memory-mode database in `snapshot` or `log` durability, opening
  the directory in memory mode and in on-disk mode gives the same committed state.
- **D24.** A sealed generation is never modified, and CONTROL never names a generation that is not fully synced.
- **D25.** A crash at any point of a format upgrade (§7.3) recovers to a database that opens, every page of which
  has a `format` in [`format_min`, `format_current`].
- **D26.** A clone and its source never observe each other's writes made after the clone.

**Outcomes**

- **D27.** After any crash, restart or change of mode, `transaction_status` answers `committed(c)` only for a transaction
  whose commit at `c` recovery kept, and `aborted` only for one it did not keep or that wrote nothing. Any id it cannot
  tell of is `status_horizon_passed`, and none given out in the last 24 hours is (§2.4).

---

## 10. Open questions

The questions this section listed have been answered; the answers, and what to revert for each, are in
`docs/decisions.md` (Q6, Q14, Q23–Q31). None remains open.
