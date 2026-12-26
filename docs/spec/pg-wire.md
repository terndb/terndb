# TernDB PostgreSQL wire protocol compatibility

**Status:** normative, draft. **PostgreSQL protocol served:** 3.0. **Compatibility level reported:** PostgreSQL 16.

This document defines TernDB's **PostgreSQL listener**: a second front end that speaks the PostgreSQL
frontend/backend protocol, version 3.0, so that unchanged PostgreSQL clients (`psql`, libpq and everything built on
it, JDBC, `avin-lang/pg`) can connect to a TernDB server. It is written against the PostgreSQL 16 documentation,
chapter 55 ("Frontend/Backend Protocol"), cited below as [PG] with its section numbers.

The key words MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are used as in RFC 2119. Text marked *Rationale* explains
a choice and is not itself a rule. Decisions taken while writing this document are rows Q335–Q349 of
`docs/decisions.md`.

## 0. Scope and relation to the native protocol

1. TernDB's **native protocol** (`wire-protocol.md`) is TernDB's own and stays its primary, superior protocol:
   typed query trees in, nested columnar results out, multiplexed streams, credit, typed transaction handles and
   one result encoding shared with the C ABI. This listener exists so that existing tools work; it is never the
   way TernDB's own clients talk to it.
2. **Nothing of TernDB's own depends on this listener.** It is a front end over the same engine: it opens no
   path into the engine that the native protocol lacks, and the native protocol's behaviour never changes to suit
   it. Removing it removes `pg_*.sysl` and the listener settings, and nothing else.
3. **The SQL carried is TernDB's dialect** (`sql.md`), not PostgreSQL's. A statement means here exactly what it
   means in the shell and in `ExecuteSql`. Where PostgreSQL's SQL differs, a client sees the difference (§13 lists
   the known ones). The listener adds no PostgreSQL syntax, with one exception: the session-parameter statements
   `SET`, `SHOW` and `RESET` of the parameters of §4, which configure this listener's session and are answered by
   it (§5.6).
4. **Inside, the listener drives a native session.** Each PostgreSQL connection owns one native server session
   (`session_server.sysl`), created already authenticated (§3.6), to which it sends native requests (`ExecuteSql`,
   `Begin`, `Commit`, `Rollback`, the savepoint requests, `Cancel`) and from whose responses it builds PostgreSQL
   messages. Transactions, isolation, row-lock waits, statement timeouts and cancellation therefore behave exactly
   as the native protocol specifies them.

*Rationale (4): one implementation of the transaction and scheduling rules, and a listener that cannot drift from
them. The cost is an in-process message translation per request, which is small next to parsing.*

## 1. Listeners and transport

1. The listener is **off unless configured**. A server MAY listen on:
   - a **Unix-domain socket** named `.s.PGSQL.<port>` in a configured directory, which is where libpq looks for
     `host=<dir> port=<port>` (`terndb serve --pg-socket-dir <dir>`, port 5432 unless `--pg-port` names another);
   - **TCP** on `127.0.0.1:<port>` (`terndb serve --pg-port <port>`).
   Sockets are opened only by `server.sysl`; the session machine of `pg_session.sysl` opens none (§14).
2. **TLS.** TLS is configured by the native listener's own `--tls-cert` and `--tls-key` (`wire-protocol.md`
   §1.1): the same certificate and key make a second TLS context for this listener, TLS 1.3 only, whose one ALPN
   protocol is `postgresql`. A connection may open with an `SSLRequest` ([PG] §55.2.10). The server answers one
   octet: `S` when TLS is configured and the connection is TCP, and a TLS 1.3 handshake follows, the startup
   continuing inside it; `N` otherwise, and the startup continues in plaintext on the same connection. TLS is
   never offered on the Unix socket. In the handshake after `S`, a client offering ALPN MUST offer `postgresql`
   (refused with the alert `no_application_protocol` otherwise); a client offering no ALPN at all, as every
   libpq before version 17 does, is served.
   - Any octet that arrived after the `SSLRequest` and before the server answered it is refused with `FATAL`
     `W1004` (`08P01`, `received unencrypted data after SSL request`), in plaintext and without the `S`, and
     the connection is closed: such octets cannot be told apart from ones a man in the middle injected
     (CVE-2021-23214). Octets arriving after the `S` are the TLS handshake's and nothing else.
   - A second `SSLRequest`, whatever the first was answered and whether inside TLS or not, is `FATAL` `W1004`.
   - A TLS handshake that fails closes the connection after the TLS alert, if any; no PostgreSQL message is
     sent. A connection inside TLS that closes is ended by the server's close-notify, after its last message;
     a client's close-notify is a `Terminate` (§2 rule 4) once what came before it has been served.
3. A first octet `0x16` (a TLS record: PostgreSQL 17's `sslnegotiation=direct`) starts the TLS handshake
   directly when TLS is configured, the connection is TCP and it is the very first octet (no `SSLRequest` or
   `GSSENCRequest` before it); the client MUST offer ALPN `postgresql`, and one offering another protocol or
   none is refused with `no_application_protocol`, as PostgreSQL 17 refuses it. Anywhere else, and without TLS,
   it is closed without a response.
4. A `GSSENCRequest` is answered `N`; GSSAPI is not served. An `SSLRequest` may follow it, as libpq sends one
   when `gssencmode=prefer` is refused.
5. **Plaintext TCP.** A plaintext startup on TCP is accepted only when the listener is bound to a loopback address
   (`127.0.0.0/8`, `::1`); on any other address it is refused with `FATAL` `W3003` (`28000`) before authentication.
   A non-loopback listener so requires TLS. A loopback listener with TLS configured still accepts a plaintext
   startup (and answers `S` to a client that asks).

*Rationale (5): the native protocol refuses plaintext TCP outright (`wire-protocol.md` §1.1). PostgreSQL clients
default to `sslmode=prefer`, which asks with `SSLRequest` and so gets TLS whenever it is configured, and falls back
to plaintext on `N`; refusing plaintext on loopback would break every local tool run with `sslmode=disable` for no
gain, while SCRAM still keeps the password off the wire.*

## 2. Framing and limits

1. Before the startup completes, a client message is an `int32` length (counting itself) followed by the body,
   with no type octet ([PG] §55.7: `StartupMessage`, `SSLRequest`, `GSSENCRequest`, `CancelRequest`). The length
   MUST be at least 8 and at most **10,000** octets.
2. After it, every client message is one type octet, an `int32` length counting itself and the body. The length
   MUST be at least 4. During authentication a message MUST be at most 10,000 octets; afterwards at most
   `max_message_size`, **16 MiB** unless configured.
3. A length out of range, a body that does not parse as its type ([PG] §55.7), a string without its terminating
   NUL, octets left over after the last field, an unknown type octet, or a type not allowed in the current state
   (for example `Query` before authentication) is **connection-fatal**: the server sends `ErrorResponse` with
   severity `FATAL` (code `W1001` or `W1004`, SQLSTATE `08P01`; `W1003`, `54000`, for a length past the limit)
   and closes the connection. It does not try to resynchronise. An unknown type octet is refused as soon as it
   arrives, before its length, as PostgreSQL refuses it; so a `StartupMessage` or `SSLRequest` sent after the
   startup (its first octet is 0) is refused at once rather than read as the length of a message that never
   comes. A length out of range is refused as soon as its four octets arrive, before the body.
4. A client that closes the connection mid-message, or during any phase, is treated as `Terminate`: the native
   session rolls back every open transaction (`wire-protocol.md` §5.1 rule 3).
5. All integers are big-endian. A string is UTF-8 terminated by one NUL; a string that is not UTF-8 is malformed
   (rule 3).

## 3. Startup and authentication

### 3.1 The startup message

1. `StartupMessage` carries the protocol version and name/value pairs. The server serves **3.0**. A major other
   than 3 is refused with `FATAL` `W1005` (`0A000`). A request for 3.*n*, *n* > 0, is answered with
   `NegotiateProtocolVersion` naming minor 0 and the startup continues at 3.0; so is any parameter whose name
   starts with `_pq_.`, each listed as unrecognised ([PG] §55.2.1).
2. `user` is required; its absence is `FATAL` `W2011` (`28000`). `database` defaults to `user`.
3. `replication` other than `false`/`off`/`0` is refused with `FATAL` `W2018` (`0A000`): this listener serves no
   replication; TernDB's replication is a native-protocol stream (`replication.md`).
4. `client_encoding` MUST be `UTF8` (or `UTF-8`, `UNICODE`, any case) or `SQL_ASCII`, which is served as UTF-8;
   any other is `FATAL` `W2011` (`22023`). `application_name` is kept and reported (§4). `options` (command-line
   style, words separated by spaces: `-c name=value`, `-cname=value` or `--name=value`) sets parameters of §4 as
   `SET` would; an unknown name, a word of another form and a word with no `=` are ignored with no error.
   Every parameter of §4 given in the startup message is set as `SET` would set it; a value the parameter refuses is
   `FATAL` `W2011` (`22023`). Any other name is ignored, as PostgreSQL ignores unknown GUCs it does not know to
   refuse.

### 3.2 Methods

1. **SCRAM-SHA-256** ([PG] §55.3.1, RFC 5802, RFC 7677) is served on every transport. The server sends
   `AuthenticationSASL` listing `SCRAM-SHA-256`, and on a connection inside TLS `SCRAM-SHA-256-PLUS` first, with
   channel binding `tls-server-end-point` (RFC 5929 §4.1), which is what libpq implements. The client answers
   `SASLInitialResponse`; the server `AuthenticationSASLContinue` with the server-first-message; the client
   `SASLResponse`; the server `AuthenticationSASLFinal` then `AuthenticationOk`.
   - The binding is the hash of the server certificate's DER octets (the first of its chain) under the hash of
     its signature algorithm, SHA-256 in place of MD5 and SHA-1. A certificate whose algorithm names no such hash
     (Ed25519, RSASSA-PSS) gets no `SCRAM-SHA-256-PLUS` offer; `SCRAM-SHA-256` is still served.
   - Under `SCRAM-SHA-256-PLUS` the GS2 header MUST be `p=tls-server-end-point` and the final message's binding
     MUST be this connection's; anything else fails authentication (§3.3).
   - Under `SCRAM-SHA-256` the GS2 flag is `n`, or `y` (the client can bind but believes the server cannot).
     When `SCRAM-SHA-256-PLUS` was offered, `y` means the offer was removed on the way, and fails authentication
     (RFC 5802 §6), as PostgreSQL fails it. `SCRAM-SHA-256-PLUS` named when it was not offered is `W3002`.
2. The user name is the startup message's `user`; the SCRAM `n=` attribute is ignored, as PostgreSQL ignores it
   (libpq sends it empty). The nonce, salt and iteration count are the native protocol's (`session_auth.sysl`), and
   the role's verifier is the one the native protocol uses: one role directory serves both listeners.
3. **trust** is served only on the Unix socket, and only when the server is started with `--pg-trust-local`: the
   startup's `user` is logged in with `AuthenticationOk` if that role exists with `login`, and refused as a failed
   authentication otherwise. Trust is never served on TCP.
4. Cleartext passwords, MD5, GSSAPI, SSPI and certificate authentication are not served. A client that cannot do
   SCRAM fails at the first message it cannot answer.

*Rationale (4): MD5 is deprecated in PostgreSQL itself and a cleartext password is never needed when SCRAM is
available to every libpq since version 10.*

### 3.3 Failures

1. An unknown role, a role without `login` and a wrong password are indistinguishable: the exchange runs to its
   end against a decoy verifier, then `FATAL` `W3001` (`28P01`, message `password authentication failed for user
   "<user>"`), and the connection closes. A SCRAM message that does not parse is the same failure.
2. A `database` other than the one the server serves is `FATAL` `W3004` (`3D000`, `database "<name>" does not
   exist`), sent after authentication succeeds, as the native protocol orders it (`wire-protocol.md` §3.4 rule 2).
3. A connection that has not completed the startup within the server's handshake timeout (ten seconds by default)
   is closed without a response.
4. A `SASLInitialResponse` naming a mechanism the server did not offer is `FATAL` `W3002` (`28000`).

### 3.4 After authentication

In order: `AuthenticationOk`; one `ParameterStatus` per parameter of §4 marked *reported*; `BackendKeyData`
(§10); `ReadyForQuery` with status `I`.

### 3.5 Roles

The role is the startup's `user`, looked up in the catalog exactly as a native login is (`ddl.md` §2.10 rule 1).
The bootstrap role is `terndb`; a PostgreSQL client therefore connects with `-U terndb` unless other login roles
exist. Statements run as that role, with its privileges, until `SET ROLE` changes the current role (§5.7).

### 3.6 The native session

Once authenticated, the listener creates its native session already serving (`front_end_session`), as the role
and database it authenticated, with no session defaults; the native handshake is not run, since the PostgreSQL
startup has done its work. The native session's limits are a native server's, except that it has **no idle
timeout**, in a transaction or out of one: a PostgreSQL client has no `Ping` to keep a quiet connection alive
(`wire-protocol.md` §7.4), and PostgreSQL's own `idle_session_timeout` is off by default. The startup deadline
(§3.3 rule 3) ends once `AuthenticationOk` is sent.

## 4. Session parameters and ParameterStatus

1. The listener keeps these parameters per session. *Reported* ones are sent in `ParameterStatus` after
   authentication and again whenever their value changes.

| Parameter | Value | Settable | Reported |
|---|---|---|---|
| `server_version` | `16.0 (TernDB <version>)` | no | yes |
| `server_encoding` | `UTF8` | no | yes |
| `client_encoding` | `UTF8` | `UTF8`, `SQL_ASCII` and aliases (§3.1 rule 4); always reported as `UTF8` | yes |
| `application_name` | the startup's, else empty | any text | yes |
| `DateStyle` | `ISO, MDY` | only `ISO` with `MDY`, `DMY` or `YMD` | yes |
| `IntervalStyle` | `postgres` | only `postgres` | yes |
| `TimeZone` | `UTC` | only `UTC`, `Etc/UTC`, `GMT`, `Z`, `+00`, `00:00` | yes |
| `integer_datetimes` | `on` | no | yes |
| `standard_conforming_strings` | `on` | only `on` | yes |
| `is_superuser` | `on` for the bootstrap role, else `off` | no | yes |
| `session_authorization` | the role | no | yes |
| `default_transaction_read_only` | `off` | no | yes |
| `in_hot_standby` | `off` on a primary, `on` on a replica | no | yes |
| `scram_iterations` | `4096` | no | yes |
| `extra_float_digits` | `1` | an integer −15 to 3 | no |
| `search_path` | `public` | only `public` | no |
| `statement_timeout` | `0` | milliseconds, 0 for none | no |
| `lock_timeout` | `0` | milliseconds, 0 for the server's default | no |
| `transaction_isolation` | the current transaction's, else `snapshot` | no (use `BEGIN ISOLATION LEVEL`) | no |
| `lc_monetary` | `C` (the `money` text form of §8.3 follows it) | no | no |

2. `server_version` begins with `16.0` so that libpq computes `server_version_num` 160000 and clients choose the
   PostgreSQL 16 variant of their catalog queries (§12).
3. A value outside a parameter's set is an `ERROR` `W2011` (`22023`, `invalid value for parameter`); an unknown
   parameter name is `W2011` (`42704`, `unrecognized configuration parameter`).
4. `statement_timeout` and `lock_timeout` are passed to the native requests the session sends
   (`ExecOptions.statement_timeout_ms`, `TxnOptions.lock_timeout_ms`).

## 5. The simple query protocol

### 5.1 Query

1. `Query` carries text that may hold several statements ([PG] §55.2.2). The listener splits it with TernDB's
   SQL parser (`sql_parse`). A lexical or syntax error anywhere in the text is reported before anything runs:
   `ErrorResponse`, then `ReadyForQuery`; inside a transaction block the block becomes failed (§6).
2. Text with no statement (empty, white space, comments, `;`) is answered `EmptyQueryResponse`, then
   `ReadyForQuery`.
3. Statements run one after another, each finishing before the next is sent. A statement that is not
   transaction control, `SET`, `SHOW` or `RESET` is sent to the native session as `ExecuteSql` with its own text
   (the bytes `start ..< end` the parser gives), in the open transaction block if there is one, else in an
   implicit transaction. The native session translates it against the catalog its transaction sees
   (`wire-protocol.md` §4.7 rule 1), so a statement sees the DDL of the statements before it.
4. **Implicit block.** A `Query` with more than one statement, none of them transaction control, sent while no
   block is open, runs inside one transaction the listener opens before the first and commits after the last, so
   the text is atomic, as PostgreSQL makes it. An error rolls it back. A `Query` that holds a transaction-control
   statement runs each statement as written, with no implicit block.
5. The first error ends the `Query`: the statements after it are not run. Then `ReadyForQuery`.

### 5.2 Results

For each statement, in order:

1. If the statement returns rows (a query, `EXPLAIN`, DML with `RETURNING`), `RowDescription` when its
   `ResultHeader` arrives, then one `DataRow` per row of each batch, in text format (§8).
2. `CommandComplete` with the tag:

| Statement | Tag |
|---|---|
| query | `SELECT <rows>` |
| `INSERT` | `INSERT 0 <n>` |
| `UPDATE` | `UPDATE <n>` |
| `DELETE` | `DELETE <n>` |
| `EXPLAIN` | `EXPLAIN` |
| `CREATE TABLE`, `DROP TABLE`, `ALTER TABLE`, `CREATE INDEX`, `DROP INDEX`, `CREATE VIEW`, `DROP VIEW`, `CREATE TYPE`, `ALTER TYPE`, `DROP TYPE`, `CREATE DOMAIN`, `ALTER DOMAIN`, `DROP DOMAIN`, `CREATE COLLATION`, `DROP COLLATION` | the statement's name |
| `CREATE SEQUENCE`, `ALTER SEQUENCE`, `DROP SEQUENCE`, `CREATE ROLE`, `ALTER ROLE`, `DROP ROLE` | the statement's name |
| `GRANT` and `REVOKE` of privileges; of roles | `GRANT`, `REVOKE`; `GRANT ROLE`, `REVOKE ROLE` |
| `CREATE SCHEMA`, `DROP SCHEMA` | `CREATE SCHEMA`, `DROP SCHEMA` |
| `BEGIN`, `COMMIT`, `ROLLBACK`, `SAVEPOINT`, `RELEASE`, `ROLLBACK TO` | `BEGIN`, `COMMIT` (or `ROLLBACK`, §6 rule 4), `ROLLBACK`, `SAVEPOINT`, `RELEASE`, `ROLLBACK` |
| `SET`, `RESET`, `SHOW` | `SET`, `RESET`, `SHOW` |

   `<n>` is the sum of the native `Complete.counts`; `<rows>` is the number of `DataRow`s sent.
3. A result column is named by its record field. A result whose element is not a record has one column named
   `?column?`. `EXPLAIN` has one `text` column `QUERY PLAN`, one row per line of its text rendering
   (`query-tree.md` §15.1).

### 5.3 Terminate

`Terminate` closes the connection; open transactions are rolled back.

### 5.4 Function calls and stray COPY messages

`FunctionCall` is `W2018` (`0A000`) followed by `ReadyForQuery`. `CopyData`, `CopyDone` and `CopyFail` outside a
`COPY … FROM STDIN` (§11 rule 3) are ignored, as PostgreSQL ignores them.

### 5.5 Errors inside a Query

An error reported by the native session keeps its code; the listener maps it (§9). One raised by the listener
itself uses the code its rule names.

### 5.6 SET, SHOW and RESET

1. Before parsing a statement with TernDB's parser, the listener recognises, case-insensitively, `SET [SESSION]
   name { = | TO } value`, `SET TIME ZONE value`, `SET NAMES value` (`client_encoding`), `RESET name`, `RESET ALL`
   and `SHOW name` (and `SHOW ALL`) for the parameters of §4, and `SET LOCAL` in place of `SET`. A value is one
   word, number or single-quoted string, or a comma-separated list of them (`DateStyle`), or `DEFAULT`.
   Parameters are transactional, as in PostgreSQL. In a transaction, explicit or implicit (§5.1 rule 4), a plain
   `SET`, `RESET` or `RESET ALL` lasts past a commit, and a rollback (including the end of a failed block, ended
   by `COMMIT` or `ROLLBACK`, and of a failed implicit block) restores every parameter to its value when the
   transaction began. `SET LOCAL` lasts to the end of the transaction, committed or not, after which the
   parameter has the value the transaction's plain `SET`s and `RESET`s left. `SET LOCAL` outside a transaction
   checks its value, changes nothing and is answered with a `WARNING` notice, `25P01` `SET LOCAL can only be
   used in transaction blocks`, then `SET`. `SAVEPOINT` saves every parameter, both its value now and the one a
   commit keeps; `ROLLBACK TO` restores both and keeps the savepoint; `RELEASE` restores nothing. A reported
   parameter whose value a commit, rollback or `ROLLBACK TO` changes is sent in a `ParameterStatus` before its
   `CommandComplete`; one left unchanged is not.
2. `SHOW name` answers one `text` column named after the parameter (lower case) and one row. `SHOW ALL` answers
   `name`, `setting`, `description` for every parameter.
3. A changed *reported* parameter is followed by its `ParameterStatus` before `CommandComplete`.
4. `SET` inside a failed block is refused like every other statement there (§6 rule 2).
5. `SET ROLE`, `SET LOCAL ROLE`, `RESET ROLE` and `SHOW role` are the role statements of §5.7, not parameters of
   §4; `RESET ALL` leaves the current role as it is.

*Rationale: drivers send these on connect (JDBC's `SET extra_float_digits = 3`, `SET application_name`), and they
configure the PostgreSQL session, which TernDB's dialect has no business knowing about.*

### 5.7 SET ROLE

1. The listener recognises, case-insensitively, `SET [SESSION | LOCAL] ROLE { name | NONE | DEFAULT }` (with an
   optional `TO` or `=` before the value), and `RESET ROLE`. The name is an identifier, folded to lower case
   unless double-quoted, or a single-quoted string kept as written. `NONE`, `DEFAULT` and `RESET ROLE` return to
   the session user. A missing name, or more than one, is a syntax error. The tag is `SET`, or `RESET` for
   `RESET ROLE` and `SET ROLE NONE`.
2. The native session checks the role (`ddl.md` §2.10 rule 11) against the catalog its open transaction sees:
   an unknown role is `Q6003` (`42704`), one the session user may not set `Q6015` (`42501`); either changes
   nothing and, in a block, makes the block failed (§6 rule 2). In a failed block `SET ROLE` is refused with
   `25P02` like every other statement. In a multi-statement `Query` the role applies to the statements after it.
3. A role set in a block is kept by its `COMMIT` and undone by its `ROLLBACK` (or a failed block's `COMMIT`),
   which restores the role current when the block began. `SET LOCAL ROLE` lasts to the end of the block,
   committed or not, after which the role is the one the block's plain `SET ROLE`s left. `SET LOCAL ROLE` outside
   a block changes nothing and is answered with a `WARNING` notice, `25P01` `SET LOCAL can only be used in
   transaction blocks`, and the tag `SET`, as in PostgreSQL.
4. Each `SAVEPOINT` saves the current role and the role a commit would keep. `ROLLBACK TO` a savepoint restores
   both (undoing every `SET ROLE` and `SET LOCAL ROLE` made after it) and keeps the savepoint; `RELEASE` keeps the
   role as it is. A repeated savepoint name refers to the latest one.
5. `SHOW role` answers the current role, or `none` when it is the session user; `SHOW session_authorization`
   stays the session user. No `ParameterStatus` is sent for a role change (`role` is not a reported parameter).
6. Membership is checked only when the role is set: a later revoke leaves the role in force. A current role
   dropped by another connection makes each statement that needs a privilege fail with `42501` until the role is
   reset.
7. The native protocol does not yet offer role switching; a later item will add it.

## 6. Transaction status and transaction statements

1. `ReadyForQuery` carries `I` when no block is open, `T` in a block, `E` in a failed block.
2. An error in a block makes it **failed**: every statement but `COMMIT`, `ROLLBACK` and `ROLLBACK TO` is then
   refused with `W2003` (`25P02`, `current transaction is aborted, commands ignored until end of transaction
   block`) without being run.
3. The transaction-control statements of `sql.md` §6 map onto native requests:

| Statement | No block (`I`) | Block (`T`) | Failed (`E`) |
|---|---|---|---|
| `BEGIN`/`START TRANSACTION` | native `Begin` with the statement's options → `T` | `WARNING` `25001` `there is already a transaction in progress`; stays `T` | `25P02` |
| `COMMIT` | `WARNING` `25P01` `there is no transaction in progress` | native `Commit` → `I` | native `Rollback`, tag `ROLLBACK` → `I` |
| `ROLLBACK` | `WARNING` `25P01` | native `Rollback` → `I` | native `Rollback` → `I` |
| `SAVEPOINT n` | `ERROR` `25P01` `SAVEPOINT can only be used in transaction blocks` | native `Savepoint` | `25P02` |
| `RELEASE n` | `ERROR` `25P01` | native `ReleaseSavepoint` | `25P02` |
| `ROLLBACK TO n` | `ERROR` `25P01` | native `RollbackToSavepoint` | native `RollbackToSavepoint`; success → `T` |

4. A native `Commit` that fails (serialization, a deferred constraint) reports its error, and the block ends:
   `I`. A native `T2002` on commit (committed, quorum not confirmed) is reported as a `WARNING` notice with
   SQLSTATE `01000` and the tag `COMMIT`, since the transaction did commit.
5. A connection that ends with a block open rolls it back.

## 7. The extended query protocol (stage 2)

1. `Parse(name, text, types)` translates one statement: it is sent to the native session as `PrepareSql` with a
   new native handle, and the statement is kept under `name`. Transaction control, `SET`, `SHOW`, `RESET` and
   empty text are kept by the listener only, and run when executed (§5.6, §6). The unnamed statement `""` is
   dropped at each `Parse`; a named statement that already exists is refused. A parse error, or more than one
   statement, is refused by the listener. A declared parameter type is accepted if its OID is `0`, `unknown`
   (705), the OID of the type the front end infers (`sql.md` §2.7, mapped by §8), or in the same category as that
   OID: numeric (`int2`, `int4`, `int8`, `float4`, `float8`, `numeric`) or string (`"char"`, `name`, `text`,
   `bpchar`, `varchar`). Declaring more types than the statement uses is refused. `ParseComplete`.
2. `Bind(portal, statement, formats, values, result formats)` decodes each text value by the parameter's inferred
   type (§8.5), packs the values as the native parameter block and keeps the portal. The unnamed portal `""` is
   replaced by the next `Bind`; a named portal that already exists is refused. A wrong number of values, a `NULL`
   for a type that is not nullable, and any parameter format other than text (`0`) are refused. The result-format
   codes choose text or binary for each result column (§8.4). `BindComplete`.
3. `Describe('S', name)` answers `ParameterDescription` (`pg_type` OIDs of the native `Prepared.params`) then
   `RowDescription` (every format code `0`, since none is bound yet) or `NoData`; `Describe('P', name)` answers
   `RowDescription` (each column with the portal's result format) or `NoData`.
4. `Execute(portal, max_rows)` runs the portal by `ExecutePrepared` with the bound parameters, first opening a
   native implicit `Begin` if no transaction is open. The portal runs to completion on its first `Execute` and
   keeps its rows in memory, as does a portal of `SHOW name` or `SHOW ALL`. Each `Execute` sends at most
   `max_rows` of them (`0`: all). One that sent all `max_rows` it asked for (`max_rows` > 0) ends with
   `PortalSuspended`, even when no row is left, so the end of the rows is reported by the next `Execute`; any
   other ends with `CommandComplete`. For a statement that returns rows the tag's row count is the rows this
   `Execute` sent: `SELECT 1` then `SELECT 0`, `INSERT 0 1` then `INSERT 0 0` for DML with `RETURNING`; `SHOW`
   is tagged `SHOW`. `Execute` sends no `RowDescription`. A large result costs memory in the listener. The
   checks run in PostgreSQL's order (`exec_execute_message`): the portal must exist (`W2020`, `34000`), then a
   failed block refuses every portal but one that ends it (`W2003`, `25P02`), then the portal must be able to run:
   - a portal that returns rows (a query, `EXPLAIN`, DML with `RETURNING`, `SHOW`) runs again by sending the
     rows it has left, none once they are all sent, and ends with `CommandComplete`;
   - any other portal that has run — transaction control, `SET`, `RESET`, DDL, DML without `RETURNING` — is
     refused with `W2019` (`55000`, `portal "<name>" cannot be run`), which inside a block makes it failed;
   - a portal whose `COMMIT` or `ROLLBACK` ended its transaction no longer exists (rule 9): `W2020`.
5. `Close('S'|'P', name)` releases the statement or the portal. Closing one that does not exist is not an error.
   `CloseComplete`.
6. `Sync` commits the run's implicit transaction, or rolls it back after an error, then answers `ReadyForQuery`.
   Inside an explicit block `Sync` ends nothing, and an error makes the block failed (`E`). After an error,
   messages up to `Sync` are discarded ([PG] §55.2.3). Within the implicit transaction:
   - `BEGIN` converts it into the block, which holds what has already run in it;
   - `BEGIN` with options is refused with `25001`, since the transaction has already begun;
   - `COMMIT` and `ROLLBACK` give a `WARNING` `25P01` and then commit it or roll it back.
7. `Flush` sends what is buffered.
8. A native `W2007` (a prepared statement's result type changed) is reported as `0A000` `cached plan must not
   change result type`, as PostgreSQL reports it; the client re-prepares.
9. A portal lasts until it is closed, replaced, or its transaction ends; one bound outside every transaction
   lasts until `Sync` at the latest. A portal outlives the statement it was bound from. A native handle is
   released with `ClosePrepared` once no statement and no portal holds it.
10. The listener's own refusals in these messages:

| Refusal | Code | SQLSTATE |
|---|---|---|
| a named statement that already exists | `W2006` | `42P05` |
| a named portal that already exists | `W2006` | `42P03` |
| a statement that does not exist | `W2005` | `26000` |
| a portal that does not exist, or ended with its transaction | `W2020` | `34000` |
| a portal that has run and returns no rows, executed again | `W2019` | `55000` |
| more than one statement | `Q8016` | `42601` |
| more parameter types than the statement uses | `Q4002` | `08P01` |
| a declared parameter type that does not fit | `Q4003` | `42804` |
| a wrong number of parameter values | `Q4004` | `08P01` |
| `NULL` for a type that is not nullable | `Q4005` | `22004` |
| a binary parameter whose octets are no value of its binary form (§8.5) | `W2021` | `22P03` (or §8.5's) |
| a binary parameter ending before its value does (§8.5) | `W1001` | `08P01` |
| a binary parameter of a type with no binary parameter form (§8.5) | `W2018` | `0A000` |
| a number of result formats other than 0, 1 or the number of columns (§8.4) | `W1001` | `08P01` |
| a binary result column of a type with no binary form (§8.4) | `W2018` | `0A000` |
| at `Execute`, a binary array with no PostgreSQL form (§8.4) | `W2018` | `0A000` |
| any other format code, or an unknown `Describe`/`Close` subtype | `W1001` | `08P01` |
| `BEGIN` with options in the implicit transaction | `W2011` | `25001` |

## 8. Types

### 8.1 OIDs

Every TernDB type that has a PostgreSQL counterpart is sent under that type's OID; a nullable type has its base's.
`typlen` and `typmod` in `RowDescription` are PostgreSQL's for the type.

| TernDB type | PostgreSQL type | OID | `typlen` | `typmod` |
|---|---|---|---|---|
| `bool` | `bool` | 16 | 1 | −1 |
| `bytes` | `bytea` | 17 | −1 | −1 |
| `int8`, `uint8`, `int16` | `int2` | 21 | 2 | −1 |
| `uint16`, `int32` | `int4` | 23 | 4 | −1 |
| `uint32`, `int64` | `int8` | 20 | 8 | −1 |
| `text` | `text` | 25 | −1 | −1 |
| `json` | `json` | 114 | −1 | −1 |
| `xml` | `xml` | 142 | −1 | −1 |
| `cidr` | `cidr` | 650 | −1 | −1 |
| `float32` | `float4` | 700 | 4 | −1 |
| `float64` | `float8` | 701 | 8 | −1 |
| `macaddr8` | `macaddr8` | 774 | 8 | −1 |
| `money` | `money` | 790 | 8 | −1 |
| `macaddr` | `macaddr` | 829 | 6 | −1 |
| `inet` | `inet` | 869 | −1 | −1 |
| `char(n)` | `bpchar` | 1042 | −1 | n + 4 |
| `varchar(n)` | `varchar` | 1043 | −1 | n + 4 |
| `date` | `date` | 1082 | 4 | −1 |
| `time`, `time(p)` | `time` | 1083 | 8 | −1, p |
| `timestamp`, `timestamp(p)` | `timestamp` | 1114 | 8 | −1, p |
| `timestamptz`, `timestamptz(p)` | `timestamptz` | 1184 | 8 | −1, p |
| `interval`, `interval_ym`, `interval_dt` | `interval` | 1186 | 16 | −1 |
| `timetz(p)` | `timetz` | 1266 | 12 | p |
| `bit(n)` | `bit` | 1560 | −1 | n |
| `varbit(n)` | `varbit` | 1562 | −1 | n, or −1 unbounded |
| `decimal(p, s)` (any p), `numeric` | `numeric` | 1700 | −1 | ((p << 16) \| s) + 4, or −1 |
| `uint64`, `int128`, `decfloat(p)` | `numeric` | 1700 | −1 | −1 |
| `uuid` | `uuid` | 2950 | 16 | −1 |
| `jsonb` | `jsonb` | 3802 | −1 | −1 |
| `array<T>` | `T`'s array type (`_int4` 1007, `_text` 1009, …, PostgreSQL's `typarray`) | | −1 | −1 |
| `range<int32>`, `range<int64>`, `range<decimal>`, `range<timestamp>`, `range<timestamptz>`, `range<date>` | `int4range` 3904, `int8range` 3926, `numrange` 3906, `tsrange` 3908, `tstzrange` 3910, `daterange` 3912 | | −1 | −1 |
| `multirange<…>` of the same subtypes | `int4multirange` 4451, `int8multirange` 4536, `nummultirange` 4532, `tsmultirange` 4533, `tstzmultirange` 4534, `datemultirange` 4535 | | −1 | −1 |
| a record of types with a text form | `record` | 2249 | −1 | −1 |

The array types of the multiranges are PostgreSQL's too: `_int4multirange` 6150, `_nummultirange` 6151,
`_tsmultirange` 6152, `_tstzmultirange` 6153, `_datemultirange` 6155, `_int8multirange` 6157; that of `record` is
2287. An array of a type sent as `text` is a `text[]`, 1009.

PostgreSQL has no array of arrays: an array type holds any number of dimensions. An array of arrays, however
deep, is therefore described by the array type of its **innermost** element (`array<array<int32>>` is `_int4`,
1007) and sent as one multidimensional array, in either format.

### 8.2 TernDB-only types

1. A TernDB integer type without a PostgreSQL counterpart is sent as the narrowest PostgreSQL integer type that
   holds every value of it (`uint8` as `int2`, `uint16` as `int4`, `uint32` as `int8`), and as `numeric` where none
   does (`uint64`, `int128`); `decfloat` is `numeric`, whose text form covers its specials (`NaN`, `Infinity`,
   `-Infinity`). No value is ever changed.
2. A nested relation (`bag`, `list`), a union that is not an enum, a record holding either, and a distinct or
   structured type whose representation is one of them are sent as **`text` (OID 25)** in TernDB's compact text
   form (`{field: value, …}`, `[…]`, `variant {…}`), the form the shell prints. They have no binary format.
3. An enum is sent as `text` (OID 25), its value its label. `pg_type` gives an enum type an OID of its own
   (§12.4), which `RowDescription` does not yet send (§12.4.6).
4. A range or multirange whose subtype has no PostgreSQL range type is sent as `text` (OID 25) in its text form.

*Rationale (2): flattening is the listener's job (`wire-protocol.md` §0 rule 2), but a nested value has no faithful
PostgreSQL form, and inventing one in JSON would make one TernDB value print two ways. A client that wants the
nesting uses the native protocol.*

### 8.3 Text format

The text form of a value is PostgreSQL's output form for its type under the parameters of §4. Where it is
TernDB's canonical text form (`query-tree.md` §3.5) the listener sends that; it differs for these types:

| Type | PostgreSQL's form, sent | TernDB's canonical form |
|---|---|---|
| `bool` | `t`, `f` | `true`, `false` |
| `float32`, `float64` | shortest round-trip digits; exponent form `1e+21`, `1e-05` (sign, at least two digits) when the decimal exponent is below −4 or at least 15 (`float64`) / 6 (`float32`); `NaN`, `Infinity`, `-Infinity` | `1e21`, `nan`, `inf` |
| `timestamp` | `2024-01-02 03:04:05.5`; a year ≤ 0 as `<1 − year> BC` | `2024-01-02T03:04:05.5` |
| `timestamptz` | `2024-01-02 03:04:05.5+00` (the session time zone is UTC) | `…T…Z` |
| `date` | a year ≤ 0 as `0044-03-15 BC` | `-00043-03-15` |
| `timetz` | `03:04:05+00`, `03:04:05+05:30` (minutes and seconds of the offset only when not zero) | `03:04:05+00:00` |
| `interval`, `interval_ym`, `interval_dt` | `postgres` style: `1 year 2 mons 3 days 04:05:06.5`, `-1 years`, `00:00:00` | ISO 8601 `P1Y2M3DT4H5M6.5S` |
| `decfloat`, `numeric` specials | `NaN`, `Infinity`, `-Infinity` | as TernDB prints them |
| `money` | under `lc_monetary` `C` (§4): `$1,234.50`, `-$0.05` — `$`, the whole part grouped by `,` in threes, always two fraction digits, a leading `-` before the `$` | as `query-tree.md` §3.5 gives it |

`extra_float_digits` ≤ 0 is accepted and rounds `float64` to 15 + `extra_float_digits` significant digits and
`float32` to 6 + `extra_float_digits` (at least one), as PostgreSQL's `%.*g` does; the exponent form then begins
at that digit count rather than at 15 or 6 (`extra_float_digits` −10: `12345`, `1.2346e+05`). Above 0 the shortest
form is sent.

Infinite `date`, `timestamp` and `timestamptz` values are `infinity` and `-infinity` in both.

### 8.4 Binary format (stage 3)

Result columns and parameters can be sent in binary; how a binary parameter is read is §8.5.

**Choosing the format.** `Bind`'s result-format codes are read as PostgreSQL reads them:

1. no codes: every column is text; one code: it applies to every column; otherwise one code per column, in order.
2. When the statement returns columns, more than one code and a count other than the number of columns is refused
   with `W1001` (`08P01`, `bind message has N result formats but query has M columns`). A statement that returns
   no columns takes any number of codes.
3. A code other than `0` (text) or `1` (binary) is refused with `W1001` (`08P01`).
4. A column requested in binary whose type has no binary form is refused at `Bind` with `W2018` (`0A000`). These
   are the types of §8.2 rules 2–4, and an array or record holding one at any depth.

**Encodings.** A binary value has the layout of PostgreSQL's send function ([PG] `typsend`) for the type it is
sent as, in network byte order. A TernDB type sent under a wider PostgreSQL type (§8.2 rule 1) takes that type's
form. A null has no bytes, as in text.

| Type sent | Binary form |
|---|---|
| `bool` | one octet, 0 or 1 |
| `int2`, `int4`, `int8` | two's complement in 2, 4 or 8 octets |
| `money` | the amount in cents, as `int8` |
| `float4`, `float8` | the IEEE 754 bits |
| `bytea` | the octets |
| `text`, `varchar`, `bpchar`, `json`, `xml` | the text |
| `jsonb` | the version octet 1, then the text |
| `uuid` | 16 octets |
| `date` | `int4` days since 2000-01-01; the infinities are `int4`'s extremes |
| `time` | `int8` microseconds since midnight |
| `timestamp`, `timestamptz` | `int8` microseconds since 2000-01-01 00:00; the infinities are `int8`'s extremes |
| `timetz` | the local time as `time`, then the zone as `int4` seconds west of UTC |
| `interval` | `int8` microseconds, `int4` days, `int4` months |
| `bit`, `varbit` | the length in bits as `int4`, then the bits packed from the high end of each octet |
| `inet`, `cidr` | the family, the prefix length, the `is_cidr` flag, the address length, then the address |
| `macaddr`, `macaddr8` | the 6 or 8 octets |
| `numeric` | the digit count, weight, sign and display scale, then the base-10000 digits |
| array | the dimension count, a has-null flag, the element OID, each dimension's length and lower bound (1), then the elements in row-major order, each with its length (−1 for null) |
| `record` | the field count, then each field's type OID, length (−1 for null) and value |
| range | a flags octet, then each finite bound with its length |
| multirange | the range count, then each range with its length |

`numeric` serves every TernDB decimal type, `uint64`, `int128` and `decfloat`. Its digits, weight and scale are
those of the value's text form (§8.3); `NaN`, `Infinity` and `-Infinity` have no digits and PostgreSQL's special
sign words (the infinities as PostgreSQL 14 and later has them).

**Arrays of arrays** are one multidimensional array (§8.1). An array with no elements has dimension count 0.
PostgreSQL's multidimensional arrays are rectangular, so an array of arrays whose sub-arrays at one level differ
in length, or one holding a null sub-array, has no binary form. Only the value shows this, so it is refused at
`Execute`, not at `Bind`, with `W2018` (`0A000`); the error is handled as any other in the extended protocol
(§7 rule 6).

### 8.5 Parameters (stage 2)

A parameter's type is the one TernDB's front end infers; a client-declared OID is checked against it (§7 rule 1).
A text parameter value is read in TernDB's canonical form for the type, and in these PostgreSQL input forms:

- `bool`: `t`, `tr`, `tru`, `true`, `y`, `ye`, `yes`, `on`, `1` and `f`, `fa`, `fal`, `fals`, `false`, `n`, `no`,
  `of`, `off`, `0`, in any case, with blanks around;
- floating point: `NaN`, `Infinity`, `inf`, each infinity with a sign, in any case, and `e+` in an exponent;
- `interval` (and `interval_ym`, `interval_dt`), in any case, with blanks around (Q565):
  - the `postgres` form: items separated by blanks, optionally led by `@` and ended by `ago`, which negates
    the whole value (`@ 1 hour ago` is `-01:00:00`; `1 year -2 days ago` is `-1 years +2 days`). An item is a
    signed number and a unit, with or without a blank (`1day`, `1 DAY`): `mil` (millennium), `c`, `dec`, `y`,
    `mon`, `w`, `d`, `h`, `m`, `s`, `ms`, `us`, each also by its long and plural names (`millennia`,
    `centuries`, `decades`, `years`, `months`, `weeks`, `days`, `hours`, `minutes`, `seconds`,
    `milliseconds`, `microseconds`) and PostgreSQL's abbreviations (`yr`, `hr`, `min`, `sec`, `msec`,
    `usec`, …); a time `h:mm`, `h:mm:ss[.f]` or `mm:ss.f`, a leading sign negating all of it
    (`-02:03:04.5`); `years-months` (`1-2`); a bare number, which is days before a time (`1 2:03:04`) and
    seconds otherwise (`10` is `00:00:10`);
  - ISO 8601: `P`, then signed, possibly fractional numbers with `Y`, `M`, `W`, `D`, then `T` and `H`, `M`,
    `S` (`P1Y2M3DT4H5M6.5S`, `P1W`, `PT-3S`, `P-1Y-2M`, `P1.5Y`); or the alternative form
    `P0001-02-03T04:05:06`;
  - a fraction spills down as PostgreSQL's does: of a year or larger unit to the nearest month, of a month
    into days at 30 a month, of a week into days, of a day into µs (1.5 years is 1 year 6 mons, 1.5 months
    1 mon 15 days, 1.5 weeks 10 days 12:00); below a day, rounded to a microsecond;
  - a field given twice (`1 day 1 day`), an unknown unit (`1 fortnight`), `''` and `P` are `R0033` (22007); a
    number whose whole part passes `int32` is `R0035` (22015); a result whose months or days pass `int32`
    or whose µs pass `int64` is `R0034` (22008). A qualified interval takes the parts its fields hold
    (`interval_ym` only months, `interval_dt` no months; any other is `R0033`), and a value past its leading
    field's precision is `R0035`;
- `money`, under `lc_monetary` `C` (Q566): blanks around; a `-` or `+` and a `$` in either order (`-$5`,
  `$-5.00`) or parentheses (`($5.00)`) for a negative value; digits grouped by `,` anywhere (`1,234`,
  `1,2,3` is `$123.00`); a fraction rounded half away from zero to a hundredth (`12.345` is `$12.35`); `$`
  alone is zero. Any other text is `R0006` (22P02); a value outside money's range is `R0001` (22003);
- `date`, `timestamp` and `timestamptz` (Q567, Q568): `Y-M-D` with a year of three or more digits, then in
  any order and case, separated by blanks (or a `T` between date and time): a time `h:mm[:ss[.f]]` (`24:00:00`
  is the end of the day, a second of 60 rolls over); a time zone, `Z`, `UTC`, `GMT` or a numeric offset
  `±hh`, `±hhmm`, `±hh:mm[:ss]`, which may follow the time directly; the era `BC` or `AD`
  (`0044-03-15 BC`, `2024-01-01 BC 03:04:05`). Year `Y` BC is TernDB's year 1 − `Y`. A `timestamptz`
  without a zone is in UTC, the session's time zone (§4); a `timestamp` ignores a zone and a `date` a time
  and a zone, as PostgreSQL does. `infinity` and `-infinity` are read as §8.3 gives them;
  - year 0, a month or day that does not exist (`2024-02-30 BC`), an hour past 24, a date before 4714-11-24 BC
    (PostgreSQL's lower limit, Q569), and a timestamp outside TernDB's range are `R0034` (22008); any other
    text that is not TernDB's canonical form either (`abc`, `-0001-01-01`) is `R0033` (22007).

A text that is not a PostgreSQL form is read in the canonical form, so TernDB's own spellings still work
(`-00043-03-15`, `-P1Y` for an `interval_ym`); a PostgreSQL form refused as out of range is not, so
`0000-01-01` is `R0034` as in PostgreSQL rather than TernDB's 1 BC.

A binary parameter (format code 1 in `Bind`, the codes read by the rules of §8.4's result codes) is read in
the binary form of the type `Parse` declared for it, as PostgreSQL reads it with that type's `typreceive`;
with no declaration, `unknown` (705), or the inferred type's own OID, in the inferred type's form (Q591).
The forms are §8.4's: the integers big-endian in their widened PostgreSQL type, `float4`/`float8` as IEEE
bits, `numeric` as base-10000 digits, the date-times from 2000-01-01, `interval` as µs, days and months,
`uuid` 16 octets, `bool` one octet (any but 0 true), text-like types their UTF-8 octets, `jsonb` version 1
then its text, `bytea` its octets, and arrays as PostgreSQL's `array_recv` reads them. The value read is then
converted to the inferred type through its text, as a text parameter is. A NULL is length −1 in either
format. The refusals, each with PostgreSQL 17's message (Q590):

- octets left over once the value is read: `W2021`, `incorrect binary data format in bind parameter N`;
- a value ending early, or an array element's length word missing: `W1001` (`08P01`, `insufficient data
  left in message`), as `pq_getmsgint` refuses it; an element length below −1 or past the octets left is
  `W2021` (`22P03`), `array_recv`'s own check;
- octets that are no value of the type: `W2021`, whose `ErrorResponse` carries PostgreSQL's SQLSTATE for the
  case: `22P03` mostly, `22008` for a `time`, `date`, `timestamp` or `timestamptz` out of range (TernDB's range, so a `time` of 24:00:00 is out of it), `XX000` for a `jsonb` version other than 1,
  `42804` for an array element OID other than the type's, `54000` for an array of more than 6 dimensions or
  more than 134217727 elements; text-like octets that are not UTF-8 are `Q1004`;
- an array whose dimension count differs from the type's nesting is `W2021` (Q593); one whose lower
  bounds are not 1 is `W2018` (Q592); an empty array fits every nesting;
- a type with no binary parameter form (`inet`, `cidr`, `macaddr`, `macaddr8`, `timetz`, ranges,
  multiranges, `bit`, `varbit`, TernDB-only types; Q594) is `W2018` at `Bind`.

## 9. Errors and notices

### 9.1 ErrorResponse

1. A TernDB error is sent as `ErrorResponse` with fields:
   - `S` and `V`: `ERROR`, or `FATAL` for a connection-fatal code (the F column of `errors.md`, and every error of
     §2 and §3);
   - `C`: the SQLSTATE of §9.2;
   - `M`: the first entry's message;
   - `D`: `terndb code <code>`, then one line per detail `key: value` of the first entry, in its order;
   - `P`: for an error with an `offset` detail (a front-end error, `wire-protocol.md` §4.7 rule 4), the 1-based
     character position in the `Query` text, counted from the start of the whole text, not the statement;
   - `H`: absent unless the listener has a hint of its own.
2. Further entries of a native `Error` (validation reports several) follow in `D`, one line each:
   `<code>: <message>`.
3. `NoticeResponse` has the same fields with severity `WARNING` or `NOTICE`.
4. After `FATAL` the server closes the connection; after `ERROR` it continues with `ReadyForQuery` (simple
   protocol) or discards until `Sync` (extended).

### 9.2 SQLSTATE of every code

Every live code of `errors.md` has exactly one SQLSTATE here. Where `errors.md` names a SQLSTATE for a code (its
§1 rule 6) it is the same. `pg_errors_tests.sysl` holds this table, `errors.md` and `pg_sqlstate` to each other,
row for row. The `C` codes are never sent on the wire and are listed for completeness.

| Code | SQLSTATE | Code | SQLSTATE | Code | SQLSTATE | Code | SQLSTATE |
|---|---|---|---|---|---|---|---|
| `Q1001` | `08P01` | `Q1002` | `08P01` | `Q1003` | `08P01` | `Q1004` | `22021` |
| `Q1005` | `08P01` | `Q1006` | `54001` | `Q1007` | `22P02` | `Q2001` | `42P01` |
| `Q2002` | `42P01` | `Q2003` | `42703` | `Q2004` | `42712` | `Q2005` | `42701` |
| `Q2006` | `42P01` | `Q2007` | `42883` | `Q2008` | `42P01` | `Q2010` | `42704` |
| `Q2011` | `42703` | `Q3001` | `42804` | `Q3002` | `42883` | `Q3003` | `42725` |
| `Q3004` | `42804` | `Q3005` | `42804` | `Q3006` | `42883` | `Q3007` | `42883` |
| `Q3008` | `42P10` | `Q3009` | `42000` | `Q3010` | `42804` | `Q3011` | `22003` |
| `Q3012` | `42846` | `Q3013` | `42803` | `Q3014` | `42804` | `Q3015` | `42701` |
| `Q3016` | `54011` | `Q3017` | `42804` | `Q3018` | `42883` | `Q3019` | `22023` |
| `Q3020` | `22023` | `Q3021` | `42704` | `Q4001` | `42P02` | `Q4002` | `08P01` |
| `Q4003` | `42804` | `Q4004` | `08P01` | `Q4005` | `22004` | `Q4006` | `22023` |
| `Q5001` | `42P19` | `Q5002` | `0A000` | `Q5003` | `42809` | `Q5004` | `42P10` |
| `Q5005` | `42701` | `Q5006` | `0A000` | `Q5008` | `42P20` | `Q5009` | `42000` |
| `Q6001` | `0A000` | `Q6002` | `42710` | `Q6003` | `42704` | `Q6004` | `42704` |
| `Q6005` | `42P16` | `Q6006` | `42P17` | `Q6007` | `2BP01` | `Q6008` | `42804` |
| `Q6009` | `42P16` | `Q6010` | `25001` | `Q6011` | `54011` | `Q6012` | `54000` |
| `Q6013` | `42830` | `Q6014` | `42939` | `Q6015` | `42501` | `Q6016` | `42701` |
| `Q6017` | `22023` | `Q6018` | `0A000` | `Q6019` | `42602` | `Q6020` | `0LP01` |
| `Q6021` | `0LP01` | `Q6022` | `54000` | `Q6023` | `55000` | `Q6024` | `55000` |
| `Q6025` | `42939` | | | | | | |
| `Q7001` | `0A000` | `Q7002` | `0A000` | `Q7003` | `0A000` | `Q7004` | `0A000` |
| `Q8001` | `42601` | `Q8002` | `42601` | `Q8003` | `42601` | `Q8004` | `22P02` |
| `Q8005` | `0A000` | `Q8006` | `42704` | `Q8007` | `42P18` | `Q8008` | `42702` |
| `Q8009` | `42803` | `Q8010` | `42P01` | `Q8011` | `42P10` | `Q8012` | `42601` |
| `Q8013` | `42P16` | `Q8014` | `42P21` | `Q8015` | `42601` | `Q8016` | `42601` |
| `Q8017` | `25000` | `R0001` | `22003` | `R0002` | `22012` | `R0003` | `21000` |
| `R0004` | `22004` | `R0005` | `54001` | `R0006` | `22P02` | `R0007` | `21000` |
| `R0008` | `2200H` | `R0009` | `22001` | `R0010` | `22026` | `R0011` | `2202E` |
| `R0012` | `2202F` | `R0013` | `2200M` | `R0014` | `2200N` | `R0015` | `22000` |
| `R0016` | `22000` | `R0017` | `2201B` | `R0018` | `2200L` | `R0019` | `42601` |
| `R0020` | `22000` | `R0024` | `22034` | `R0025` | `22035` | `R0026` | `2203F` |
| `R0027` | `22030` | `R0029` | `10000` | `R0030` | `21000` | `R0031` | `55000` |
| `R0032` | `22003` | `R0033` | `22007` | `R0034` | `22008` | `R0035` | `22015` |
| `T1001` | `40001` | `T1002` | `40P01` | `T1003` | `55P03` | `T1004` | `40001` |
| `T1005` | `57014` | `T1006` | `40001` | `T1007` | `57014` | `T1008` | `53000` |
| `T2001` | `08007` | `T2002` | `01000` | `T2003` | `72000` | `T3001` | `23505` |
| `T3002` | `23514` | `T3003` | `23503` | `T3004` | `23502` | `T4001` | `25006` |
| `W1001` | `08P01` | `W1003` | `54000` | `W1004` | `08P01` | `W1005` | `0A000` |
| `W1006` | `08P01` | `W1007` | `08P01` | `W1008` | `08P01` | `W2001` | `25P01` |
| `W2002` | `25001` | `W2003` | `25P02` | `W2004` | `26000` | `W2005` | `26000` |
| `W2006` | `42P05` | `W2007` | `0A000` | `W2008` | `54000` | `W2010` | `55000` |
| `W2011` | `22023` | `W2012` | `3B001` | `W2014` | `54000` | `W2016` | `54000` |
| `W2018` | `0A000` | `W2019` | `55000` | `W2020` | `34000` | `W2021` | `22P03` |
| `W2022` | `0A000` | `W2023` | `22P04` | `W2024` | `57014` | `W2025` | `42601` |
| `W2026` | `22023` | | | | | | |
| `W3001` | `28P01` | `W3002` | `28000` | `W3003` | `28000` | `W3004` | `3D000` |
| `W4001` | `57P01` | `W4002` | `57P05` | `D1001` | `XX001` | | |
| `D2001` | `54000` | `D2002` | `54000` | `D2003` | `54000` | `D3001` | `0A000` |
| `D3002` | `25006` | `D3003` | `0A000` | `D4001` | `55006` | `D4002` | `3D000` |
| `D4003` | `42P04` | `D4004` | `58030` | `C1001` | `XX000` | `C1002` | `XX000` |
| `C1003` | `XX000` | `C1004` | `XX000` | `C1005` | `XX000` | `C1006` | `XX000` |
| `C1007` | `0A000` | `C1008` | `XX000` | `C1009` | `XX000` | `C2001` | `53200` |
| `S1001` | `25006` | `S1002` | `55000` | `S1003` | `55000` | `S1004` | `55000` |
| `S1005` | `55000` | `S1006` | `42501` | `S1007` | `53300` | `S1008` | `55000` |
| `S1009` | `08P01` | `S2001` | `42704` | `S2002` | `55006` | `S2003` | `55000` |
| `S3001` | `55000` | `S3002` | `55000` | `S3003` | `55000` | `S3004` | `55000` |

A code added to `errors.md` adds its row here in the same commit; a code this table lacks is sent as `XX000`.

Three rows of the table, each following `errors.md` and PostgreSQL:

1. `R0020` (`sql_json_path_error`) is sent with the SQLSTATE its `reason` detail names, PostgreSQL's
   condition of that name as `errors.md` lists it (`sql_json_member_not_found` `2203A`,
   `singleton_sql_json_item_required` `22038`, `undefined_object` `42704`, and the rest of that list).
   An `R0020` without a reason, or with one the list lacks, is sent as `22000`, the general state of
   class 22 (data exception), where all but two of PostgreSQL's SQL/JSON conditions sit.
2. `R0029` (`invalid_xpath`) is `10000`, the XQuery error class `errors.md` names. PostgreSQL reports
   a bad XPath as `10608` (`invalid_argument_for_xquery`) of the same class; `errors.md` names the
   class because `R0029` also covers an XPath that fails as it runs.
3. `R0030` (`more_than_one_xml_item`) is `21000` (`cardinality_violation`), as PostgreSQL reports an
   `xmltable` column path giving more than one value.

## 10. Cancel requests

1. `BackendKeyData` carries a process id, the native connection id taken modulo 2³¹, and a secret key of four
   octets from the operating system's cryptographic generator.
2. A `CancelRequest` arrives on a new connection, before any startup, in plaintext or inside TLS (after `S` or
   direct TLS, as libpq 17 sends it when its own connection used TLS); either may cancel either. The server looks for a PostgreSQL
   connection whose process id and secret match, comparing the secret in constant time; if one is running a
   statement, that statement is cancelled through the native `Cancel` of its stream (`wire-protocol.md` §7.3),
   which ends it with `T1007` (`57014`, `canceling statement due to user request`). Then, match or not, the
   cancelling connection is closed without a response ([PG] §55.2.7).
3. A cancel that arrives when nothing runs has no effect.

## 11. COPY

`COPY` is not part of TernDB's dialect (`sql.md` §8): the listener reads it itself (`pg_copy.sysl`), as it reads
`SET` and `SHOW`, and runs it over native `ExecuteSql`.

1. **Statements.** A statement whose first word is `COPY` is one of
   `COPY table [(column, …)] FROM STDIN [options]`, `COPY table [(column, …)] TO STDOUT [options]` and
   `COPY (query) TO STDOUT [options]`; the table may be schema-qualified. Anything else is `W2025` (`42601`); a
   file name or `PROGRAM` in place of `STDIN`/`STDOUT` is `W2022` (`0A000`). `TO STDOUT` of a table runs
   `SELECT columns FROM table` (`*` with no list); the query must be one statement returning rows (`W2025`).
2. **Options**, PostgreSQL's `[WITH] (name [value], …)` or its older bare words (`BINARY`, `CSV`, `HEADER`,
   `DELIMITER [AS] 's'`, `NULL [AS] 's'`, `QUOTE [AS] 's'`, `ESCAPE [AS] 's'`): `FORMAT text | csv` (default
   `text`), `DELIMITER` (tab in `text`, `,` in `csv`), `NULL` (`\N` in `text`, the empty string in `csv`),
   `HEADER [boolean | match]`, and in `csv` only `QUOTE` (`"`) and `ESCAPE` (the quote). `FORMAT binary` is `W2022`
   (`0A000`); an unknown option is `W2025`; a bad value is `W2026` (`22023`): an unknown format, a delimiter,
   quote or escape that is not one one-byte character, a newline or carriage-return delimiter, a backslash
   delimiter in `text`, `QUOTE` or `ESCAPE` in `text`, a `csv` delimiter equal to the quote, and a `NULL` string
   holding the delimiter or a line end.
3. **`FROM STDIN`'s sub-protocol.** The listener sends `CopyInResponse` (overall format 0, then one format 0 for each
   column of the list, none with no list) and gathers `CopyData` until `CopyDone`. `Flush` and `Sync` meanwhile are
   ignored; `CopyFail` is `W2024` (`57014`, `COPY from stdin failed: <message>`); any other message is `W1001`
   (`08P01`). Either error fails the statement like any other (§5.1 rule 5, §6), and nothing is inserted.
   `CopyData`, `CopyDone` and `CopyFail` that follow are stray (§5.4).
4. **Rows.** At `CopyDone` the data is read whole. `text`: one row a line (`\n`, a `\r\n` taken as one), fields
   split on the unescaped delimiter; a field whose raw text is the `NULL` string is NULL, any other has
   `\b \f \n \r \t \v`, `\` and one to three octal digits, `\x` and one or two hex digits decoded, and `\` before
   any other character stands for it. `csv`: fields may be quoted, holding delimiters and line ends, the escape
   before the quote (or before itself, when it differs from the quote) standing for it; an unquoted field equal
   to the `NULL` string is NULL, a quoted one never is. In both, a line `\.` ends the data, and `HEADER` skips the
   first row. Unreadable data is `W2023` (`22P04`): a backslash ending a line, an unterminated quoted field, a zero
   byte, invalid UTF-8, or a row wider or narrower than the column list (than the first row, with no list). No
   rows answer `COPY 0`. Otherwise the listener prepares `INSERT INTO table [(columns)] VALUES ($1, …, $n)` and
   runs every row through it as one atomic parameter batch (native `ExecutePrepared`) in the open transaction: each
   field is a text parameter read from its column's text form (`sql.md` §5.9 rule 1), a NULL field is a NULL
   parameter, and defaults, identity, constraints and privileges are the `INSERT`'s own, so a NULL into a
   `NOT NULL` column is `Q4005`. The batch is atomic: an error in any row stores none of the rows. Success is
   `CommandComplete` `COPY n`.
5. **`TO STDOUT`.** The query runs; on its result header the listener sends `CopyOutResponse` (format 0, one format
   0 per result column), then with `HEADER` the column names as a line, then one `CopyData` a row, then `CopyDone`
   and `COPY n`. Values are their text format (§8.3). `text` writes NULL as the `NULL` string and escapes `\`,
   the delimiter, `\b \f \n \r \t \v` with a backslash; `csv` writes NULL as the `NULL` string unquoted and quotes a
   value holding the delimiter, the quote or a line end, a value equal to the `NULL` string, and `\.` in the first
   column, doubling the quote and escape characters inside with the escape. An error before the result header
   sends no `CopyOutResponse`; one after it is an `ErrorResponse` in place of `CopyDone`.
6. **Extended protocol.** `Parse` keeps a COPY as a statement the listener runs (§7 rule 1); `Describe` answers
   `NoData`. `Execute` runs it once, in the run's implicit transaction when none is open (a second `Execute` is
   `W2019`); `FROM STDIN` then awaits `CopyData` as in rule 3, and an error discards messages up to `Sync` (§7
   rule 6), `CopyData` among them.

*Rationale: one prepared `INSERT` run as an atomic parameter batch reuses the whole insert path, parses the
statement once however many rows there are, and makes a COPY atomic with no savepoint; the
data is held whole until `CopyDone`, so errors in it are reported there (Q605–Q607).*

## 12. Catalog compatibility

### 12.1 What real clients send

1. **psql** sends no catalog query on connect. Its backslash commands do: `\d`, `\dt`, `\di`, `\dv`, `\dn`, `\du`,
   `\l`, `\dT` read `pg_catalog.pg_class`, `pg_namespace`, `pg_attribute`, `pg_type`, `pg_index`, `pg_constraint`,
   `pg_attrdef`, `pg_description`, `pg_roles`, `pg_database`, `pg_am`, `pg_collation`, `pg_inherits`,
   `pg_tablespace`, and call `pg_table_is_visible`, `format_type`, `pg_get_expr`, `pg_get_indexdef`,
   `pg_get_constraintdef`, `pg_get_userbyid`, `obj_description`, `col_description`, `pg_encoding_to_char`, with
   `oid::regclass` casts and `OPERATOR(pg_catalog.~)` regular-expression matches.
2. **JDBC** (pgjdbc) sends its settings in the startup message and, if configured, `SET extra_float_digits = 3`
   and `SET application_name`; it reads `pg_catalog.pg_type` (by `oid` and by `typname`, with `typtype`,
   `typelem`, `typarray`, `typinput`) the first time it meets a type OID it does not know, and its
   `DatabaseMetaData` reads `pg_class`, `pg_namespace`, `pg_attribute`, `pg_type`, `pg_attrdef`,
   `pg_description`, `pg_index`, `pg_constraint`, `pg_proc` and `information_schema.columns`.
3. Most drivers run `SELECT version()`, `SHOW server_version`, `SHOW transaction_isolation` or
   `current_setting('…')` sooner or later.

### 12.2 Design

1. A namespace **`pg_catalog`**, read-only (`ddl.md` §2.10 rule 7 extended to it), holds views over TernDB's
   catalog relations (`ddl.md`'s `catalog` namespace): `pg_namespace`, `pg_class`, `pg_attribute`, `pg_type`,
   `pg_index`, `pg_constraint`, `pg_attrdef`, `pg_description` (empty), `pg_roles`, `pg_database` (one row),
   `pg_am` (`btree`), `pg_collation`, `pg_inherits` (empty), `pg_tablespace` (`pg_default`), `pg_proc` (the
   functions of `query-tree.md`), `pg_settings` (§4). Columns are PostgreSQL 16's, in its order; a column TernDB
   has no fact for holds PostgreSQL's neutral value (`false`, `0`, empty array, `NULL`).
2. **OIDs.** A built-in type has its PostgreSQL OID (§8.1). A TernDB catalog object has OID `16384 +` its catalog
   id, stable for the object's life; an enum type therefore has one too, and is to be sent under it (stage 5;
   §8.2 rule 3 is then withdrawn). Namespaces `pg_catalog` 11 and `public` 2200 keep PostgreSQL's.
3. **`information_schema`**, read-only, holds the standard views `schemata`, `tables`, `columns`, `views`,
   `table_constraints`, `key_column_usage`, `referential_constraints`, over the same relations.
4. The functions psql and JDBC call (rule 12.1) are added to `pg_catalog` as listener-visible functions; the types
   `oid`, `name`, `regclass`, `regtype`, `regproc` are added as distinct types over `uint32`/`text` with their casts.
5. psql's `OPERATOR(pg_catalog.~)` and `COLLATE pg_catalog.default` are dialect divergences (§13); stage 5
   decides between adding them to TernDB's dialect and rewriting them in the listener, and records it.

### 12.3 Built now

Stage 1 builds the parts drivers use on connect: `SET`, `SHOW`, `RESET` of the parameters of §4 (§5.6), which
answer `SHOW server_version`, `SHOW transaction_isolation` and JDBC's connect-time `SET`s. Of stage 5, the four
relations of §12.4 are built.

### 12.4 The `pg_catalog` relations

#### 12.4.1 Rules common to all four

1. `pg_catalog.pg_namespace`, `pg_class`, `pg_attribute` and `pg_type` are relations of the engine, so every
   front end serves them, not only this listener. Each has all of PostgreSQL 16's columns, in PostgreSQL's order.
2. A name resolves only when qualified with `pg_catalog` (§13 rule 10). Unquoted names fold to lower case, as
   everywhere in the dialect.
3. They are read-only views with no unique key: a write is `Q5003`. The namespace is reserved (`ddl.md` §1
   rule 2). Another relation name in it does not exist (`Q2001`).
4. A statement's rows are built from the catalog that statement sees, its own transaction's DDL included, when the
   scan is made; `EXPLAIN` shows it as `CatalogScan pg_catalog.<name>`. They are not filtered by privilege. Rows
   have no order without `ORDER BY`.
5. Column types: an `oid` (or `regproc`) column is `uint32`, sent as `int8`, until the `oid` type exists;
   `int2`, `int4`, `bool` and `float4` columns are `int16`, `int32`, `bool` and `float32`; a `name`, `"char"` or
   `text` column is `text`. The `aclitem[]` and `text[]` columns, `pg_node_tree` columns and `attmissingval` are
   nullable.
6. **OIDs.** A built-in type has the PostgreSQL OID that `RowDescription` sends (§8.1). A namespace, table,
   primary key, index, view, sequence, named type or role of the catalog has `16384 +` its catalog id, which is
   unique across those kinds and stable for the object's life; an object dropped and created again has a new one.
   `pg_catalog` is 11 and `public` 2200, as in PostgreSQL.
7. "The bootstrap role" below is the role the engine is created with.

#### 12.4.2 `pg_namespace`

One row for `pg_catalog` (owned by the bootstrap role) and one for each namespace of the catalog, `sys` and
`catalog` among them.

| Column | Value |
|---|---|
| `oid` | rule 6 |
| `nspname` | the name |
| `nspowner` | the owner's OID |
| `nspacl` | null |

#### 12.4.3 `pg_class`

One row per table, per primary key (as its index), per index (a `UNIQUE` constraint's included, one still being
built included), per view and per sequence (an identity column's included).

| Column | Value |
|---|---|
| `oid` | rule 6; a primary key's is its constraint's |
| `relname`, `relnamespace`, `relowner` | the object's; an index takes its table's namespace and owner |
| `relkind` | `r` table, `i` primary key or index, `v` view, `S` sequence |
| `relnatts` | a table's or view's columns; an index's key parts; 0 for a sequence |
| `relhasindex` | true for a table (every table has a primary key), false otherwise |
| `relam` | 403 (`btree`) for `i`, else 0 |
| `relreplident` | `d` for a table, else `n` |
| `relhasrules` | true for a view |
| `relpersistence`, `relispopulated` | `p`, true |
| `reltuples` | −1 (PostgreSQL's "never analysed") |
| `reltype`, `reloftype`, `relfilenode`, `reltablespace`, `reltoastrelid`, `relrewrite`, `relfrozenxid`, `relminmxid` | 0 |
| `relpages`, `relallvisible`, `relchecks` | 0 |
| `relisshared`, `relhastriggers`, `relhassubclass`, `relrowsecurity`, `relforcerowsecurity`, `relispartition` | false |
| `relacl`, `reloptions`, `relpartbound` | null |

#### 12.4.4 `pg_attribute`

One row per column of each table and view. Indexes and sequences have none. A table's dropped columns, and columns
not yet ready, have no row, and `attnum` numbers the rest from 1 in ordinal order with no gaps.

| Column | Value |
|---|---|
| `attrelid`, `attname`, `attnum` | the relation's OID, the column's name and number |
| `atttypid` | the OID of the column's named type (enum, composite, range, domain, distinct or other alias); otherwise the OID `RowDescription` sends (§8.1, §8.2) |
| `attlen`, `attbyval`, `attalign`, `attstorage` | that type's `typlen`, `typbyval`, `typalign`, `typstorage` (§12.4.5) |
| `atttypmod` | §8.1's `typmod`; −1 for a column of a named type |
| `attndims` | 1 for an array (or a named type standing for one), else 0 |
| `attnotnull` | a table column that is in the primary key or whose type is not nullable; false for a view's columns |
| `atthasdef` | the table column has a default or is generated |
| `attidentity` | `a` (`ALWAYS`), `d` (`BY DEFAULT`) or empty |
| `attgenerated` | `s` for a generated column, else empty |
| `attislocal` | true |
| `attcacheoff`, `attstattarget` | −1 |
| `attinhcount`, `attcollation` | 0 |
| `attcompression` | empty |
| `atthasmissing`, `attisdropped` | false |
| `attacl`, `attoptions`, `attfdwoptions`, `attmissingval` | null |

#### 12.4.5 `pg_type`

**Built-in rows.** One for each of `bool`, `bytea`, `int2`, `int4`, `int8`, `text`, `json`, `xml`, `cidr`,
`float4`, `float8`, `macaddr8`, `money`, `macaddr`, `inet`, `bpchar`, `varchar`, `date`, `time`, `timestamp`,
`timestamptz`, `interval`, `timetz`, `bit`, `varbit`, `numeric`, `uuid`, `jsonb`, the six range types and six
multirange types of §8.1 and `record`; and one for the array type of each, named `_` and the element's name. Their
namespace is `pg_catalog` and their owner the bootstrap role.

**Catalog rows.** One per named type of the catalog, with its name, namespace and owner.

| Named type | `typtype` | `typcategory` | `typlen` | `typinput` | `typbasetype` |
|---|---|---|---|---|---|
| enum | `e` | `E` | 4 | `enum_in` | 0 |
| composite (record) | `c` | `C` | −1 | `record_in` | 0 |
| range | `r` | `R` | −1 | `range_in` | 0 |
| domain, distinct type or other alias | `d` | the underlying type's | the underlying type's | `domain_in` | the OID the underlying type is sent under |

The underlying type is the structural type the name finally stands for, so a domain over a domain names the
built-in type, not the inner domain, and a domain over an enum names `text`.

| Column | Value |
|---|---|
| `oid`, `typname`, `typnamespace`, `typowner` | rule 6 and the above |
| `typlen` | built-in: §8.1 (−1 for an array) |
| `typbyval` | `typlen` is 1, 2, 4 or 8 |
| `typtype` | built-in: `r` a range, `m` a multirange, `p` `record`, else `b` |
| `typcategory` | built-in: PostgreSQL's (`A` an array, `R` a range or multirange, `P` `record`) |
| `typispreferred` | built-in: PostgreSQL's; false for a catalog type |
| `typisdefined`, `typdelim` | true, `,` |
| `typelem` | an array's element type, else 0 |
| `typarray` | a built-in non-array type's array type, else 0 |
| `typsubscript` | `array_subscript_handler` for category `A`, else `-` |
| `typinput` | built-in: PostgreSQL's function name (`array_in`, `range_in`, `multirange_in` for those kinds) |
| `typoutput`, `typreceive`, `typsend` | `typinput` with its `in` replaced by `out`, `recv`, `send` |
| `typmodin`, `typmodout`, `typanalyze` | `-` |
| `typalign` | `c` for `uuid` and `typlen` 1; `s` for `typlen` 2; `i` for `typlen` 4, 6 or −1; else `d` |
| `typstorage` | `p` where `typlen` > 0, else `x` |
| `typnotnull` | a domain's `NOT NULL`, else false |
| `typtypmod` | a `d` type's underlying `typmod` (§8.1), else −1 |
| `typrelid`, `typndims`, `typcollation` | 0 |
| `typdefault` | a domain's default as TernDB SQL text (`'x'`, where PostgreSQL prints `'x'::text`); null without one |
| `typdefaultbin`, `typacl` | null |

#### 12.4.6 Not served

1. The other relations of §12.2 rule 1, `information_schema`, the catalog functions, and the `oid`, `name` and
   `reg*` types. So psql's `\d` family and JDBC's `DatabaseMetaData` do not work yet.
2. Rows for the system relations themselves (`catalog`, `pg_catalog`): neither `pg_class` nor `pg_attribute`
   lists them.
3. The row types of tables, the `pg_class` rows of composite types, and the array types of catalog types; an array
   of an enum or composite column has the `atttypid` of the array type `RowDescription` sends.
4. Enum OIDs in `RowDescription`, `ParameterDescription` and `Parse`: an enum column is sent as `text` (§8.2
   rule 3) while its `atttypid` is the enum's OID.

## 13. Dialect divergences a PostgreSQL client will hit

The text is TernDB SQL (`sql.md`). Known differences, each failing with the code shown rather than running with a
different meaning:

1. Everything `sql.md` §8 lists as not yet in the dialect: window functions, `WITH RECURSIVE`, `LATERAL`,
   `DISTINCT ON`, `ILIKE`, `SIMILAR TO`, `NULLIF`, dollar-quoted strings, sequences as objects, roles and `GRANT`,
   `CREATE TABLE AS`, `PREPARE`/`EXECUTE` statements (`Q8005`, `0A000`). `COPY` is the listener's own (§11), which
   serves `STDIN`/`STDOUT` in `text` and `csv` only.
2. `SET`/`SHOW`/`RESET` of any parameter not in §4 (`W2011`, `42704`).
3. The `pg_catalog` relations other than those of §12.4, the `information_schema` views, the `oid`/`regclass`
   family and the catalog functions, until stage 5 is complete (`Q2001` `42P01` for a view, `Q2007` `42883` for a
   function); so psql's `\d` family does not work yet.
4. `OPERATOR(schema.op)` syntax and `COLLATE pg_catalog.default` (`Q8001`, `42601`).
5. PostgreSQL-only types: `oid`, `name`, `regclass`, `point`, `polygon`, `tsvector`, `hstore`, … (`Q8006`,
   `42704`); TernDB-only types are sent as §8.2 says.
6. Functions PostgreSQL has and `query-tree.md` does not, including `version()`, `current_setting()`,
   `pg_backend_pid()` (`Q2007`, `42883`).
7. Implicit casts: TernDB types constants from context (`sql.md` §5.9) and refuses some of PostgreSQL's implicit
   coercions between unrelated types (`Q3001`, `42804`).
8. Every table has a primary key (`Q6009`, `42P16`).
9. Isolation names: `REPEATABLE READ` is snapshot isolation (`sql.md` §6), as in PostgreSQL; `SERIALIZABLE` is
   TernDB's serializable.
10. Unqualified names resolve in `public` only; `search_path` cannot be changed (§4).

One difference runs rather than fails, because it changes no value:

11. A result column with no name of its own (an expression without `AS`) is named as TernDB names it, `column<n>`
    for the *n*-th column (`SELECT 1 + 1` → `column1`), where PostgreSQL sends `?column?`. Its type is TernDB's
    (`1 + 1` is `int32`, OID 23). A client that reads such a column by name needs an `AS`.

## 14. Implementation map

| File | What it holds |
|---|---|
| `pg_codec.sysl` | The message codec: the client-message framer and decoder (§2), the server-message encoder |
| `pg_types.sysl` | §8: OIDs, `typlen`, `typmod`, the text forms |
| `pg_errors.sysl` | §9: SQLSTATEs and the `ErrorResponse` fields |
| `pg_session.sysl` | The session machine: startup, `SSLRequest` and its TLS session, authentication, simple and extended query, transaction status, `SET`/`SHOW`; pure, no sockets |
| `tls.sysl` | The TLS contexts of both listeners (ALPN `terndb`, `postgresql`), `TlsLink`, the `tls-server-end-point` binding |
| `server.sysl` | The listeners and connections, beside the native ones; cancel routing |
| `pg_catalog.sysl` | §12.4: the `pg_catalog` relations and their rows |

## 15. Stages

1. **Stage 1 (built).** Listeners (`--pg-port`, `--pg-socket-dir`, `--pg-trust-local`), the codec, startup,
   `SSLRequest`/`GSSENCRequest` answered `N`, trust and SCRAM-SHA-256, `ParameterStatus`, the simple query
   protocol with implicit blocks and transaction status, text results for every type of §8.1–§8.2, `ErrorResponse`
   with SQLSTATE, `SET`/`SHOW`/`RESET`, cancel requests.
2. **Stage 2 (built).** The extended protocol (§7): `Parse`, `Bind`, `Describe`, `Execute` with `max_rows`, `Close`,
   `Sync`, `Flush`; text-format parameters (§8.5).
3. **Stage 3.** Binary formats (§8.4). Built: binary results and binary parameters (§8.5).
4. **Stage 4 (built).** `COPY FROM STDIN` and `COPY TO STDOUT`, `text` and `csv` (§11).
5. **Stage 5.** `pg_catalog` and `information_schema` (§12.2), so psql's `\d` family and JDBC's `DatabaseMetaData`
   work; enum OIDs. Built: the relations of §12.4.
6. **Stage 6 (built).** TLS: `SSLRequest` answered `S` when TLS is configured, the CVE-2021-23214 refusal,
   direct TLS with ALPN `postgresql`, `SCRAM-SHA-256-PLUS` with `tls-server-end-point` (§1 rules 2–5, §3.2
   rule 1).
7. **Stage 7.** Protocol 3.2 (PostgreSQL 18: variable-length cancel keys), and the remaining session parameters
   clients ask for.
