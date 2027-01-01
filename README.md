<p align="center"><img src="docs/assets/terndb-mascot.png" alt="TernDB" width="320"></p>

# TernDB

A relational, ACID database written in [sysl](https://github.com/sysl-lang/sysl). A query result can be a nested relation, so a
GraphQL-shaped answer of users, their posts and each post's comments comes back from one query, planned as one
batched join per level. The native input is a typed query tree, and SQL and GraphQL are front ends that produce it.
One storage engine runs in memory for development and tests, and on disk for production.

TernDB is in design. What runs so far is one program, `terndb`: a psql-like shell that speaks
[TernDB's SQL](docs/spec/sql.md), and an in-memory server over a Unix-domain socket.

## Quick start

On an Apple Silicon Mac, install it with Homebrew:

```
brew install terndb/tap/terndb
```

Or build it from the repository's root, with [sysl](https://github.com/sysl-lang/sysl) 0.20.0 or later:

```
sysl build cli
```

The examples below run a source build, `cli/terndb`; an installed one is plain `terndb`. Run `cli/terndb` for a shell over an in-memory database of its own, which lasts as long as the shell does. Type
statements ending in `;` (they may span lines), `\dt` to list tables, `\d name` to describe one, `\?` for help and
`\q` to quit:

```
terndb=> create table users (id int64 primary key, name text not null, city text);
CREATE TABLE
terndb=> insert into users values (1, 'ann', 'oslo'), (2, 'bob', 'rome');
INSERT 0 2
terndb=> select name from users where city = 'oslo';
 name
------
 ann
(1 row)
```

Every table needs a primary key. Unqualified names are in the schema `public`, which a new database already has.
The shell also runs a statement given with `-c`, or a file with `-f`, and reads a script from standard input:

```
cli/terndb -c "select 1 + 1 as two;"
```

To share one database between shells, start a server in one terminal and connect to it from another:

```
TERNDB_PASSWORD=secret cli/terndb serve --socket /tmp/terndb.sock
TERNDB_PASSWORD=secret cli/terndb --socket /tmp/terndb.sock
```

The server stops on Ctrl-C, and its data goes with it. To keep the data, give it a directory, which is created if
absent and recovered at the next start:

```
TERNDB_PASSWORD=secret cli/terndb serve --socket /tmp/terndb.sock --data ./mydb
```

The database is then kept in page files in that directory, read as they are needed, with every commit in a log and a
checkpoint each minute and at the stop. It may be larger than memory: at most 1 GiB of its pages is held there at
once, or what `--memory-limit <octets>` says. `--mode memory` makes one that is whole in memory instead, with the same
log and a snapshot written each minute and at the stop. A directory keeps its mode until a start names the other:
`--mode disk` or `--mode memory` then changes it, with everything committed in it.

A client logs in as the role `terndb` with the server's
password (SCRAM-SHA-256) and speaks the [native protocol](docs/spec/wire-protocol.md). TCP is served over TLS 1.3
only, given a certificate and its key (`--listen 0.0.0.0:7365 --tls-cert cert.pem --tls-key key.pem`), and a
client there can log in with SCRAM-SHA-256-PLUS, bound to the TLS session. Flags and design: [the server](docs/design/engine.md#the-server) and
[the shell](docs/design/shell.md).

## What it does differently

- **Nested results.** Relation-valued columns are a first-class type at any depth, with tagged-union elements. The
  planner decorrelates each level instead of running a subquery per parent.
- **Trees, not text.** Clients send a typed query tree. Values are always parameters, so injection is impossible by
  construction, and plans are cached by the tree's shape.
- **No VACUUM.** Undo-log MVCC keeps the newest version in place, and old versions go when no snapshot needs them.
- **Serializable by default**, at close to the cost of snapshot isolation.
- **Embedded or server.** The same engine is a library behind a C ABI (`libterndb`) and a server (`terndb`).
- **In-memory mode.** It has the same semantics as the on-disk mode, plus copy-on-write database clones for
  per-test fixtures.

## Specifications

| Spec | Covers |
|---|---|
| [Query tree](docs/spec/query-tree.md) | Node kinds, the type system, parameters, versioning, Substrait |
| [Wire protocol and result format](docs/spec/wire-protocol.md) | The native protocol, and the one nested result encoding used by both the C ABI and the wire |
| [PostgreSQL wire compatibility](docs/spec/pg-wire.md) | The PostgreSQL protocol 3.0 listener for unchanged Postgres clients: startup and SCRAM, the query protocols, type OIDs and text forms, SQLSTATEs, the catalog views, its stages |
| [On-disk format](docs/spec/on-disk-format.md) | Pages, the WAL, undo records, format versioning |
| [Isolation](docs/spec/isolation.md) | What each isolation level guarantees, written as a checkable history model |
| [C ABI](docs/spec/c-api.md) | `libterndb`'s header: handles, threads, sync and async execution, results as bytes or walked, errors, versioning |
| [DDL and the catalog](docs/spec/ddl.md) | Catalog objects, DDL statement trees, the catalog as relations, schema versions and online schema change |
| [SQL](docs/spec/sql.md) | TernDB's SQL dialect: lexical rules, the grammar of the statements it has, and the query or DDL tree each produces |
| [Replication](docs/spec/replication.md) | One primary and streaming read replicas: base backup, the WAL stream, synchronous commit, replica reads, failover with fencing, rewind |
| [Error codes](docs/spec/errors.md) | The one registry of every error code and its name, across all the specs |
| [Decisions](docs/decisions.md) | The answers applied to the specs' open questions, each with what to revert |

## Why "TernDB"?

A tern flies, dives and swims. TernDB works in more than one element too: the sky is memory and the water is disk.
The name is a backronym for *TERN Engine: Relational and Nimble*.

## Licence

MIT. See [LICENSE](LICENSE).
