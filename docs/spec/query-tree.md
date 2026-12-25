# TernDB query tree

**Status:** normative, draft. **Tree schema version:** 1.1.

This document defines TernDB's native query input: the **typed query tree**. It fixes the type system,
every node kind, how names resolve, how parameters work, what validation reports, the canonical binary
encoding, how the schema evolves, and how Substrait plans map onto it. The wire protocol
(`wire-protocol.md`) and the C ABI (`libterndb`) carry trees in the encoding defined here.

The key words MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are used as in RFC 2119. Every MUST in this
document is meant to be checkable by a test that builds a tree, submits it and inspects the result,
the error code or the `EXPLAIN` output. Text marked *Rationale* explains a choice and is not itself a
rule. Text marked *Informative* has no force.

## 1. Model

1. A **statement** is a tree of nodes. There are three families of node: **relational nodes** (`Rel`),
   which denote relations; **expressions** (`Expr`), which denote values; and **statement roots**
   (`Query`, `Insert`, `Update`, `Delete`).
2. A value that varies between executions is a **parameter**: a typed hole, declared in the
   statement's envelope and bound separately at execution (§10). A constant of the statement itself
   (`0`, `LIMIT 3`, a status tag) MAY be a **literal** node (§7.3), which carries a scalar type and its
   value. A literal is part of the statement's shape (§10.2), so it shapes the plan; a parameter does not.
   *Rationale: injection is impossible by construction either way, because a tree is structured data,
   never text that is parsed; constants that steer the plan belong in the plan-cache key, and values that
   vary belong in parameters so that their statements share one plan.*
3. SQL (TernDB's own dialect) and GraphQL are **front ends**. Each produces a tree; neither has
   semantics of its own beyond the tree it produces. A server MUST validate a tree it receives exactly
   as it validates the tree its own SQL front end produces: the same checks, the same error codes.
4. The meaning of a tree MUST NOT depend on session state (time zone, search path, locale, date
   style). Names in a tree are fully qualified (§8.1) and every zone-dependent operation takes its zone
   as an argument. The only exceptions are the statement-time functions (`statement_timestamp()` and
   kin), which read the clock, and the snapshot the statement runs against.
   *Rationale: one tree, one meaning, which is what makes shape-keyed plan caching sound.*
5. **DDL** is specified in `ddl.md`, which defines statement kinds 32–63 (§12.5) and the named type
   reference, type kind 32 (§12.3), in this document's framing and encoding. A DDL statement is a
   statement root like any other and is validated, encoded and versioned by the rules here. A root kind
   in 32–63 that `ddl.md` leaves unassigned is refused with `Q1002`.

## 2. Types

### 2.1 Scalar types

| Type | Values | Justification |
|---|---|---|
| `bool` | `false`, `true` | Predicates. |
| `int8`, `int16`, `int32`, `int64`, `int128` | two's-complement integers of that width | 16/32/64 match SQL's `smallint`/`integer`/`bigint`; `int8` matches Substrait's `i8` and every client language's byte; `int128` holds exact sums of `int64` without falling to decimal. |
| `uint8`, `uint16`, `uint32`, `uint64` | unsigned integers of that width | Counters, hashes, sizes and C interop, without a sign bit's halving of the range. |
| `decimal(p, s)` | exact numbers with `p` significant digits, `s` of them after the point; `1 ≤ p ≤ 1000`, `0 ≤ s ≤ p` | Money and exact arithmetic. Up to 38 digits fit an `int128` unscaled value, so those decimals are fixed-width and vectorisable; `39 ≤ p ≤ 1000` is held as `numeric` is (§2.10). |
| `float32`, `float64` | IEEE 754 binary32/binary64, including ±0, ±∞ and NaN | Measurements, scores, vectors' components. |
| `text` | any sequence of Unicode scalar values, encoded UTF-8; NUL is allowed | Strings. Length-prefixed everywhere, so NUL needs no exclusion. |
| `bytes` | any octet sequence | Opaque data. |
| `date` | a proleptic Gregorian calendar day, years −4713 … 294276, and `-infinity`, `infinity` (§2.11 rule 9) | Calendar dates. |
| `time` | a time of day with microsecond precision, `00:00:00` … `23:59:59.999999` | Wall-clock time without a date. |
| `timestamp` (alias `datetime`) | a civil date and time with microsecond precision and **no** zone | A local reading ("the meeting is at 09:00"); SQL's `TIMESTAMP WITHOUT TIME ZONE`. |
| `timestamptz` | an instant: microseconds since 1970-01-01T00:00:00Z | A point on the global timeline; SQL's `TIMESTAMP WITH TIME ZONE`. |
| `interval` | a triple (`months`: int32, `days`: int32, `micros`: int64) | Calendar arithmetic needs months and days kept apart from elapsed time. |
| `uuid` | 128 bits | Identifiers. |
| `json` | a JSON text (RFC 8259) in canonical form (§3.5) | Interop with schemaless documents. Nesting in TernDB's own data stays relational (§2.5); `json` is never how a nested result is encoded. |

1. This table is the core. §2.7–§2.21 add **every data type of ISO/IEC 9075:2023** and the
   **PostgreSQL types clients expect**, each with the reference that requires it. A length, precision,
   scale or interval qualifier that SQL makes part of a data type is part of the tree type (§2.6):
   `varchar(10)` and `varchar(20)` are different types, as are `time(3)` and `time`. `time`,
   `timestamp` and `timestamptz` written without a precision have precision 6.
   *Rationale: the user's decisions of 2026-11-25 (`docs/decisions.md` Q78–Q80). `TIMESTAMP` is the
   standard's zoneless type (ISO/IEC 9075-2 §6.1 `<datetime type>`, whose default is `WITHOUT TIME
   ZONE`), and `timestamptz` the instant; `datetime` remains a name of the zoneless type. The two stay
   apart as before: no implicit coercion and no cast joins them, and every conversion between them names
   its zone (§7.6), so Postgres's most common time bug — a session zone silently applied — cannot occur.*
2. Microsecond precision gives `timestamptz` a range of about ±292,000 years in an `int64`. Nanosecond
   precision would cut that range to 1677–2262.

### 2.2 Nullability

1. Nullability is part of the type. `T` does not admit null; `T?` admits every value of `T` and null.
   `T??` does not exist: making a nullable type nullable yields the same type.
2. Any type may be nullable, including a record, a union, a relation type and a relation's element
   type (§2.5): in `list<{a: int64}?>` each element is a record or null.
3. A table column declared `NOT NULL` has type `T`; otherwise `T?`.

### 2.3 Records

1. `{n₁: T₁, …, nₖ: Tₖ}` is an ordered sequence of named fields. Names are non-empty, unique within the
   record (`Q3015`), and compared byte-for-byte (case-sensitive). `k = 0` is allowed: `{}` is the type
   with exactly one value.
2. Record types are **structural**: two record types are identical iff they have the same names, in
   the same order, with identical field types.

### 2.4 Tagged unions

1. `union<t₁: R₁, …, tₖ: Rₖ>` holds exactly one variant, identified by its **tag**. `1 ≤ k ≤ 65,536`
   (`Q3016`; the bound is what a 2-octet discriminant holds, `wire-protocol.md` §6.2). Tags are
   unique (`Q3015`). Each payload `Rᵢ` MUST be a record type (`Q3014`); a variant with no data has
   payload `{}`, so an enum is a union whose payloads are all `{}`. There is no separate enum type; a
   catalog may give an enum, like any union or record, a name (`ddl.md` §2.8).
2. The **discriminant** of a variant is its tag's ordinal in the declaration (0-based). The encoding
   carries the discriminant; the tag name appears only in the type.
3. Union types are structural: identical iff the same tags in the same order with identical payloads.
4. The **shared columns** of a union are the fields that appear in every payload with the same name
   and the identical type. They are ordered as in the first payload. (They are how GraphQL interface
   fields are read without a `Match`.)

### 2.5 Relation types

1. A relation type is `bag<E>` (a multiset: no order, duplicates counted) or `list<E>` (a sequence:
   order is part of the value).
2. The element type `E` MUST be a record type, a union whose payloads are records, a scalar
   (§2.1, §2.7), an array, or itself a relation type — so ISO's multiset of multisets is
   `bag<bag<T>>` — and MAY be nullable (§2.2); anything else is `Q3014`. A null element
   is one element whose value is null: it counts in the relation's length, and the wire marks it in the
   element column's validity (`wire-protocol.md` §6.2). Relation types may nest to any depth through
   record fields: `bag<{id: int64, posts: list<{id: int64}>}>` is legal.
   A relation whose element is a scalar, such as `list<int64>`, an array or a relation, is a **scalar
   relation**: under its binder it exposes one column, `value`, of the element type, and `Row(binder)`
   is that value; so `Unnest` of a `bag<bag<T>>` yields rows whose `value` is a `bag<T>`.
3. Relation-valued columns are values like any other: they can be stored in a table column, passed as
   parameters, compared (§3), hashed, grouped on and indexed.
4. A relation value is never null unless its type is `bag<E>?`/`list<E>?`; the absence of rows is the
   empty relation, which is distinct from null.

### 2.6 Type identity

Two types are **identical** iff they are the same scalar with the same parameters (`p, s` for
decimal; the length of a string type; the precision of a time type or `decfloat`; the qualifier of an
interval type), or structurally identical per §2.3–2.5 and §2.13–2.19 (an array's maximum cardinality
included), with identical nullability at every level. A distinct or structured type (§2.20) is
**nominal**: it is identical only to itself.

### 2.7 The SQL types

These types complete §2.1. The kind is the §12.3 type kind, which is also the wire's and the C ABI's type id.
Each type's section (§2.8–§2.21) gives its values, literals, casts, comparison, encodings, operators and its null
and edge behaviour; the encodings are fixed by §12.6 (parameters and literals), `on-disk-format.md` §4.3–§4.6
(rows and keys) and `wire-protocol.md` §6.2–§6.3 (results), and the sections only summarise them.

| Type | Kind | Section | Required by |
|---|---|---|---|
| `varchar(n)`, `char(n)` | 64, 65 | §2.8 | ISO/IEC 9075-2:2023 §6.1 `<character string type>` |
| `varbinary(n)`, `binary(n)` | 66, 67 | §2.9 | ISO/IEC 9075-2:2023 §6.1 `<binary string type>` |
| `numeric`; `decimal(p, s)` with `p > 38` | 27; 7 | §2.10 | ISO/IEC 9075-2:2023 §6.1 `<exact numeric type>`; PostgreSQL 17 §8.1.2 |
| `decfloat(16)`, `decfloat(34)` | 68 | §2.10 | ISO/IEC 9075-2:2023 §6.1 `<decimal floating-point type>` |
| `money` | 30 | §2.10 | PostgreSQL 17 §8.2 |
| `time(p)`, `timestamp(p)`, `timestamptz(p)` for `p < 6` | 69, 70, 71 | §2.11 | ISO/IEC 9075-2:2023 §6.1 `<datetime type>` |
| `timetz(p)` | 72 | §2.11 | ISO/IEC 9075-2:2023 §6.1 `<datetime type>` (`TIME WITH TIME ZONE`) |
| `interval_ym(q, l)`, `interval_dt(q, l, p)` | 73, 74 | §2.12 | ISO/IEC 9075-2:2023 §6.1 `<interval type>`, §10.1 `<interval qualifier>` |
| `array<T>`, `array<T, m>` | 75 | §2.13 | ISO/IEC 9075-2:2023 §6.1 `<array type>`; PostgreSQL 17 §8.15 |
| `bag<T>` as a multiset | 18 | §2.14 | ISO/IEC 9075-2:2023 §6.1 `<multiset type>` |
| records as rows | 16 | §2.15 | ISO/IEC 9075-2:2023 §6.1 `<row type>`; PostgreSQL 17 §8.16 |
| `json`; `jsonb` | 26; 28 | §2.16 | ISO/IEC 9075-2:2023 §6.1 `<JSON type>`; PostgreSQL 17 §8.14 |
| `xml` | 29 | §2.17 | ISO/IEC 9075-14:2023 `<XML type>`; PostgreSQL 17 §8.13 |
| `inet`, `cidr`, `macaddr`, `macaddr8` | 31, 78, 79, 80 | §2.18 | PostgreSQL 17 §8.9 |
| `bit(n)`, `varbit(n)` | 81, 82 | §2.18 | PostgreSQL 17 §8.10 |
| `range<T>`, `multirange<T>` | 76, 77 | §2.19 | PostgreSQL 17 §8.17 |
| enums, domains | 17, 32 | §2.20 | PostgreSQL 17 §8.7, §8.18; ISO/IEC 9075-2:2023 `<domain definition>` |
| distinct and structured types | 33, 34 | §2.20 | ISO/IEC 9075-2:2023 `<user-defined type definition>` |

1. **Parameters out of range.** A type parameter outside the range its section gives (`varchar(0)`, `time(7)`,
   `decfloat(20)`, an interval qualifier whose end field precedes its start) is `Q3019`.
2. **Values out of a type's domain.** A `Literal` value that is not a value of its type (a `varchar(3)` literal of
   four code points, a `char(n)` literal that is not exactly `n` code points, a `cidr` with host bits set, a range
   whose lower bound exceeds its upper) is `Q3020`; a bound parameter value that is not is `Q4006`.
3. **Functions without a rule here.** A function a section names but gives no rule for behaves as the reference
   cited for it documents it. The item that implements the function (`docs/design/sql-types-plan.md`) writes its
   rule into its section before it lands, and a test pins every rule it writes.
4. **SQL spellings** of every type are in `sql.md` §4.1.

### 2.8 Character strings

1. **Values.** `text` holds any sequence of Unicode scalar values (§2.1). `varchar(n)` holds a `text` of at most `n`
   code points and `char(n)` one of exactly `n` code points; `1 ≤ n ≤ 2³¹ − 1`. Every character string is UTF-8;
   the national forms (`NATIONAL CHARACTER`, `NCHAR`, `NVARCHAR`, `NCLOB`) are the same types, because UTF-8
   already holds every national character set.
2. **Assignment.** A value stored into a `varchar(n)` column or field (§4.1 rule 15) that has `L > n` code points
   loses code points `n + 1 … L` if they are all U+0020, and is otherwise `R0009` (SQLSTATE 22001,
   *string data, right truncation*). A value stored into `char(n)` follows the same rule and is then padded on
   the right with U+0020 to `n` code points.
3. **Casts.** `Cast` to `varchar(n)` of a longer value keeps the first `n` code points; to `char(n)` it keeps the
   first `n` and pads a shorter value with U+0020. A cast is the explicit, truncating conversion of ISO/IEC 9075-2
   §6.13, so it never raises `R0009`. `char(n)` to `text` or `varchar(m)` keeps the padding (`m ≥ n`; a smaller
   `m` truncates). Every type castable to `text` (§7.6) is castable to `varchar(n)` and `char(n)` through its text
   form, and back; a `char(n)` value cast to a type that is not a character string drops its trailing U+0020
   first (`CAST('12'::char(4) AS int64)` is 12), since PAD SPACE makes them no part of the value.
4. **Comparison.** `text` and `varchar(n)` compare by the collation of the comparison (§2.21), binary code point
   order when none is named, with **no padding**. A comparison (`eq` … `ge`, `same`, `cmp`, and the hash) of which
   an operand has type `char(n)` is **PAD SPACE**: the shorter operand is first extended with U+0020 to the
   longer's length, as ISO/IEC 9075-2 §8.2 requires. So `'ab'::char(4) = 'ab'` is true, `same` on `char` values
   ignores trailing spaces, and `'a'::char(1) < 'a' || U&'\0009'` is false (the pad space sorts above a tab).
   Only U+0020 pads: a tab or U+00A0 is part of the value. The hash of a `char(n)` value is that of its text
   without trailing U+0020, so values PAD SPACE makes equal hash alike whatever their lengths; a join of a
   `char(n)` operand with a `varchar` or `text` one matches PAD SPACE too, and so does `In`. Inside a record,
   a union's payload or a relation's element the same holds field by field: a field is compared PAD SPACE
   where either operand's field in that place is `char(n)`, whatever the common type's field is (§4.2), in
   `eq` … `ge`, `same`, `cmp`, the hash and join keys alike, so values PAD SPACE makes equal hash alike.
5. **Encoding.** Parameters, literals and results carry the value's UTF-8 (`char(n)` padded to `n` code points).
   A row stores `char(n)` without its trailing U+0020, and a key holds it padded (DISK §4.4, §4.6).
6. **Operators.** `concat` (`||`): `varchar(n)` with `varchar(m)` is `varchar(n + m)`, `char(n)` with `char(m)`
   is `char(n + m)` (each `text` when the sum exceeds 2³¹ − 1), any other string operand makes it `text`;
   `length`/`char_length` (code points; a `char(n)` value's is `n`), `octet_length`, `position(s, t) → int64`
   (1-based, 0 when absent), `substring(s, from, for)`, `overlay(s, r, from, for)`, `trim(s, chars, side)` with
   side `both`, `leading` or `trailing`, `lower`, `upper`, `like`, `similar_to` (ISO/IEC 9075-2 §8.6), `substring_similar` (§6.32),
   `normalize(s, form)` and `is_normalized(s, form)` for NFC, NFD, NFKC and NFKD; and the PostgreSQL functions
   `replace`, `split_part`, `left`, `right`, `lpad`, `rpad`, `repeat`, `reverse`, `ltrim`, `rtrim`, `btrim`,
   `initcap`, `ascii`, `chr`, `strpos`, `starts_with`, `regexp_like`, `regexp_replace`, `regexp_substr`,
   `regexp_count`, `regexp_instr`, `regexp_match`, `regexp_matches`, `regexp_split_to_array` (PostgreSQL 17
   §9.4, §9.7). Results are `text` unless stated.
   Their rules (positions and lengths count code points, counts are `int64`):
   - `octet_length → int64` counts a `char(n)` value's padding; `strpos(t, s) → int64` is `position(s, t)`.
   - `substring(s, from[, for])` keeps positions `from` up to, not including, `from + for` (to the end without
     `for`) that lie in the string. `overlay(s, r, from[, for])` is `substring(s, 1, from − 1) || r ||
     substring(s, from + for)`, `for` defaulting to `length(r)`; so `from` below 1 is `R0006`, a negative `for`
     re-includes the characters before `from`.
   - `trim`'s `side` is the text `both`, `leading` or `trailing`, any other `R0006`; `chars` is a set of code
     points, the empty set trimming nothing; `trim(s, side)`, SQL's `TRIM(side FROM s)`, trims U+0020. `ltrim`, `rtrim` and `btrim` take an optional set, U+0020 by default.
   - `replace(s, from, to)` replaces left to right without overlap; an empty `from` leaves `s`.
     `split_part(s, d, n)` is the `n`th field (from the end when `n < 0`), the empty text past the last, the whole
     of `s` for an empty `d`; `n` = 0 is `R0006`.
   - `left(s, n)` and `right(s, n)` keep `n` code points, or all but `|n|` when `n < 0`. `lpad(s, n[, fill])` and
     `rpad` pad to `n` with `fill` repeated (U+0020 by default), cut a longer `s` to its first `n`, give the empty
     text for `n ≤ 0`, and leave a shorter `s` for an empty `fill`. `repeat(s, n)` is empty for `n ≤ 0`.
   - `reverse` reverses code points; `initcap` makes the first letter or digit of each run of letters and digits
     upper case and the rest lower, by the simple case mappings of §7.12 rule 2; `ascii(s) → int32` is the first
     code point, 0 for the empty text; `chr(n: int64)` is the code point `n`, `R0006` for a surrogate, a
     negative `n` or one past U+10FFFF (U+0000 is a value, §2.1).
   - A result past 2³¹ − 1 octets (`repeat`) or code points (`lpad`, `rpad`) is `R0001`.
   A `regexp_*` pattern is a PostgreSQL advanced regular expression without back references and
   lookaround constraints, matched by code point in time linear in the text; its flags are PostgreSQL's
   but `b` and `e`. A bound counts to at most 255, and a pattern whose expansion passes 100 000 NFA
   instructions is refused. An invalid pattern is `R0017`; an unknown flag is `R0006`. Their signatures
   (`s`, `p`, `r` and `flags` texts, `start`, `N`, `endoption` and `subexpr` `int64`):
   - `regexp_like(s, p[, flags]) → bool`; `regexp_count(s, p[, start[, flags]]) → int64`;
     `regexp_instr(s, p[, start[, N[, endoption[, flags[, subexpr]]]]]) → int64`, 0 where nothing is found;
     `regexp_substr(s, p[, start[, N[, flags[, subexpr]]]])`, null where nothing is found;
     `regexp_replace(s, p, r[, flags])` and `regexp_replace(s, p, r, start[, N[, flags]])`;
     `regexp_match(s, p[, flags]) → array<text?>?`, null where nothing matches;
     `regexp_matches(s, p[, flags]) → array<array<text?>>`; `regexp_split_to_array(s, p[, flags]) → array<text>`.
   - Matches are found left to right, leftmost-longest: after a match the next search starts where it
     ended, one code point further after an empty match. `start` (1 by default) is where the search begins;
     anchors still see the whole text, so `^` matches at `start` only where a line begins there. A start
     past the end finds nothing.
   - `N` names the `N`th match from `start` (1 by default). `regexp_replace` replaces the `N`th match, or
     every one for `N` = 0; without `N` it replaces every match under the flag `g` and the first without
     it, and with `N` the flag `g` is ignored. `r` writes `\1` … `\9` for a subexpression's text, `\&` for
     the whole match and `\\` for a backslash.
   - `subexpr` (0 by default, the whole match) names a parenthesised subexpression; one that took no part,
     or past the pattern's last, finds nothing. `endoption` 1 makes `regexp_instr` give the position after
     the match, 0 (the default) its first.
   - `regexp_match` gives the first match's subexpressions, null for one that took no part, or the whole
     match where the pattern has none; `regexp_matches` gives the same for every match under `g` and for the
     first without it, the empty array where nothing matches. `regexp_split_to_array` cuts at every match;
     an empty match at the text's start or end or right after the previous match does not cut, and the
     empty text is one empty piece.
   - The flag `g` is accepted only by `regexp_replace` and `regexp_matches`; elsewhere it is `R0006` with a
     `flag` detail. A `start` or `N` below 1 (an `N` below 0 for `regexp_replace`), an `endoption` other
     than 0 or 1, or a negative `subexpr` is `R0006` with a `parameter` detail naming it.
   - `similar_to(s, p, escape) → bool` is whether all of `s` matches the ISO pattern `p`, `escape` empty
     for none (§8.6); an escape of more than one character or a pattern ending with it is `R0006`.
     Unbalanced parentheses, an unclosed bracket expression and `(?`, which ISO's syntax lacks, are `R0017`;
     a quantifier after `%` (`%*`, `%+`, `%{2}`) is accepted.
   - `substring_similar(s, p, escape) → text?` is ISO's `SUBSTRING(s SIMILAR p ESCAPE escape)` (§6.32):
     `p` holds exactly two separators, the escape followed by `"`, which divide it into three `similar_to`
     patterns, each standing alone; it is null where `p` does not match all of `s`, and otherwise what the
     middle part matches, the first part taking the shortest beginning of `s` that lets the rest match and
     the third the shortest end. Any other number of separators, an escape that is not exactly one code
     point (the empty one included), and a pattern ending with its escape are `R0006` ("invalid use of
     escape character"); PostgreSQL's acceptance of one separator or none is not taken.
   - `normalize(s[, form])` and `is_normalized(s[, form]) → bool` take `form` as `NFC` (the default),
     `NFD`, `NFKC` or `NFKD` in any case; any other is `R0006` with a `form` detail.
7. **Nulls and edges.** The empty string is a value, never null. `char(n)` of the empty string is `n` spaces.
   `position('', t)` is 1. `substring` with a start below 1 counts the missing positions against `for`
   (`substring('abc', 0, 2)` is `'a'`); a negative `for` is `R0006`. Every function is strict.
8. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<character string type>` (`CHARACTER`, `CHARACTER VARYING`,
   `CHARACTER LARGE OBJECT` and the `NATIONAL` forms; features E021, T041, F421); PostgreSQL 17 §8.3.

### 2.9 Binary strings

1. **Values.** `bytes` holds any octet sequence; `varbinary(n)` one of at most `n` octets and `binary(n)` one of
   exactly `n`; `1 ≤ n ≤ 2³¹ − 1`.
2. **Assignment, casts.** As §2.8 rules 2 and 3 with octets for code points and X'00' for U+0020: storing a longer
   value is `R0009` unless the excess octets are all X'00'; `binary(n)` pads with X'00'; a `Cast` truncates or
   pads. `bytes ↔ uuid` stays (§7.6); every binary type casts to and from `text` through the `\x` hex form.
   A binary string does not compare with, coerce to or concatenate with a character string.
3. **Comparison.** Unsigned octet-lexicographic, a proper prefix first, no padding for any of the three: a
   trailing X'00' is part of the value (`X'01' < X'0100'`), and `binary(n)` values carry their padding into
   every comparison, hash and join.
4. **Encoding.** As `bytes` everywhere; a row stores `binary(n)` as its `n` octets in the variable area, and a
   key holds every binary string as its octets.
5. **Operators.** `concat` (`||`), `octet_length` (and `length`, the same), `position`, `substring`, `overlay`,
   `trim` (of X'00' unless given octets), and the PostgreSQL `get_byte`, `set_byte`, `get_bit`, `set_bit`,
   `encode(bytes, text)`/`decode(text, text)` for `hex`, `base64` and `escape`, `md5`, `sha224`, `sha256`, `sha384`,
   `sha512` (PostgreSQL 17 §9.5). Strict. Their rules (positions and lengths count octets, from 1):
   - `concat`: `varbinary(n)` with `varbinary(m)` is `varbinary(n + m)`, `binary(n)` with `binary(m)` is
     `binary(n + m)` (each `bytes` when the sum exceeds 2³¹ − 1), any other pair of binary strings `bytes`.
   - `octet_length`, `length → int64`; `position(s, t) → int64` is 1-based, 0 when absent, 1 for an empty `s`.
     `substring` and `overlay` are §2.8's on octets, with its `R0006` cases. `trim(s, octets, side)` and
     `trim(s, side)` (which trims X'00') take §2.8's sides.
   - `get_byte(b, n: int32) → int32` and `set_byte(b, n: int32, v: int32)` number octets from 0; `set_byte`
     stores `v`'s low eight bits. `get_bit(b, n: int64) → int32` and `set_bit(b, n: int64, v: int32)` number
     bits from 0, bit `n` being bit `n mod 8` (from the least significant) of octet `n / 8`; `v` other than 0
     or 1 is `R0006`. An index outside the string is `R0006`.
   - `encode → text`, `decode → bytes`; the format name is matched in any case, another is `R0006`. `hex`
     writes lowercase digit pairs and reads either case, with white space between pairs. `base64` writes
     RFC 2045's alphabet with `=` padding and a line feed after each group that completes 76 characters; it
     reads white space anywhere, and from the first `=` (allowed only as a group's third or fourth character)
     each group yields as many octets as that one did. `escape` writes X'00', octets from X'80' and the
     backslash as `\ooo` octal and `\\`, every other octet as itself, and reads those two forms. Malformed
     input to `decode` is `R0006`.
   - `md5 → text` is the digest's lowercase hex; `sha224` … `sha512 → bytes` the digest itself.
6. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<binary string type>` (`BINARY`, `BINARY VARYING`,
   `BINARY LARGE OBJECT`; features T021, T022, T041); PostgreSQL 17 §8.4 (`bytea`).

### 2.10 Numbers: `numeric`, large decimals, `decfloat`, `money`, `float(p)`

1. **`numeric`.** An exact decimal of any magnitude up to 131,072 digits before the point and 16,383 after, or
   one of the three special values `NaN`, `Infinity` and `-Infinity`. A finite value also carries its **display
   scale**, the number of digits after the point it was written or computed with: `1.50` prints `1.50`.
   Equality, order and hashing ignore the display scale (`same(1.5, 1.50)` is true); which of two `same` values
   with different display scales a `Distinct` or grouping keeps is unspecified. A stored value reads back with
   the display scale it was stored with from every column, primary-key and indexed columns included
   (`on-disk-format.md` §4.2), while uniqueness is by value: inserting `1.50` into a unique key that holds `1.5`
   is `T3001`.
2. **`decimal(p, s)` with `39 ≤ p ≤ 1000`** holds what its `p, s` allow, as `numeric` holds it (no special
   values, display scale `s`). `p ≤ 38` keeps its fixed-width `int128` form.
3. **`decfloat(p)`**, `p` 16 or 34: an IEEE 754-2008 decimal64 (`p = 16`) or decimal128 (`p = 34`) value: a
   finite number with a coefficient of at most `p` digits, its exponent kept (so `1.0` and `1.00` are different
   members of one cohort and print differently), ±0, ±∞ and one quiet NaN. A signalling NaN or a NaN payload is
   read as the quiet NaN. Arithmetic rounds half to even and, like float arithmetic, never raises: an overflow is
   ±∞ and an invalid operation NaN.
4. **`money`**: an `int64` count of hundredths, from `-92233720368547758.08` to `92233720368547758.07`, printed
   with exactly two fraction digits and no currency symbol or grouping (`-1234.50`). The fraction is fixed at two
   digits: the tree has no session locale (§1 rule 4), so PostgreSQL's `lc_monetary` is the compatibility
   layer's concern.
5. **`float(p)`** is a SQL spelling only: `1 ≤ p ≤ 24` is `float32`, `25 ≤ p ≤ 53` is `float64`.
6. **Casts.** Every numeric type casts to every other (§7.6): into `numeric` exactly; into `decfloat` rounding half
   to even; from a `decfloat` or `numeric` special value into a type without it, `R0006`; `money` to and from
   `numeric`, `decimal` and the integers (an integer is a whole number of units). All cast to and from `text`.
7. **Comparison.** By numeric value: `numeric` and `decfloat` order `-Infinity` < finite < `Infinity` < `NaN`,
   with every NaN `same` and −0 `same` as +0, as floats do (§3.3 rule 3); members of one `decfloat` cohort are
   `same`. `money` as its `int64`.
8. **Arithmetic** (§4.4 rules 5–7). `numeric` results take PostgreSQL's display scales: the larger operand scale
   for `add`/`sub`, their sum for `mul`, and for `div` at least 16 significant digits and no fewer than either
   operand's scale (PostgreSQL 17 `select_div_scale`), at most 16,383. A result beyond the digit limits is `R0001`;
   division by zero is `R0002` except that NaN divided by zero is NaN. Infinities follow IEEE 754 except that
   `Infinity − Infinity` and `0 × Infinity` are NaN.
9. **Operators.** `add sub mul div mod neg abs`, `ceil`, `floor`, `round(x, s)`, `trunc(x, s)`, `sign`, `sqrt`,
   `exp`, `ln`, `log10`, `log(b, x)`, `power`, `width_bucket`, and the PostgreSQL `scale`, `min_scale`,
   `trim_scale`, `gcd`, `lcm`, `factorial`; for `decfloat` also `quantize(x, y)`, `normalize_decfloat(x)` and
   `totalorder(x, y)` (IEEE 754 §5.3.2, §5.10). `money` has `add`, `sub`, `neg`, `mul` and `div` by an integer,
   `numeric` or `float64` (rounded half away from zero to a hundredth), and `div(money, money) → float64`.
   A factor is any integer or decimal type, `numeric` or a float, on either side of `mul` and as `div`'s
   divisor; the product or quotient is exact, a float factor first read as its cast to `numeric` reads it, and
   rounded once. A NaN factor, an infinite multiplier and a result past the range are `R0001`, dividing by an
   infinity gives `0.00`. Money has no other operator (`abs`, `mod` and the rest are `Q3002`), and nothing
   coerces to it implicitly.
   `decfloat` `mod(x, y)` is the **exact truncating remainder** `x − y·trunc(x ÷ y)`: it has `x`'s sign (a zero
   result too) and the smaller of the operands' exponents, and it is always exact and representable (it raises no
   flag but subnormal, for a non-zero subnormal result), so it is
   defined however many digits the integer quotient needs (`mod(1E+20, 7)` is `2` in `decfloat(16)`). This
   departs from the General Decimal Arithmetic's `remainder`, which is Division-impossible (NaN, invalid) once
   the quotient passes the format's precision. The special values follow it: `mod(±∞, y)` and `mod(x, 0)` are
   NaN with invalid operation, `mod(x, ±∞)` is `x`, and NaN operands propagate (a signalling NaN raises invalid).
10. **Nulls and edges.** Strict. `numeric` NaN equals NaN, unlike IEEE. `numeric` has no −0; a `decfloat` −0 is
    `same` as +0 but prints `-0`.
11. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<exact numeric type>` (`NUMERIC` and `DECIMAL` without a precision:
    an implementation-defined precision, which TernDB takes from PostgreSQL), `<decimal floating-point type>`
    (`DECFLOAT`, feature T076), `<approximate numeric type>` (`FLOAT(p)`); PostgreSQL 17 §8.1.2 (unconstrained
    `numeric`, its special values), §8.1.3 (`float(p)`), §8.2 (`money`).

### 2.11 Datetimes

1. **Values.** `time(p)`, `timestamp(p)` and `timestamptz(p)`, `0 ≤ p ≤ 6`, hold the values of `time`,
   `timestamp` and `timestamptz` whose fraction of a second is a multiple of 10^(6 − p) µs. `timetz(p)` holds a
   pair: a `time(p)` and an offset from UTC of −15:59:59 … +15:59:59 in whole seconds, positive east. Hours
   run 00–23; there is no `24:00:00` and no leap second (`:60` is `R0006`).
2. **Precision.** Storing, casting or coercing to a smaller `p` rounds half away from zero. What rounds is the
   fraction of a second as the text form writes it, which is never negative, so a half rounds up at every date:
   `1985-06-01 00:00:00.5` and `2005-06-01 00:00:00.5` both become `…00:00:01` in `timestamp(0)` (PostgreSQL
   rounds the count from its 2000-01-01 epoch, so it rounds that half down before 2000). A `time` or `timetz`
   that rounds to 24:00:00 is `R0001`; a `timestamp` rolls into the next day; a timestamp that rounds past its
   finite range is `R0001`. A text cast to a smaller `p` reads the type's form and rounds the same way, with
   the same `R0001`.
3. **Literals.** Text forms (§3.5): `timetz` is the `time` form then the offset `±HH:MM`, with `:SS` when the
   offset has seconds; `Z` is parsed as `+00:00`. SQL's typed literals follow ISO/IEC 9075-2 §5.3: a `TIME` or
   `TIMESTAMP` literal whose text carries an offset is `WITH TIME ZONE`, and a literal's precision is the number
   of fraction digits it writes (`sql.md` §2.5).
4. **Casts.** `date → timestamp(p)` (midnight); `timestamp(p) → date` and `→ time(p)` (the parts);
   `timetz → time` (drops the offset); text both ways. A cast between `timestamp` and `timestamptz`, from
   `timestamptz` to `date`, `time` or `timetz`, or from `time` to `timetz` depends on a zone and is `Q3012`; the
   zone functions do it with the zone named (`at_zone`, `from_zone`, §7.6, and `at_zone(timetz, text) → timetz`,
   which uses the zone's offset at the statement's timestamp).
5. **Comparison.** Chronological. `timetz` orders by its UTC time (the time of day minus the offset, which may
   fall outside one day), then by offset; so `12:00+01:00` and `11:00+00:00` are **not** `same`, and `eq` agrees
   (PostgreSQL's reading; ISO compares the UTC times only, `docs/decisions.md` Q78). Equal UTC times order by
   offset east ascending, as the key encoding (`on-disk-format.md` §4.6) does: `11:00+00:00` before
   `12:00+01:00`. PostgreSQL, which holds the offset west, orders them the other way.
6. **Encoding.** As the unprecise types: the precision is in the type, not the value. `timetz` is 12 octets: the
   `int64` µs since midnight, then the `int32` offset in seconds (§12.6).
7. **Operators.** `add`/`sub` with intervals (§4.4 rule 9; `sub(x, i)` is `add(x, −i)`, componentwise, and an
   `interval` component with no negation is `R0001`); `sub(date, date) → int32` (days, `R0001` past `int32`);
   `sub(timestamp, timestamp)` and `sub(timestamptz, timestamptz) → interval_dt(day to second, 9, 6)`;
   `sub(time, time) → interval_dt(hour to second, 9, 6)`; `add(date, time) → timestamp`; `extract(field, x) →
   numeric` for the ISO fields `year`, `month`, `day`, `hour`, `minute`, `second`, `timezone_hour`,
   `timezone_minute` and PostgreSQL's `epoch`, `dow`, `isodow`, `doy`, `week`, `quarter`, `isoyear`, `century`,
   `decade`, `millennium`, `microseconds`, `milliseconds`, `julian`, `timezone`; `date_trunc(field, x[, zone])`,
   `date_bin`, `date_part`, `make_date`, `make_time`, `make_timestamp`, `make_timestamptz(…, zone)`, `age`,
   `overlaps` (ISO/IEC 9075-2 §8.14), `isfinite`; `current_date(zone) → date`, `current_time(p, zone) →
   timetz(p)`, `current_timestamp(p) → timestamptz(p)`, `localtime(p, zone) → time(p)`,
   `localtimestamp(p, zone) → timestamp(p)`, all stable within a statement and computed from
   `statement_timestamp()`; the SQL front end supplies the zone from its session (`sql.md` §5.10).
   The functions behave as follows (§2.7 rule 3); each is strict unless it says otherwise, a `timestamptz`
   is read in UTC unless a zone is named, and a zone is as §7.6 defines it (`R0006` otherwise):
   - **Fields.** `extract(field, x)` and `date_part(field, x)` take the field as `text`, matched against
     the names above in any case; another name is `R0006`. A `date` has the calendar fields (`year` to
     `millennium`, `dow` to `isoyear`), `epoch` and `julian`; a `time(p)` has `hour`, `minute`, `second`,
     `milliseconds`, `microseconds` and `epoch`; a `timetz(p)` those and the three `timezone` fields; a
     `timestamp(p)` every field but the `timezone` ones; a `timestamptz(p)` every field, its `timezone`
     fields 0. A field the type lacks is `R0006`. The values are PostgreSQL's: `year` of a BCE date is
     negative and has no 0 (1 BCE is −1); with `y` the astronomical year (1 BCE is 0), `decade` is `y ÷ 10`
     for `y ≥ 0` and `−((8 − (y − 1)) ÷ 10)` below, `century` `(y + 99) ÷ 100` for `y > 0` and
     `−((99 − (y − 1)) ÷ 100)` from 1 BCE down, `millennium` likewise with 999 and 1000; `dow` is 0–6 from
     Sunday, `isodow` 1–7 from Monday, `week` and `isoyear` ISO 8601's (2021-01-03 is week 53 of 2020; a
     BCE `isoyear` is negative with no 0); `doy` 1–366; `quarter` 1–4; `second` carries the fraction
     (scale 6), `milliseconds` and `microseconds` count the minute's current second with its fraction (scale
     3 and 0: `1.25` s is `1250.000` and `1250000`); `epoch` is seconds since 1970-01-01T00:00Z (scale 6,
     0 for a `date`; a `timetz`'s is its UTC time of day's, which may be negative); `julian` is the Julian
     day, 0 at 4714-11-24 BCE, plus a timestamp's fraction of its day; `timezone` is the offset in seconds
     east and `timezone_hour` and `timezone_minute` its parts, each with its sign. `extract` is `numeric`;
     `date_part` is PostgreSQL's `float64`, the nearest `float64` to the same value, and reads a `date` as
     its midnight (so its `hour` is 0). Both are nullable for a `date` or a timestamp, whose infinities
     give null in most fields (rule 9).
   - **`date_trunc(unit, x[, zone])`** of a `timestamp(p)` or `timestamptz(p)` is the same type; the zone
     is for a `timestamptz` only. `unit` is one of `microseconds`, `milliseconds`, `second`, `minute`,
     `hour`, `day`, `week` (its Monday), `month`, `quarter`, `year`, `decade`, `century` or `millennium`, in
     any case (`R0006` otherwise); `decade`, `century` and `millennium` start, for astronomical year `y`,
     at `y ÷ 10 × 10`, `(y + 99) ÷ 100 × 100 − 99` and `(y + 999) ÷ 1000 × 1000 − 999` for `y > 0`, and at
     `−((8 − (y − 1)) ÷ 10) × 10`, `−((99 − (y − 1)) ÷ 100) × 100 + 1` and
     `−((999 − (y − 1)) ÷ 1000) × 1000 + 1` below (PostgreSQL's). With a zone, `x` is truncated on that
     zone's wall clock: below a day the result keeps the offset in force at `x`; from a day up the
     truncated reading is found again as `from_zone` finds it (§7.6). A start of a unit outside the
     finite range is `R0001`.
   - **`date_bin(stride, x, origin)`**, an `interval` and two timestamps of one family (any precisions),
     is that family's precision-6 type: the latest `origin + k × stride`, `k` an integer, not after `x`, so
     an origin after `x` works backwards. A stride holding months, or not greater than zero, is `R0006`;
     an infinite origin, or a result outside the finite range, is `R0001`.
   - **`make_date(year, month, day)`** (`int32`s) is a `date`: a negative year is BCE (−1 is 1 BCE) and
     year 0, a month outside 1–12 or a day the month lacks is `R0006`; a date outside `date`'s finite
     range is `R0001`. **`make_time(hour, minute, second)`** (`int32`, `int32`, `float64`) is a `time`:
     an hour outside 0–23, a minute outside 0–59 or a second that is not in `[0, 60)` is `R0006`; the
     second rounds half up to a microsecond, and a time that rounds to 24:00:00 is `R0001`.
     **`make_timestamp(year, month, day, hour, minute, second)`** is a `timestamp`, rolling into the next
     day where the second rounds up to it; **`make_timestamptz(…, zone)`** reads that reading in `zone`
     as `from_zone` does.
   - **`age(a, b)`**, two timestamps of one family, is an `interval`: PostgreSQL's symbolic difference.
     The later minus the earlier part by part (years, months, days, time of day); a negative time borrows
     a day, a negative day count borrows the length of the earlier operand's month, a negative month
     count a year; then the sign of `a − b`. An infinite operand is `R0001` (rule 9).
   - **`overlaps(s1, e1, s2, e2)`** is `bool`, `bool?` where an argument is nullable, and not strict:
     ISO/IEC 9075-2 §8.14 as PostgreSQL reads it, over four values of one family among `date`, `time`,
     `timetz`, `timestamp` and `timestamptz`, or for the timestamps with `e1` or `e2` an `interval` added to
     its start (calendar `add`, §7.12). A period's ends are put in order; a period with one null end is its
     other end alone; with `s1 < s2` the answer is `s2 < e1`, with `s1 > s2` it is `s1 < e2`, with
     `s1 = s2` true; null where a null end would have decided it, and null where both ends of a period are.
     Touching periods do not overlap. `timetz` compares in its order of rule 5.
   - **`isfinite(x)`** of a `date`, a timestamp or an `interval` is `bool`: false for the infinities.
   - **The statement-time functions.** `p` is an integer literal 0–6 (`Q3019` outside it, `Q3002` for
     anything else). Each rounds the statement's timestamp half up to `p` (rule 2), then:
     `current_timestamp(p)` is it; `localtimestamp(p, zone)` is its reading on the zone's wall clock,
     `localtime(p, zone)` that reading's time of day, and `current_time(p, zone)` that time with the
     offset in force; `current_date(zone)` is the date of the unrounded reading. Every call in one
     statement reads the same timestamp. They are volatile in a definition (`Q6006`).
   - **`at_zone(timetz(p), zone) → timetz(p)`** keeps the UTC time and takes the offset the zone has at
     the statement's timestamp; `at_zone(timestamptz(p), zone) → timestamp(p)` and
     `from_zone(timestamp(p), zone) → timestamptz(p)` keep their operand's precision.
8. **Nulls and edges.** Strict. A result outside the type's range is `R0001`. A zone that is not one is `R0006`.
9. **Infinity.** `date`, `timestamp` and `timestamptz` (at every precision) also hold `-infinity` and
   `infinity`, PostgreSQL's special values, held as the least and greatest values of their integer: `date`'s
   `int32` −2³¹ and 2³¹ − 1, the timestamps' `int64` −2⁶³ and 2⁶³ − 1. No finite value uses those two
   integers, so the finite range of `timestamptz` ends at `+294247-01-10T04:00:54.775806Z`. The encodings are
   unchanged (§12.6, `on-disk-format.md` §4.4 and §4.6, `wire-protocol.md` §6.3): every encoding of these types
   is its integer, so the infinities sort below and above every finite value in `cmp`, the orderings, keys and
   `memcmp` alike, and `same(infinity, infinity)` is true. A decoder MUST read those integers as the
   infinities, never as dates.
   - **Text.** `infinity` and `-infinity` print so; `+infinity` and every case are parsed (`sql.md`
     `DATE 'infinity'`).
   - **Arithmetic** (PostgreSQL's). An infinity plus or minus any interval or day count is itself;
     a finite result that would reach either reserved integer is `R0001`. A difference with an infinite
     operand (`sub(date, date)`, `sub(timestamp, timestamp)`, `sub(timestamptz, timestamptz)`, `age`) is
     `R0001` (SQLSTATE 22008), since no interval is infinite; so is `infinity − infinity`.
   - **Casts.** `date ↔ timestamp`, the zone functions and precision changes keep an infinity; an infinite
     `timestamp` or `timestamptz` cast to `time` or `timetz`, or an infinity into a type that has none, is
     `R0006`.
   - **Functions.** `extract` of `year`, `isoyear`, `decade`, `century`, `millennium`, `epoch` and `julian` is
     the `numeric` `Infinity` or `-Infinity`; of any other field, null. `date_trunc` and `date_bin` keep an
     infinity; `isfinite` is false. A window `range` offset (§6.8) moves an infinite key nowhere.
10. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<datetime type>` (`DATE`, `TIME`, `TIMESTAMP`, each `WITH` and
   `WITHOUT TIME ZONE`, with `<time precision>` and `<timestamp precision>`; features F051, F411, F555);
   PostgreSQL 17 §8.5.

### 2.12 Intervals

1. **Values.** `interval` (§2.1) stays PostgreSQL's (months, days, µs) triple; SQL's `INTERVAL` without a qualifier
   names it. The standard's qualified intervals are two further types:
   - `interval_ym(q, l)`, `q` one of `year`, `month`, `year to month`: a signed whole number of months; with `q`
     `year`, a multiple of 12. Its leading field (years, or months for `month`) has at most `l` digits,
     `1 ≤ l ≤ 9`.
   - `interval_dt(q, l, p)`, `q` one of `day`, `hour`, `minute`, `second`, `day to hour`, `day to minute`,
     `day to second`, `hour to minute`, `hour to second`, `minute to second`: a signed number of µs, a day being
     exactly 86,400 s; a multiple of `q`'s last field (one hour for `day to hour`), and of 10^(6 − p) µs when the
     last field is `second`, `0 ≤ p ≤ 6` (`p` is 0 otherwise); its leading field has at most `l` digits.
   - Each is further held to its encoding (rule 6): at most 2^31 − 1 months and at most 2^63 − 1 µs in
     magnitude, rounded down to a multiple of the type's step, whichever bound is smaller (so `interval_ym(year,
     9)` stops at 178,956,970 years and `interval_dt(day, 9, 0)` at 106,751,991 days). The range is symmetric,
     so negation and `abs` never overflow; a value past it is `R0001` wherever it is computed.
2. **Comparison.** `interval_ym` and `interval_dt` are totally ordered by their one number, so they are
   orderable and may be keys, unlike `interval` (§3.2 rule 4). The two families never meet: no common type,
   coercion or cast joins them (`Q3001`, `Q3012`), as ISO/IEC 9075-2 makes year-month and day-time
   intervals incomparable.
3. **Coercions and casts.** Within a family, to a qualifier and precisions that hold every value (§4.1 rule 12);
   each family to `interval` (`interval_ym` to (months, 0, 0); `interval_dt` to (0, whole days, the remaining
   µs)), lossless. `Cast` from `interval` to `interval_ym` needs zero days and µs, and to `interval_dt` zero
   months, else `R0006`. `Cast` to a qualifier with a coarser last field truncates toward zero (ISO/IEC 9075-2
   §6.13); a leading field beyond `l` digits is `R0001` (SQLSTATE 22015, *interval field overflow*). An exact
   number — an integer, a `decimal` of any precision or `numeric` — casts to and from a single-field qualifier
   (`CAST(5 AS INTERVAL DAY)`), counting that field's units: to the interval its fraction truncates toward zero
   and a `numeric` NaN or infinity is `R0006`; from it the count is exact (scale `p` for `second(l, p)`, else
   0) and is fitted to a `decimal` as an assignment is. Text both ways.
4. **Text forms.** `interval_ym`: `P`, then `<n>Y` and `<n>M` for each non-zero part, `P0M` for zero, with a
   leading `-` when negative (`-P1Y2M`). `interval_dt`: `P`, `<n>D` when there are days, then `T` and `<n>H`,
   `<n>M`, `<s>S` for each non-zero part (`s` with the `time` fraction rule), `PT0S` for zero, a leading `-` when
   negative (`P1DT2H0.5S`). The text depends on the value alone, not on the qualifier: an `interval day to
   second` of 25 hours prints `P1DT1H`, an `interval hour` of the same value too, and an `interval month` of 14
   months `P1Y2M`. Reading text takes only the printed form (`P14M`, `PT24H`, `P0D` and `-PT0S` are `R0006`),
   whose value the type must hold (`R0006` for one off its step or past its leading precision). SQL's literals use ISO's interval strings with the qualifier written
   (`INTERVAL '1-2' YEAR TO MONTH`, `INTERVAL '3 04:05:06.5' DAY TO SECOND`; `sql.md` §2.5).
5. **Arithmetic** (§4.4 rule 8). `add`/`sub`/`neg`/`abs` within a family give the family with the wider qualifier
   and precisions; `mul` (either way round) and `div` (interval first) by an exact number — an integer, a
   `decimal` of any precision or `numeric` — or a float round the exact product or quotient once, half away from
   zero, to the type's step. Overflow of `l` digits or of the encoding is `R0001`, and so is a NaN factor or a
   product with an infinity; division by zero is `R0002`, by an infinity 0.
6. **Encoding.** `interval_ym` is an `int32` of months, `interval_dt` an `int64` of µs (§12.6).
7. **Nulls and edges.** Strict. `extract` reads the fields of a qualified interval as the qualifier names them:
   `year`, `month`, `day`, `hour`, `minute` and `second` where the qualifier spans the field, the leading field
   holding every unit above it (`extract('hour', x)` of 25 hours of `hour to second` is 25), each with the
   value's sign, `second` with its fraction at scale 6; `epoch` of an `interval_dt` is its seconds at scale 6.
   Any other field is `R0006`. `date_part` gives the same value as `float64`.
8. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<interval type>`, §10.1 `<interval qualifier>` (feature F052);
   PostgreSQL 17 §8.5.4, whose `INTERVAL` with fields TernDB reads as these types.

### 2.13 Arrays

1. **Values.** `array<T>` is an ordered sequence of zero or more elements of type `T`, indexed from 1;
   `array<T, m>` has at most `m`, `1 ≤ m ≤ 2³¹ − 1`, and `array<T>` at most 2³¹ − 1 (`R0012` past it, from any
   operation that would build a longer one). `T` is any type, including an array, a record or a relation
   type, and is usually nullable: SQL's `T ARRAY` is `array<T?>`. An array is a value, not a relation: it is
   compared with `eq`, has a text form and may be a key, and it is a relation only after `Unnest` (§6.14) or a
   `Cast` to `list<T>`.
2. **Construction.** `array_of(x₁, …, xₙ) → array<T>` (`T` the common type of its arguments, `n ≥ 0`; never
   null, a null argument being a null element; an empty call is typed only as the operand of a `Cast` to an
   array type, whose target it takes, and is `Q3002` anywhere else); `array_from(r) → array<T>` of a relation
   `r` whose element is a record of one field of type `T` (that field of each element) or a scalar `T` (§2.5
   rule 2), in the order of a list and an unspecified order of a bag, nullable only when `r` is (a record of
   another width is `Q5009`); and in SQL `ARRAY[…]`, `ARRAY(query)` (`array_from(Relation(query))`) and the text
   form (`Cast` from `text`: the tree has no array literal, §7.3).
3. **Assignment and casts.** Storing an array of more than `m` elements is `R0012` (SQLSTATE 2202F, *array data,
   right truncation*), and so is a `Cast` to `array<T, m>`. Casts are elementwise (`array<T> → array<U>` when
   `T` casts to `U`), `array<T> ↔ list<T>` (order kept), and to and from `text`. The bound is checked before
   any element converts, at every level: an array both longer than `m` and holding an element that does not
   convert (or a nested array that does not fit its own bound) is `R0012`, from an array, a `list` or the text
   form alike; within the bound, the first element that does not convert gives its own error. Text that does
   not spell an array at all is `R0006`, whatever the bound.
4. **Text form.** PostgreSQL's: `{`, the elements' text forms separated by `,`, `}`; null is `NULL`; an element
   is double-quoted, with `\` before `"` and `\`, when it is empty, equals `NULL` in any case, or contains
   `{`, `}`, `,`, `"`, `\` or white space. A nested array is a nested `{…}` (`{{1,2},{3}}`; nested arrays need
   not be rectangular).
5. **Comparison.** `eq` is ISO's: `false` when the cardinalities differ or a pair of elements is `eq`-false,
   else null when a pair is null, else `true`. `lt` … `ge` and `cmp` are lexicographic by element (`cmp` with
   null lowest, §3.3), a proper prefix first, as `list<E>` (§3.3 rule 7); an element pair that is null before
   one has decided makes `lt` null, as for records (§3.2 rule 2). `same` is elementwise `same`.
6. **Operators.** `element(a, i)` (SQL `a[i]`; an index outside `1 … cardinality(a)` is `R0011`, SQLSTATE 2202E,
   *array element error*, and a null index gives null), `try_element(a, i)` (null outside the bounds, which is
   PostgreSQL's `a[i]`), `slice(a, i, j)` (PostgreSQL's `a[i:j]`, clamped: the elements from `max(i, 1)` to
   `min(j, cardinality(a))`, none when those cross), `cardinality → int64`,
   `max_cardinality` (null when unbounded), `concat` (`||`; the bound is the sum, or none), `array_append`,
   `array_prepend`, `trim_array(a, n)`, `array_position`, `array_positions`, `array_remove`, `array_replace`,
   `array_to_string`, `string_to_array`, `array_length(a, 1)`, `array_lower`, `array_upper`, `array_ndims`,
   `contains_all` (`@>`), `contained_by` (`<@`), `overlaps` (`&&`), and the aggregate `array_agg`. SQL's
   `x op ANY (a)` and `x op ALL (a)` read an array as the relation `Unnest` gives, a null array giving null
   (`sql.md` §5.8 rule 8).
   **The rest, as PostgreSQL 17 has them for one dimension**: `max_cardinality(a) → int64?`, `m`, null when
   unbounded. `array_append(a, x)` and `array_prepend(x, a)` `→ array<V, m + 1>` (`V` the common type of `T` and
   `x`; no bound when `a` has none) are strict in `a` only, `x` null adding a null element (PostgreSQL also
   takes a null `a` as empty). `trim_array(a, n)` drops the last `n`; `n` outside `0 … cardinality(a)` is `R0011`.
   `array_position(a, x [, from]) → int64?` is the first index at or after `from` (default 1) whose element is not
   distinct from `x` (both null, or `eq`, or `same`), null when none; `array_positions(a, x) → array<int64>`
   every such index; `array_remove(a, x)` drops every such element and `array_replace(a, x, y)` replaces each by
   `y` (`→ array<V, m>`); all four are strict in `a` only. `array_to_string(a, sep [, null_text]) → text` joins the
   elements' text forms (§3.5; a nested array's elements in turn, as PostgreSQL's dimensions), a null element
   written as `null_text` or left out without it; strict in `a` and `sep`. `string_to_array(s, sep [, null_text])
   → array<text?>` splits `s` at each `sep`, into characters when `sep` is null and whole when it is empty, `''`
   giving `{}`, a field equal to `null_text` null; strict in `s`. `array_length(a, 1)`, `array_lower(a, 1)`,
   `array_upper(a, 1)` and `array_ndims(a)` `→ int64?` are `cardinality`, 1, `cardinality` and 1 for a non-empty
   array, null for an empty one and for any other dimension. `contains_all(a, b)` is true when every element of
   `b` is `eq`-true to one of `a` (so a null element is in nothing), `contained_by(a, b)` is `contains_all(b, a)`,
   `overlaps(a, b)` is true when some element of each is `eq`-true; each `→ bool`, strict. `array_agg(x)` (§6.7)
   is the values of `x`, nulls kept, in its reading order (its `order`, which it honours), `→ array<X>?`, null
   over no rows.
   **Typing**, for `a: array<T, m>` and integer indexes: `element(a, i) → T`, made nullable when `a` or `i`
   is; `try_element(a, i) → T?`; `slice(a, i, j) → array<T, m>`; `cardinality(a) → int64`; `concat(a, b)`
   with `b: array<U, n>` `→ array<V, m + n>`, `V` the common type of `T` and `U`, with no bound when either
   has none or the sum passes 2³¹ − 1. Each is strict: a null argument gives null, and the result is
   nullable when an argument is. `concat` names this function when either argument is an array, and the
   character-string one (§2.8 rule 6) otherwise.
   **Assignment through subscripts** (SQL's `SET a[i₁]…[iₙ] = x`, `sql.md` §3.3 rule 4; Q237, Q239):
   `element_assign(a, x, i₁, …, iₙ) → array<T, m>`, `n ≥ 1`, each `iₖ` an integer and `a` an array to depth
   `n`, whose element type there `x` fits (its common type with `x`'s is that type; else `Q3002`); never null,
   and not strict. It is `a` with element `i₁` replaced by `x` when `n = 1`, and by `element_assign(a[i₁], x,
   i₂, …, iₙ)` otherwise. A null `a`, and a null or missing array on the way, is `{}`; an index past the end
   pads with null elements, as PostgreSQL's one-dimensional arrays do, and past `m` (or 2³¹ − 1) is `R0012`.
   An index below 1 (PostgreSQL would move the lower bound, which TernDB arrays do not have), a null index,
   and a null element — `x` or the padding — where the element type is not nullable are `R0011`.
7. **Encoding.** As a relation of `T` (DISK §4.5, WIRE §6.2 relation node); the key form is in DISK §4.6.
8. **Nulls and edges.** A null array and an empty array differ: `cardinality(null)` is null, of `{}` 0.
   PostgreSQL's multi-dimensional arrays (one value of fixed rank and rectangular shape) and its non-1 lower
   bounds are **deferred** (decision Q95): an array of arrays holds a matrix meanwhile, and the compatibility
   layer cannot yet carry a PostgreSQL array value of rank above 1 or a lower bound other than 1 (`R0006`); SQL's `T[m]` does not bound the array, as in PostgreSQL, while
   `T ARRAY[m]` does, as in ISO.
9. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<array type>` (features S091, S092, S094–S098); PostgreSQL 17 §8.15.

### 2.14 Multisets

1. SQL's `T MULTISET` is `bag<T?>` (§2.5): the existing relation type, so a multiset can be stored, nested,
   unnested and grouped like any bag. Its element is any type §2.5 rule 2 allows, a multiset included:
   `T MULTISET MULTISET` is `bag<bag<T?>?>` (decision Q94).
2. **Operators.** `cardinality → int64`, `set(m)` (duplicates removed by `same`), `element(m)` (the one element;
   null for an empty multiset, `R0003` for more than one), `member_of(x, m)`, `submultiset_of(m₁, m₂)`,
   `is_a_set(m)`, `multiset_union`, `multiset_intersect` and `multiset_except`, each with `all` or `distinct`,
   the aggregates `collect`, `fusion` and `intersection`, and `Unnest`. `multiset_eq(m₁, m₂)` is SQL's `=` on
   multisets: null when either is null; `false` when the cardinalities differ; `true` when they are `same` and
   neither holds an element containing a null; otherwise, after pairing off `same` non-null elements, null when
   every remaining element of each side could pair with a null-containing element of the other, else `false`.
   `eq` and the orderings stay refused on relation types (§3.2 rule 4, `Q3006`).
   **Typing and the rest of the semantics** (decisions Q260–Q263). Every multiset argument is a `bag` (a `list`
   or an array is `Q3002`), and two multisets' elements take their common type (`Q3001` where none exists).
   `cardinality(m) → int64` and `is_a_set(m) → bool`, nullable when `m` is; `set(m)` has `m`'s type;
   `element(m)` the element type, nullable. `member_of`, `submultiset_of` and `multiset_eq` give `bool`,
   nullable when an argument is or a value compared may hold a null. `multiset_union`, `multiset_intersect`
   and `multiset_except` take `(m₁, m₂)`, which is `all`, or `(m₁, m₂, all)` with `all` a `bool`, and give
   `bag<E>` of the common element `E`; `all` keeps counts (the sum, the lesser, the difference), and distinct
   is `set` of the union and of the intersection and, for except, one of each element of `m₁` absent from
   `m₂`; a kept element is its first occurrence in `m₁`, then `m₂`. Every operator gives null where an
   argument is null, except the value `x` of `member_of(x, m)`, which is compared like any other (so
   `member_of(null, m)` is false for an empty `m` and null otherwise; decision Q266). The predicates compare elements under `eq` where it is defined and, through a relation
   inside the element, a record's fields and a list's or array's elements pairwise and a bag's `multiset_eq`;
   "could pair" means one of the two holds a null and that comparison is not false. `member_of(x, m)` is
   false for an empty `m`, true where an element equals `x`, else null where a comparison is, else false.
   `submultiset_of(m₁, m₂)`, after pairing off `same` elements that hold no null, is true when none of
   `m₁` is left, false when more of `m₁` than of `m₂` are left, null when every element of `m₁` left could
   pair with one of `m₂` left, else false. `set` and `is_a_set` tell duplicates by `same` (two nulls are
   duplicates); `set` keeps first occurrences in order. The aggregates `fusion(m)` and `intersection(m)`
   take a `bag` and give it nullable: `multiset_union` and `multiset_intersect` (`all`) of the non-null
   multisets in reading order, null where there are none.
3. **Encoding, text.** A bag's (DISK §4.5, WIRE §6.2). A multiset has no text form and is not a key component.
4. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<multiset type>` (features S271, S272, S274, S275); PostgreSQL has
   none.

### 2.15 Rows

1. SQL's `ROW(f₁ T₁, …)` is the record `{f₁: T₁, …}` (§2.3), and a PostgreSQL composite type is a named record
   (`ddl.md` §2.8). A row value constructor `ROW(a, b)` or `(a, b)` outside a comparison builds a `Record` with
   fields `f1`, `f2`, …, as PostgreSQL names them.
2. **Comparison** is §3.2 rule 2's row comparison, which is ISO's. A record whose fields are all orderable and
   key-encodable may be a key component (DISK §4.6).
3. **Text form.** PostgreSQL's composite form: `(`, the fields' text forms separated by `,`, `)`; a null field is
   empty; a field is double-quoted, with `"` doubled and `\` before `\`, when it is the empty string or contains
   `(`, `)`, `,`, `"`, `\` or white space. An enum field is its tag; a nested record or an array field is its own
   form, quoted by this rule. Parsing skips white space outside quotes, before and after each field and around
   the parentheses; inside quotes `""` and `\` before any character stand for that character. An unquoted
   field runs to `,` or `)`, less its trailing white space, and may not hold `(`, `"` or `\`; an empty field is
   null. A record of no fields is `()`, and `()` is one null field where the type has one. Fewer or more fields
   than the type's, a null in a field that is not nullable, and anything after `)` are `R0006`. *PostgreSQL keeps
   unquoted white space as part of a field and reads `\` and quotes anywhere in one; TernDB reads each field
   whole, quoted or not, so a text has one reading.* A record whose fields all have a text form has one; a
   record holding a union other than an enum, or a relation, has none (`Q3012`).
4. **Operators.** `Field` (SQL `(x).f`; `Field` of a null record is null), `Record`, comparisons, and SQL's
   `IS [NOT] DISTINCT FROM` (`not(same(…))`, `same`). `is_null` and `is_not_null` test the value itself, so a
   record of null fields is not null in the tree; SQL's `IS [NOT] NULL` on a row is ISO's fieldwise test, which
   the front end writes out (`sql.md` §5.8 rule 12).
5. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<row type>` (feature T051); PostgreSQL 17 §8.16.

### 2.16 JSON

1. **`json`** (§2.1, §3.5) is ISO's JSON type, held in RFC 8785 canonical form, unchanged. It refuses a name twice
   in one object, which ISO leaves to `WITH UNIQUE KEYS`.
2. **`jsonb`** is PostgreSQL's: a JSON value whose objects have unique keys (the **last** of duplicates wins),
   held with each object's keys ordered by octet length, then octets, as PostgreSQL stores them; whose numbers
   are `numeric` values (any precision, display scale kept: `1.10` stays `1.10`; no NaN or infinity); and whose
   strings are any text without U+0000. Its text form is PostgreSQL's output: `", "` between members and
   elements, `": "` after a key, strings escaped with `\"`, `\\`, `\b`, `\f`, `\n`, `\r`, `\t` and `\u00XX` for
   other controls, numbers in their `numeric` text form. Nesting deeper than 256 is `R0006`.
3. **Comparison.** `json` as before (`eq`, no ordering). `jsonb` is orderable, by PostgreSQL 17 §8.14.4's
   order: object > array > boolean > number > string > null; objects by pair count, then key and value pairs in
   stored order; arrays by element count, then elements; strings by octets (PostgreSQL uses the database
   collation; Q151); numbers numerically, so `1.0` and `1` are `same`. An empty top-level array sorts by its kind,
   above `null` (PostgreSQL puts it below; Q150).
4. **Casts.** `json ↔ jsonb` (to `json` by RFC 8785, `R0006` for a number outside binary64), `text ↔ jsonb`, and
   `jsonb` to `bool`, the numeric types and `text` when it is a scalar of that kind (else `R0006`).
5. **Operators.** For both: ISO's SQL/JSON functions `is_json(text, kind, unique)` (SQL `IS JSON [VALUE | ARRAY |
   OBJECT | SCALAR] [WITH UNIQUE KEYS]`), `json_value`, `json_query`, `json_exists`, `json_table`, `json_object`,
   `json_array`, `json_objectagg`, `json_arrayagg`, `json_scalar`, `json_serialize` and the SQL/JSON path
   language, lax and strict (ISO/IEC 9075-2:2023, features T811–T840); for `jsonb` PostgreSQL's `->`,
   `->>`, `#>`, `#>>`, `@>`, `<@`, `?`, `?|`, `?&`, `||`, `-`, `#-`, `@?`, `@@`, subscripts, `jsonb_set`,
   `jsonb_insert`, `jsonb_typeof`, `jsonb_array_length`, `jsonb_each`, `jsonb_object_keys`,
   `jsonb_array_elements`, `jsonb_build_object`, `jsonb_build_array`, `jsonb_agg`, `jsonb_object_agg`, `to_jsonb`,
   `jsonb_strip_nulls`, `jsonb_pretty` and `jsonb_path_query`/`_exists`/`_match` (PostgreSQL 17 §9.16).
   1. **The tree's functions.** The operators are functions of two arguments, the left a `jsonb` value:
      `jsonb_field(j, k)` (`->`, `k` a key of a character string type or an index of an integer type),
      `jsonb_field_text(j, k)` (`->>`), `jsonb_extract_path(j, p)` (`#>`, `p` a `text[]`),
      `jsonb_extract_path_text(j, p)` (`#>>`), `jsonb_contains(j, b)` (`@>`, `b` a `jsonb`), `jsonb_contained(j,
      b)` (`<@`), `jsonb_exists(j, k)` (`?`), `jsonb_exists_any(j, ks)` (`?|`, `ks` a `text[]`),
      `jsonb_exists_all(j, ks)` (`?&`), `jsonb_concat(j, b)` (`||`), `jsonb_delete(j, k)` (`-`, `k` a key, an
      index or a `text[]` of keys) and `jsonb_delete_path(j, p)` (`#-`). The functions are `jsonb_set(j, p, v[,
      create_missing bool])`, `jsonb_insert(j, p, v[, insert_after bool])`, `jsonb_typeof(j)`,
      `jsonb_array_length(j)` (`int32`), `jsonb_strip_nulls(j)`, `jsonb_pretty(j)` (`text`, four-space indents),
      `jsonb_build_object(k₁, v₁, …)` (an even count of arguments of any type with a JSON form),
      `jsonb_build_array(v…)` and `to_jsonb(v)`. The set-returning functions give a `list` of their rows
      (§2.5), which `Unnest` (§6.14) lays out: `jsonb_each(j)` a `list<{key: text, value: jsonb}>`,
      `jsonb_each_text(j)` a `list<{key: text, value: text?}>`, `jsonb_object_keys(j)` a `list<text>`,
      `jsonb_array_elements(j)` a `list<jsonb>` and `jsonb_array_elements_text(j)` a `list<text?>` (Q225).
      Any other argument types are `Q3002`.
   2. **Results.** `->`, `->>`, `#>` and `#>>` are nullable whatever their arguments: a missing key or element, an
      index on an object, a key on an array or a path through a scalar is SQL null; every other function is
      null exactly when an argument is, except `jsonb_build_object` and `jsonb_build_array`, which write SQL null
      as JSON `null`. A negative index counts from the end; a path step reads as an index the way PostgreSQL's
      `strtoint` does (spaces before, a sign). A path is a `text[]`, and a null step makes `#>` null and `#-`
      `R0006`.
   3. **Values.** `to_jsonb` gives a number for the integer, decimal, `numeric` and finite float types (display
      scale kept), a boolean for `bool`, a string in the type's own text form otherwise (Q152), an array for an
      array and an object for a record. A float's NaN and infinities are the strings `"NaN"`, `"Infinity"` and
      `"-Infinity"`. A set-returning function's rows are an object's members in stored key order (rule 2)
      or an array's elements in order, only the top level; the `_text` forms write a string as its text,
      JSON `null` as SQL null and anything else in its text form, as `->>` does (Q226).
   4. **Refusals** at run time are `R0006` with PostgreSQL 17's message (Q154): `jsonb_each` and
      `jsonb_each_text` of an array or a scalar ("cannot call jsonb_each on a non-object"),
      `jsonb_object_keys` of an array or a scalar ("… on an array", "… on a scalar"), and
      `jsonb_array_elements[_text]` of an object or a scalar ("cannot extract elements from an object",
      "… from a scalar") (Q228).
   5. **ISO's SQL/JSON functions** (ISO/IEC 9075-2:2023 §6.33–§6.35, §7.11; PostgreSQL 17 §9.16.3–§9.16.4).
      A **context item** is a `json`, `jsonb` or character string value; a character string is read as
      `jsonb` reads text, and text that does not read is `R0006` whatever `ON ERROR` says (Q280). A path is
      a character string read as rule 5.8 reads one (`R0019`, `R0017`). **`passing`** is a record whose
      fields are the path's variables, each of a type with a JSON form (rule 5.3), the empty record without
      `PASSING`; a variable the path names and `passing` does not hold is `R0020` (`undefined_object`),
      always raised (Q282). A **behaviour** is a lower-case word, its **default** a value of the call's
      result type (a typed null when the word is not `default`). Running the path can fail with a **soft
      error**: `R0020` (or `R0002`, `R0001`; Q242) for an error the path raises, `R0024`, `R0026`, or the
      `R0006` of a conversion to the result type. `ON ERROR` handles a soft error: `null`, `unknown`,
      `true`, `false`, `empty_array`, `empty_object` and `default` give their value, `error` raises it.
      `ON EMPTY` handles a path that yields no item; its `error` raises `R0025`, which `ON ERROR` does not
      catch (Q281). Every query function is null when its context item or path is null. Any other argument
      types are `Q3002`.
      1. `is_json(x, kind, unique)` → `bool`, null when `x` is: whether `x` is JSON whose top level is of
         `kind` (`'value'`, `'array'`, `'object'`, `'scalar'`), and, when `unique`, every object at every depth
         names each key once. A `json` or `jsonb` value always is JSON with unique keys; a character string
         is JSON when it reads as `jsonb`, so text holding `\u0000` is not (Q287).
      2. `json_value(ctx, path, passing, returning, on_empty, empty_default, on_error, error_default)` →
         `returning`, nullable: the one scalar item the path yields as the type of the typed null
         `returning`, any type with a JSON form that is not an array, record, union or collection. JSON
         `null` is SQL null; a string is cast from its text, a number to a numeric, integer, float, decimal
         or character string type, a boolean to `bool` or a character string; any other conversion is a
         soft `R0006`. More than one item is a soft `R0024`, an array or object a soft `R0026`. Behaviours:
         `error`, `null`, `default`.
      3. `json_query(ctx, path, passing, returning, wrapper, quotes, on_empty, empty_default, on_error,
         error_default)` → `returning`, nullable; `returning` a `json`, `jsonb` or character string typed
         null (SQL without `RETURNING` writes `jsonb` for a `jsonb` context item and `json` for any other;
         Q283). `wrapper` is `'without'`, `'conditional'` (wrap
         unless the path yields one array or object) or `'unconditional'`; the items wrapped are one array,
         and unwrapped more than one item is a soft `R0024`. `quotes` `'omit'` (only without a wrapper)
         takes a string's quotes off: for a character string result the string's own text, for `json` or
         `jsonb` the string read as JSON (a soft `R0006` when it does not read). A character string result
         holds the `jsonb` text form (Q283). Behaviours: those of `json_value` and `empty_array`,
         `empty_object`.
      4. `json_exists(ctx, path, passing, on_error)` → `bool`, nullable: whether the path yields an item;
         `on_error` is `'false'`, `'true'`, `'unknown'` or `'error'`. A predicate path whose result is
         unknown gives null.
      5. **Constructors.** `json_object(on_null, unique, returning, k₁, v₁, …)` → `returning`: an object of
         the members in the order written, each key a character string (a null key is `R0006`) and each
         value of a type with a JSON form, converted as `to_jsonb` converts it (rule 5.3), a `json` or
         `jsonb` value embedded as itself. `on_null` is `'null'` (a null value is JSON `null`) or `'absent'`
         (the member is left out). A key named twice is `R0027` when `unique`, and also when `returning` is
         `json`, which holds a name once (rule 1, Q285); otherwise the last is kept, as `jsonb` keeps it.
         `json_array(on_null, returning, v…)` → `returning`: an array of the values in order, `on_null` as
         for `json_object`. `json_scalar(v)` → `json`, null when `v` is: a number, boolean, character string
         or datetime value as a `json` scalar. `json_serialize(j, returning)` → `returning`, a character
         string type, null when `j` is: a `json` value's canonical text, a `jsonb` value's text form, a
         character string as given once it reads as JSON (`R0006` when it does not). None of these is null
         when its other arguments are. `returning` is a typed null of `json`, `jsonb` or a character string
         type (the text form, Q283). In SQL, `v FORMAT JSON` is `Cast(v, jsonb)` (Q284). A `DEFAULT` argument
         of `json_value` and `json_query`, and a `json_table` column's `empty_default` and `error_default`,
         are the one exception to an argument's evaluation for every row: each is evaluated only for a row
         whose behaviour takes it, over that row alone, so an error it would raise is raised only there
         (Q288).
      6. `json_table(ctx, passing, plan)` → an array of records, one per row, which `Unnest` (§6.14) lays
         out; SQL writes it as a `FROM` item (`sql.md` §5.10). `plan` is a record of `path`, `on_error`
         (`'error'` or `'empty'`, the top plan only) and `columns`, a record with one field per column, named
         by it: `kind` `'ordinality'` (an `int64` counting the plan's items from 1 per parent item); `kind`
         `'value'`, `'query'` or `'exists'`, with `path`, `type` (a typed null), the behaviours and defaults
         of the query function of that name and, for `'query'`, `wrapper` and `quotes`; or `kind`
         `'nested'` with its own `path` and `columns`. Every column is nullable; the record's fields are the
         columns in order, a nested plan's in its place, and a name twice is `Q2004`. A plan's path run over
         its parent's item gives the plan's items; each gives one row of its own columns, **outer-joined** to
         the rows of its nested plans, which are **unioned** with one another: a row of one nested plan has
         the other nested plans' columns null, and an item no nested plan gives a row for gives one row with
         every nested column null (PostgreSQL's default plan, `OUTER` and `UNION`; Q289). A path's soft error
         gives no rows under `'empty'` and is raised under `'error'`; a null context item gives no rows.
      7. **Aggregates** (§6.7). `json_arrayagg(v, on_null, returning)` → `returning`, nullable: an array of
         the group's values in the aggregate's `order`, `on_null` `'absent'` by default in SQL;
         `json_objectagg(k, v, on_null, unique, returning)` → `returning`, nullable: an object of the group's
         members, keyed as `json_object` keys them (`R0027`, `R0006` likewise). Each is null over no rows,
         but not when `absent` leaves out every value of a group that has rows: that is `[]` or `{}`, as in
         PostgreSQL (Q286). Each honours `filter`.
   6. **Aggregates** (§6.7), each honouring `order`, `filter` and `distinct`, and each null over no rows:
      `jsonb_agg(v) → jsonb?`, an array of the values in the call's reading order, each as `to_jsonb` makes it,
      so SQL null is JSON `null` (Q230); `jsonb_object_agg(k, v) → jsonb?`, an object of the pairs, where the
      last of a key read twice wins, as in any `jsonb` object (Q232), and a null key is `R0006` (`field name
      must not be null`; Q231). `v` is of any type with a JSON form; `k` is a scalar one, written as its text
      as `jsonb_build_object` writes a key, so an array, a record, `json` or `jsonb` key is `Q3002` (Q233).
      `json_agg(v) → json?` and `json_object_agg(k, v) → json?` are the same values in `json`'s RFC 8785 form
      (rule 4), and `json_object_agg` refuses a key read twice with `R0006` (`duplicate JSON object key value`),
      since `json` holds no such object (rule 1; Q234). A result nesting deeper than 256 is `R0006`.
   7. **Subscripts** are PostgreSQL 14's, as `element` and `element_assign` on a `jsonb` first argument
      (Q235–Q238). A subscript is a key of a character string type or an index of an integer type (any
      width; PostgreSQL takes only those that convert to `integer` implicitly), else `Q3002`, and it is
      passed on as its text: an integer as its decimal digits, so `j[0]` of an object reads the key `"0"`
      and `j['1']` of an array its element 1. `element(j, k) → jsonb?` (SQL `j[k]`) is one step of `#>`
      (rule 5.2): an object's member, an array's element by an index read as `strtoint` reads one (negative
      from the end), and SQL null for a missing one, for a step into a scalar (JSON `null` included) and for
      a null `j` or `k`; a chain `j[a][b]` is `element(element(j, a), b)`. `slice` of a `jsonb` value is
      `Q3002`, *jsonb subscript does not support slices*. `element_assign(j, x, k₁, …, kₙ) → jsonb` (SQL
      `SET j[k₁]…[kₙ] = x`, `sql.md` §3.3 rule 4), `x` a `jsonb`, `n ≥ 1`, is PostgreSQL's
      `jsonb_set_element`, never null and not strict: a null `j` starts as `[]` when `k₁` is of an integer
      type and as `{}` otherwise; a null `x` is JSON `null`. Along the path an object's missing key is
      added, an array index past the end pads with JSON `null`s, and a missing rest of the path is created,
      each remaining step an array when it reads as an integer (holding that many `null`s before the next
      step, none for a negative one) and an object of that key otherwise. Refused, `R0006` with
      PostgreSQL's message: a null subscript (*jsonb subscript in assignment must not be null*), a step into
      a scalar, a scalar `j` included (*cannot replace existing key*), a step into an array that reads as no
      integer (*path element at position N is not an integer*), and a negative index before the start (*path
      element at position N is out of range*). A scalar at the last step is replaced.
   8. **SQL/JSON path functions** (PostgreSQL 17 §9.16.2). A path is a value of a character string type, read
      as an SQL/JSON path when the call runs (`R0019`, `R0017` for a bad `like_regex` pattern; Q240); `strict`
      or `lax` (the default) at its head picks the mode. `vars` is a `jsonb` object whose members are the
      path's `$name` variables, `{}` when left out; `silent`, `false` when left out, makes the errors it
      suppresses SQL's unknown, as PostgreSQL's does.
      - `jsonb_path_exists(j, path[, vars[, silent]])` → `bool`: whether the path yields an item.
      - `jsonb_path_match(j, path[, vars[, silent]])` → `bool`: the one boolean a predicate path yields, JSON
        `null` being SQL null; any other result is `R0020` (`singleton_sql_json_item_required`).
      - `jsonb_path_query(j, path[, vars[, silent]])` → `jsonb[]`: every item, in order. In the tree it is an
        array, which `Unnest` (§6.14) lays out as rows; SQL writes it as a `FROM` item (`sql.md` §5.1 rule 1,
        Q241).
      - `jsonb_path_query_array(j, path[, vars[, silent]])` → `jsonb`: every item, in order, as one array.
      - `jsonb_path_query_first(j, path[, vars[, silent]])` → `jsonb`: the first item, SQL null when none.
      - `jsonb_path_exists_opr(j, path)` and `jsonb_path_match_opr(j, path)` are `@?` and `@@`: the first two
        with no variables and `silent` true.
      - Each `_tz` form, `jsonb_path_exists_tz(j, path, vars, silent, zone)` and so on, takes all four and a
        time zone, and allows the datetime conversions and comparisons that need one, reading `zone` as
        `at_zone` does (§7.6; an unknown zone is `R0006`). Without `_tz` such a conversion is `R0020`
        (`feature_not_supported`) whatever `silent` says, and a datetime keeps the offset it was read with
        (Q243). A time converted to a time with a zone takes the offset `zone` has on the statement
        timestamp's date there.
      Every one is null when an argument is; `jsonb_path_match`, `jsonb_path_query_first`, the operators
      and any call with `silent` are nullable whatever their arguments. A datetime item is the JSON string of
      its PostgreSQL text (`"2017-03-10T12:00:00+00:00"`). An error raised while running a path is `R0020`
      with the condition in the `reason` detail, a division by zero `R0002` and a number past `numeric`'s range
      `R0001` (Q242); a result string holding U+0000 or nesting past 256 is `R0006`. Any other argument types
      are `Q3002`.
6. **Encoding.** `jsonb`: a binary form in rows (DISK §4.4: a kind tag, then a number's `numeric` encoding, a
   string's octets, or a container's count, little-endian `u32` end offsets counted from its first element, and
   the elements; an object's members in stored key order), its text form in parameters and results.
7. **Nulls and edges.** JSON `null` is a value, not SQL null: `'null'::jsonb` is not null, and `->` of a missing
   key is SQL null.
8. *Required by:* ISO/IEC 9075-2:2023 §6.1 `<JSON type>` (feature T801) and its SQL/JSON functions; PostgreSQL 17
   §8.14 (`jsonb`).

### 2.17 XML

1. **Values.** `xml` holds a well-formed XML 1.0 document or content (ISO's `XML(CONTENT(ANY))`, PostgreSQL's
   `xml`), as the text it was given, UTF-8; an encoding declaration naming another encoding is `R0006`.
2. **Comparison.** None: `eq`, `ne` and the orderings on `xml` are `Q3018` (§3.2 rule 5), and so are
   grouping, `Distinct`, a window partition and a set operation's comparison on it (§2.20 rule 4
   names them), and a key on it is `Q6005`, as in ISO and PostgreSQL. `same` is octet equality.
3. **Casts.** `text`, `varchar`, `char → xml` parse as `xmlparse(content …)`: text that is not well-formed is
   `R0014` (SQLSTATE 2200N, *invalid XML content*), and a document form that is not a document `R0013` (2200M).
   `xml → text` serialises.
4. **Operators.** ISO/IEC 9075-14's `xmlparse(document | content, …)`, `xmlserialize`, `xmlelement`,
   `xmlattributes`, `xmlforest`, `xmlconcat`, `xmlagg`, `xmlcomment`, `xmlpi`, `xmltext`, `xmlexists`, `xmlquery`,
   `xmltable` and `is_document`, and PostgreSQL's `xpath`, `xpath_exists` and `xml_is_well_formed`. Path
   expressions are XPath 1.0, as PostgreSQL's are; ISO's full XQuery is **deferred** (decision Q95).
   `xmlserialize(document …)` of a value that is not a document is `R0018` (SQLSTATE 2200L); a value that
   cannot be written as well-formed XML (a character XML 1.0 cannot spell, a comment holding `--`, a processing
   instruction's data holding `?>`) is `R0013` for the document form and `R0014` for content. Text is escaped
   (`&`, `<`, `>` in character data; `&`, `<`, `"`, tab, line feed and carriage return in attribute values),
   a childless element is written `<a/>`, attribute order is kept, and the namespace declarations a name needs
   are written where it is; `INDENT` puts the children of elements without text on their own lines.
   In the tree (decision Q120):
   - `xmlparse(kind: text, x: text) → xml`, `kind` `'document'` or `'content'` in any case (else `R0006`):
     the value is `x` itself once it parses as that kind; the XML 1.0 it reads includes Namespaces in XML 1.0,
     so an unbound prefix is not well-formed. SQL's `PRESERVE`/`STRIP WHITESPACE` change nothing, since the
     value is the text as given.
   - `xmlserialize(kind: text, x: xml, indent: bool) → text`: without `indent`, `x`'s text unchanged (for
     `'document'`, after `R0018` where it is not a document); with it, `x` written again by the rules above,
     its XML declaration kept where it has one. `Cast(xml → text)` is `x`'s text.
   - `is_document(xml) → bool`: at the top level one element and otherwise only comments, processing
     instructions and whitespace. `xml_is_well_formed(text) → bool` reads content.
   - `xmlelement(name: text, attributes: record, content…) → xml`: `name` is `text`, never nullable
     (`Q3002`); `attributes` a `Record` whose field names name the attributes, in order; each content
     argument `xml` or a scalar with a text form (an enum by its label), never a record, union, relation,
     array or range (`Q3002`). A null attribute or content value is left out, so the result is never null.
     An attribute named `xmlns` or `xmlns:p` declares a namespace, which the element's prefix and the other
     attributes' are resolved against (the `xml` prefix is always bound); a prefix nothing binds, or a name
     with an empty part, is `R0014`. Two attributes of one name are `Q2005` (decision Q122). A childless
     element is written `<a/>`: an empty text adds no node.
   - **Names.** The names of `xmlelement`, its attributes, `xmlforest`'s elements and `xmlpi`'s target are
     SQL identifiers, mapped to XML names when the operator runs by ISO/IEC 9075-14's mapping (decision
     Q123): a character that cannot stand where it is in an XML 1.0 name (`NameStartChar` first, `NameChar`
     after) is written `_xHHHH_`, its code point in upper-case hex, eight digits above U+FFFF; a leading `:`
     is `_x003A_`; the `_` of a `_x` already in the name is `_x005F_`; a leading `xml`, in any case, is kept.
   - `xmlforest(items: record) → xml`: an element for each non-null field, named by it; null where every
     field is (`xml?` when every field is nullable). Two fields of one name are `Q2005`.
   - A bare `NULL` or parameter as a constructor's content, attribute or item has no type to take, so it
     is `Q8007` (decision Q121).
   - `xmlconcat(xml…) → xml`, null where every argument is; the aggregate `xmlagg(xml) → xml?`, which honours
     `order`, null over no non-null values. `xmlcomment(text)`, `xmltext(text)` and `xmlpi(target: text
     [, data: text]) → xml` are strict in their text, `target` never nullable; `xmlpi` drops the
     whitespace that starts its data.
   - A constructor's content of type `xml` contributes its nodes, its XML declaration and DOCTYPE left out
     and entities expanded; any other value its text form (§3.5), a binary string in base64. Every
     constructor's result is the serializer's text, so it parses and serialises back to itself.
   - **Queries** (decisions Q290–Q299). Every path is XPath 1.0, run over the `xml` value parsed as content,
     so a value that is not a document is queried too, its root the context node (Q290). A path that does
     not compile, or fails as it runs, is `R0029` (*invalid XPath*), with details `offset` and `reason`. A
     result that is not a node-set (a number, string or boolean) is one item, and a node-set is as many
     items as it has nodes (Q291). An item is written as XML: an element or other tree node serialised, an
     attribute or namespace node, a number, string or boolean as its string value, escaped as text.
     `PASSING` variables are a `Record` named by the variables, each a scalar other than `xml` (an `xml`
     variable is `Q3002`, Q293), bound by its text form: a number as an XPath number, a boolean as a
     boolean, anything else as a string. A null path, context item, namespace array or variable makes the
     result null (`xmltable`: no rows).
   - `xpath(path: text, x: xml[, namespaces: text[][]]) → xml[]`: the items, in document order.
     `namespaces` is an array of `[prefix, uri]` arrays; a pair that is null, not of two, or holding a
     null is `R0006`. `xpath_exists(…) → bool`, the same arguments: whether there is an item, so
     `xpath_exists('1=0', x)` is true, as in PostgreSQL (Q291).
   - `xmlexists(path: text, x: xml, variables: record) → bool`: whether there is an item.
   - `xmlquery(path: text, x: xml, variables: record[, null_on_empty: bool]) → xml`: the items written one
     after another; no item gives the empty `xml` unless `null_on_empty` is true, when it gives null (the
     result is then `xml?`). SQL's default is `EMPTY ON EMPTY` (Q292). `null_on_empty` is never nullable.
   - `xmltable(row: text, x: xml, variables: record, namespaces: record, columns: record) → list of
     record`: one record per node `row` selects from the root, in document order. `namespaces` names
     each URI by its prefix. Each field of `columns` is a column of that name: `Record()` is the
     ordinality, an `int64` counting the row's nodes from 1 (one at most); `Record(path: text, default:
     T[, not_null: bool])` a column of type `T`, `xml` or a scalar, nullable unless `not_null` is there.
     The column path runs with the row node as context. An `xml` column takes the items written one
     after another, null when there are none; any other column the string value of the one node, or the
     string of a number, string or boolean, cast from text to `T` (a type text does not cast to is
     `Q3012`), null when the node-set is empty and `R0030` (*more than one XML item*) when it has more
     than one node. An empty cell takes `default`, which is evaluated only for empty cells, once each
     (Q294); one still null in a `not_null` column is `R0004` (Q296). A null row path, column path or
     namespace URI is `R0006` (Q297); every column path is compiled before the row nodes are read
     (Q298). SQL's `XMLTABLE` is an `Unnest` of this call (§6.14, Q295).
5. **Encoding.** Its text everywhere.
6. *Required by:* ISO/IEC 9075-14:2023 (SQL/XML) `<XML type>` (features X010 onward); PostgreSQL 17 §8.13.

### 2.18 Network addresses and bit strings

1. **`inet`**: an IPv4 or IPv6 host address with a prefix length (0–32 or 0–128). **`cidr`**: a network, whose
   address bits past the prefix are zero (else `R0006`). Text: dotted quad or RFC 5952 IPv6, then `/bits`, which
   `inet` omits for a full-length prefix; `cidr` input also takes PostgreSQL's abbreviated IPv4 (`10/8`).
   Ordering is PostgreSQL's: family (IPv4 first), then the bits both prefixes cover, then the prefix length, then
   the whole address. `cidr → inet` is an implicit coercion; `Cast(inet → cidr)` zeroes the host bits.
   Operators: `<<`, `<<=`, `>>`, `>>=`, `&&`, `~`, `&`, `|`, `add`/`sub` of an `int64`, `sub(inet, inet) → int64`,
   `host`, `hostmask`, `masklen`, `netmask`, `network`, `broadcast`, `family`, `set_masklen`, `abbrev`,
   `inet_same_family`, `inet_merge` (PostgreSQL 17 §9.12).
   1. **Text in.** An IPv4 address is four decimal octets of one to three digits each (leading zeros allowed,
      `010.1.2.3` is `10.1.2.3`), each 0–255; a prefix length is one to three decimal digits. An IPv6 address
      is eight groups of one to four hex digits in either case, one run of one or more groups written `::`,
      and its last two groups optionally a dotted quad (`::ffff:1.2.3.4`). An abbreviated `cidr` has one to
      three octets, the rest zero; written without a prefix it takes PostgreSQL's classful length, by its first
      octet `a`: 8 for `a < 128`, 16 for `a < 192`, 24 for `a < 224`, 8 for `a < 240` (4 when the text is
      `224` alone), 32 otherwise, widened to cover the octets written (`10` is `10.0.0.0/8`, `10.1` is
      `10.1.0.0/16`, `192.168` is `192.168.0.0/24`). An `inet` is never abbreviated. A zone (`%eth0`) is
      refused.
   2. **Text out.** The IPv6 form is RFC 5952's: lower-case groups without leading zeros, the longest run of
      two or more zero groups (the first of equal runs) written `::`. As PostgreSQL does, an address whose
      first six groups are zero, or whose first five are zero and sixth `ffff`, ends in a dotted quad
      (`::1.2.3.4`, `::ffff:1.2.3.4`), but `::` and `::1`-like runs of seven never do (`::100`).
   3. **Tree names.** The operators are the functions `strictly_contained_by` (`<<`), `contained_by` (`<<=`),
      `strictly_contains` (`>>`), `contains` (`>>=`), `overlaps` (`&&`), `bitnot` (`~`), `bitand` (`&`) and
      `bitor` (`|`), all strict. The containment five take two `inet`s (a `cidr` coerces) and are `bool`;
      across families they are `false`. `a << b` is `masklen(a) > masklen(b)` with `a`'s address agreeing
      with `b`'s on `b`'s prefix, `<<=` the same with `≥`, `>>` and `>>=` the converse, and `a && b` that
      the addresses agree on the shorter prefix.
   4. **Typing.** `bitnot(inet) → inet` keeps the prefix length; `bitand` and `bitor` of two `inet`s are
      `inet` with the longer of the two prefixes, two families being `R0006`. `add(inet, n)`, `add(n, inet)`
      and `sub(inet, n)`, for an integer `n` that coerces to `int64`, are `inet` with the prefix kept, `R0001`
      when the address passes either end of its family's; `sub(inet, inet) → int64` is the difference of the
      addresses, `R0001` outside `int64` and `R0006` across families. `host(inet) → text` is the address
      without its prefix; `hostmask`, `netmask(inet) → inet` have the full prefix; `broadcast(inet) → inet`
      sets the host bits; `network(inet) → cidr` clears them; `masklen`, `family(inet) → int32`;
      `set_masklen(inet, int32) → inet` and `set_masklen(cidr, int32) → cidr` (which clears the host bits)
      take 0 to the family's length, or −1 for the whole length, anything else being `R0006`;
      `abbrev(inet) → text` is the text form and `abbrev(cidr) → text` writes an IPv4 network as only the
      octets its prefix reaches, at least one (`10.1/16`, `0/0`) and an IPv6 one in its text form;
      `inet_same_family(inet, inet) → bool`; `inet_merge(inet, inet) → cidr` is the least network holding
      both, `R0006` across families.
2. **`macaddr`** (6 octets) and **`macaddr8`** (8 octets, EUI-64): text is lower-case hex pairs separated by `:`;
   input also takes PostgreSQL's other separators. Ordered by octets. `macaddr → macaddr8` is implicit (FF:FE
   inserted); `Cast(macaddr8 → macaddr)` needs octets 4–5 to be FF:FE (else `R0006`). Operators `~`, `&`, `|`,
   `trunc`, `macaddr8_set7bit`.
   1. **Text in.** Every octet is two hex digits in either case. A `macaddr` is PostgreSQL's seven forms: six
      pairs separated by `:` or by `-`, two runs of three pairs separated by `:` or `-`, three runs of two
      separated by `.` or `-`, or twelve digits. A `macaddr8` is eight pairs, or six (widened with FF:FE),
      with one separator — `:`, `-` or `.`, the same throughout — between any two pairs or none.
   2. **Typing.** `bitnot`, `bitand` and `bitor` (the tree names of `~`, `&` and `|`) act octet by octet on
      two values of one MAC type (a `macaddr` beside a `macaddr8` widens); `trunc` zeroes every octet after
      the third; `macaddr8_set7bit(macaddr8)` sets bit `0x02` of the first octet. All are strict.
3. **`bit(n)`** holds exactly `n` bits and **`varbit(n)`** at most `n` (`1 ≤ n ≤ 2³¹ − 1`; `varbit` without a
   length is unbounded). Storing a `bit(n)` value of another length is `R0010` (SQLSTATE 22026, *string data,
   length mismatch*), and a `varbit(n)` value longer than `n` is `R0009`: store assignment never cuts or pads a
   bit string, trailing zeros included, as PostgreSQL. A `Cast` truncates or zero-pads on the right (to
   `varbit(n)` it only truncates). Text is the bits as `0` and `1`, nothing else (no white space, no
   PostgreSQL `x` hex form); from text to `bit(n)` or `varbit(n)` it is cut or padded as a `Cast` is. Ordered
   bitwise, a proper prefix first (`B'1' < B'10'`); equality, hashing and grouping see every bit and no padding.
   Operators and functions (PostgreSQL 17 §9.6), all strict, bits numbered from 0 at the left and positions
   from 1:
   - `bitand`, `bitor`, `bitxor` (SQL `&`, `|`, `#`) of two bit strings of one length, typed as their common
     type; operands of different lengths are `R0010`. `bitnot` (SQL `~`) keeps its operand's type.
   - `shiftleft`, `shiftright` (SQL `<<`, `>>`) of a bit string and an `int32`, keeping its type and length:
     bits shifted out are lost, zeros come in, a negative count shifts the other way, and a count of the
     length or more gives zeros.
   - `concat` (`||`): `bit(n)` with `bit(m)` is `bit(n + m)`, bounded `varbit(n)` with `varbit(m)` is
     `varbit(n + m)` (each `varbit` past 2³¹ − 1), any other pair of bit strings `varbit`.
   - `length`, `bit_length`, `octet_length` (⌈bits/8⌉), `bit_count` (the ones) `→ int64`; `position(s, t)
     → int64` is 1-based, 0 when absent, 1 for an empty `s`; `substring` and `overlay` are §2.8's on bits,
     with its `R0006` cases, and give `varbit`.
   - `get_bit(b, n: int32) → int32` and `set_bit(b, n: int32, v: int32)`, which keeps `b`'s type; an index
     outside the string, and `v` other than 0 or 1, are `R0006`.
   - Casts between every two bit string types, and to and from `int32` and `int64`: an integer to `bit(n)`
     gives its low `n` bits, its sign repeated past its width (`Cast(-1 → bit(40))` is forty ones); to
     `varbit(n)` it gives `bit(min(n, w))`'s, all `w` bits of its width `w` for `varbit`. A bit string to an
     integer reads its bits as an unsigned number wrapped into the type (32 ones are `-1` as `int32`); more
     bits than the type's width is `R0006`.
4. **Encoding.** `inet`/`cidr`: 18 octets (family 4 or 6, prefix length, 16 address octets, an IPv4 address in
   the first 4); `macaddr`/`macaddr8`: their octets; `bit`/`varbit`: a `uint32` bit count, then the bits packed
   most significant first, the last octet zero-padded (§12.6).
5. *Required by:* PostgreSQL 17 §8.9 (`inet`, `cidr`, `macaddr`, `macaddr8`) and §8.10 (`bit`, `bit varying`).
   ISO had `BIT` and `BIT VARYING` in SQL-92 and removed them in SQL:2003, so only PostgreSQL requires them.

### 2.19 Ranges and multiranges

1. **`range<T>`**, `T` an orderable, key-encodable scalar (`Q3014` otherwise): either **empty**, or a lower and an
   upper bound, each inclusive, exclusive or infinite (an infinite bound is exclusive), with lower ≤ upper
   (`R0015` otherwise, SQLSTATE 22000). A range whose bounds are equal and not both inclusive is empty. Over a
   discrete `T` (the integers, `date`) a range is held canonical, `[lower, upper)`. PostgreSQL's `int4range`,
   `int8range`, `numrange`, `tsrange`, `tstzrange` and `daterange` are `range<int32>`, `range<int64>`,
   `range<numeric>`, `range<timestamp>`, `range<timestamptz>` and `range<date>`; a `numeric` NaN bound is
   `R0006`.
2. **`multirange<T>`**: a set of non-empty ranges that neither overlap nor touch, held in order.
3. **Text forms.** PostgreSQL's: `empty`, or `[` or `(`, the lower bound (nothing when infinite), `,`, the upper
   bound, `]` or `)`, bounds quoted as array elements are (§2.13 rule 4); a multirange is `{`, its ranges
   separated by `,`, `}`. **Casts:** `range<T> ↔ text` through this form; text read as a range is made
   canonical, so `CAST('[1,5]' AS int4range)` is `[1,6)`. Text that is no range form, or a bound that is no `T`, is
   `R0006`; a lower bound above the upper is `R0015`, and a discrete bound that leaves `T` when made canonical
   `R0001`. A constant text the translator reads beside a range type that is no such range is `Q8004` (`sql.md`).
4. **Comparison.** `eq` and `same` on the canonical form. Order: empty first, then by lower bound (−∞ first; at
   one value an inclusive bound before an exclusive one), then by upper bound (at one value exclusive before
   inclusive; +∞ last). Multiranges compare range by range, a proper prefix first.
5. **Operators.** Constructors `range(lo, hi, bounds)` and PostgreSQL's named ones (`int4range(1, 5, '[]')`; a
   null bound is infinite), `multirange(r…)`; `contains` (`@>`, of a range or an element), `contained_by` (`<@`),
   `overlaps` (`&&`), `strictly_left` (`<<`), `strictly_right` (`>>`), `not_extends_right` (`&<`),
   `not_extends_left` (`&>`), `adjacent` (`-|-`), `add` (union; non-contiguous ranges are `R0016`), `mul`
   (intersection), `sub` (difference; a result in two pieces is `R0016`), `lower`, `upper`, `isempty`,
   `lower_inc`, `upper_inc`, `lower_inf`, `upper_inf`, `range_merge`, the aggregates `range_agg` (to a
   multirange) and `range_intersect_agg`, and `Unnest` of a multirange (PostgreSQL 17 §9.20).
   **On multiranges** (PostgreSQL 17 §9.20 again): `multirange(r…)` takes its type from its first range and
   PostgreSQL's named constructors (`int4multirange`, `int8multirange`, `nummultirange`, `tsmultirange`,
   `tstzmultirange`, `datemultirange`) theirs, every argument a range of that type (`Q3002` otherwise; `multirange()`
   with none is `Q3002`, `int4multirange()` the empty multirange); the ranges are made canonical (empty ones
   dropped, the rest sorted, overlapping or touching ones merged). One argument gives null for a null range;
   among two or more a null range is `R0006` (Q270). `contains` and `contained_by` take a multirange and an
   element, a range or a multirange, or a range and a multirange: `a` contains `b` when every range of `b` lies
   in one range of `a`, so every value contains an empty one; `overlaps` is true when a range of each overlaps;
   `strictly_left`, `strictly_right`, `not_extends_right`, `not_extends_left` and `adjacent` take any two of
   ranges and multiranges and read a multirange as the least range holding it, its *span* (empty for the empty
   multirange); the operands' subtypes must be one (`Q3002`). `add`, `mul` and `sub` of two multiranges of one
   type are their union, intersection and difference, which are never refused. `lower`, `upper`, `isempty`,
   `lower_inc`, `upper_inc`, `lower_inf` and `upper_inf` of a multirange are those of its span, and
   `range_merge(m)` is its span. `range_agg(x)`, `x` a range or a multirange, → `multirange<T>?`, the union of
   the non-null values; `range_intersect_agg(x)` → `range<T>?` of ranges and `multirange<T>?` of multiranges,
   their intersection; each is null over no non-null value (§6.7, Q271). `Unnest` of a multirange is the list
   of its ranges in order (§6.14). **Casts:** `range<T> → multirange<T>` gives the multirange holding just the
   range (the empty multirange for an empty range); `multirange<T> ↔ text` through the text form of rule 3,
   read text made canonical; no other cast to or from a multirange exists (`Q3012`).
6. **Encoding.** A flags octet (bit 0 empty, bit 1 lower inclusive, bit 2 upper inclusive, bit 3 lower infinite,
   bit 4 upper infinite), then each finite bound (§12.6); a multirange is a count and its ranges. A result column
   is a record node `{flags: uint8, lower: T?, upper: T?}`, a bound null when it is infinite or the range
   empty (`wire-protocol.md` §6.2); a multirange column is a relation node of such records. A multirange
   parameter that is not canonical (a range of it not canonical or empty, or two ranges out of order,
   overlapping or touching) is `Q4006`, as a range parameter is (Q140, Q272).
7. *Required by:* PostgreSQL 17 §8.17 (range and multirange types). ISO has none; its `PERIOD` is a pair of
   columns, not a type.

### 2.20 Enums, domains, distinct and structured types

These are named in the catalog (`ddl.md` §2.8).

1. **Enum.** PostgreSQL's `CREATE TYPE … AS ENUM` is a named union whose payloads are all `{}` (§2.4 rule 1). Its
   text form is the tag; `Cast` from text takes a tag (`R0006` for any other text); it orders by declaration
   (§3.3 rule 6), the orderings and `min`/`max` included (§3.2 rule 4), and may be a key. **Casts**: an enum to
   `text` gives its tag; `text` to an enum takes the tag it equals octet for octet — no case folding, no
   trimming — and is `R0006` for any other text. **Functions**: `enum_first(x: E?) → E` and `enum_last(x: E?) →
   E`, `E` an enum (`Q3002` otherwise), are its first and last tag in declaration order; only the argument's
   type is read, so they are not strict and a null argument names the enum as well as a value does.
   `enum_range(x: E?) → array<E>` is every tag in order; `enum_range(a: E?, b: E?) → array<E>` the tags from `a`
   to `b` inclusive, a null bound standing for the first or the last tag, and empty when `a` is after `b`.
   An enum of no tags is a union of no variants, `Q3016` (§2.4 rule 1), so `enum_first` always has a result.
2. **Domain.** ISO's `CREATE DOMAIN d AS T` names `T` with a default, `NOT NULL` and checks. It is an **alias**: its
   values are `T`'s and it is identical to `T`, but a reference to it (kind 32) is kept in the tree, and every
   value **assigned** to something declared with it — a column, a field, a parameter, a `Cast` target — must
   pass its constraints (`T3004`, `T3002`), checked after the value is stored into `T` (§4.1 rule 15) or cast
   to it (§7.6), so a domain over `varchar(n)` checks the value as cut. A null is checked against the domain's
   checks too, each passing when it is true or null (ISO's rule; [DDL] §2.8 rule 8). `T` may be any type,
   another domain included.
3. **Distinct type.** ISO's `CREATE TYPE d AS T FINAL`, `T` a predefined type: **nominal** (§2.6), referenced by
   kind 33. Its values and every encoding are `T`'s, and a result column of type `d` is sent as `T`. No implicit
   coercion joins `d` and `T` (§4.1), nor `d` and another distinct type over `T`: comparing or unifying them is
   refused as two types without a common type are (`Q3001`; `Q3010` for `SetOp` columns). `Cast` goes both ways between `d` and exactly `T`; a `Cast` between `d` and any other type is
   `Q3012`, and goes through `T` (`cast(cast(x as T) as d)`). Comparisons between two `d` values are `T`'s,
   refused as `T`'s are (`eq` on a `d` over `interval` holds and its orderings are `Q3007`), and so are `min`,
   `max`, `Sort`, grouping and keys; no other function of `T` applies to `d` without a `Cast` (`Q3002`),
   arithmetic included. A distinct type whose source has no values (§2.7) is `Q3002` wherever it is used. A
   `Literal` is never of type `d` (`Q3017`, §7.3): its value is read by its type, which the decoder knows
   without the catalog.
4. **Structured type.** ISO's `CREATE TYPE t AS (a T, …) [UNDER s] [NOT] INSTANTIABLE [NOT] FINAL`: **nominal**,
   referenced by kind 34. A value of `t` is an instance of `t` or of one of its subtypes, its **most specific
   type**. Its structure — how it is stored and sent — is a union with one variant per instantiable type of the
   hierarchy rooted at `t`, in creation order, each payload the record of that type's attributes, inherited ones
   first; so a value of a subtype coerces implicitly to its supertype (§4.1 rule 16), the supertype's attributes
   are the union's shared columns (§2.4 rule 4), and a new subtype appends a variant. Each variant's tag is
   its type's qualified name `schema.name`. A payload orders its attributes by when each came: those created
   with a type at its creation, an attribute appended later (`ddl.md` §2.8 rule 11) at its appending, so
   inherited ones come first and an attribute appended to a supertype comes after the own attributes of every
   subtype that existed then. Operations, each a `Call`; a **type argument** is a `Null` of the structured
   type (any other expression is `Q3002`):
   - the constructor `Call("schema.t", [a, …])` (SQL `NEW t(…)`): one argument per attribute in payload order,
     each coercing to it (`Q3001`), or none for all-null attributes (`Q3001` when one is not nullable); any
     other count is `Q3002`, a `NOT INSTANTIABLE` type's is `Q3002`, and a name that is no structured type is
     `Q2007`. Its type is `t`, not nullable;
   - observers: `Field(x, a)` reads attribute `a`, own or inherited (`Q2011` for a name the type of `x` does
     not have, a subtype's included), nullable when `x` is;
   - the mutator `with_field(x, name, value)` (SQL `SET x.a = v`), `name` a text `Literal` (`Q3002`), the
     attribute's (`Q2011`), `value` coercing to it (`Q3001`): a new value of the same most specific type with
     the attribute replaced, `x` unchanged; null when `x` is;
   - `treat(x, s)`: `s` is the type of `x` or one of its subtypes (`Q3001`); the value as an `s`, `R0006` when
     its most specific type is not `s` or below it;
   - `is_of(x, s₁, …, sₙ, only)`, `n ≥ 1`, each `sᵢ` of the hierarchy of `x`'s type (a supertype or a
     subtype, `Q3001`), `only` a bool `Literal` (`Q3002`): whether the most specific type of `x` is one of
     the `sᵢ` (`only`) or one of them or below it;
   - `specifictype(x) → text`: the qualified name of the most specific type.

   A structured type argument of any other function is `Q3002`. `Cast` goes to the same type or a
   supertype only (`Q3012`); `treat` goes down. Comparison: none (`Q3018`) unless an ordering is defined;
   `CREATE ORDERING FOR t EQUALS ONLY BY STATE`, on the hierarchy's maximal supertype, gives `eq` and `ne` as
   the same most specific type with `eq` attributes (§3.2 rule 3 on the union), and still no ordering
   (`Q3018`), `min` and `max` included. The refusal is by type, at any depth (§3.2 rule 5): a record,
   union or element holding several structured types needs the comparison of each, and the equality
   of `EQUALS ONLY BY STATE` compares attributes by `eq`, so each attribute of each type of the
   hierarchy needs equality too. Grouping (`Aggregate` keys, §6.7 rule 1), an aggregate call's
   `distinct` (rule 6), a `Window` partition (§6.8 rule 1), `Distinct` (§6.11) and every set operation
   but `union all` (§6.12) judge values equal, so each needs the type's equality (`Q3018` without
   it), though they compare by `same`; `Sort` and a window's `order` need nothing, ordering by the
   stored octets (§3.3 rule 9). `same` is always structural. A structured type is no key component
   ([DISK] §4.6, `Q6005`), decided by the type, not its structure: one of no attributes is a union
   of empty payloads, an enum's shape, and is still no enum, so it is no key and has no enum text
   cast, `enum_first` or `enum_last`. Methods, `REF` types and typed tables are deferred (decision Q95).
5. *Required by:* ISO/IEC 9075-2:2023 `<domain definition>` (feature F251), `<user-defined type
   definition>` (features S011 distinct types, S023 and S024 structured types), `<user-defined ordering
   definition>`; PostgreSQL 17 §8.7 (enums), §8.18 (domains).

### 2.21 Collations

1. **Default.** A text comparison that names no collation is binary: unsigned octets of UTF-8, which is code point
   order, ISO's `UCS_BASIC` and PostgreSQL's `C`. A collation is a property of the **comparison**, never of the
   type (§3.1 rule 4).
2. **Required.** ISO/IEC 9075-2:2023 requires a `<collate clause>` on expressions, columns and `ORDER BY` items,
   collation derivation, and named collations (features F690, F692); PostgreSQL clients expect ICU locale
   collations, case-insensitive (nondeterministic) ones among them (PostgreSQL 17 §24.2). TernDB provides:
   - collations `ucs_basic` (binary, the default), `unicode` (the Unicode Collation Algorithm with the DUCET and
     CLDR root order) and BCP 47 locale names with CLDR tailorings and `-u-` keywords (`de-DE`,
     `und-u-ks-level2` for case-insensitive); an unknown name is `Q3021`. TernDB implements the UCA and the
     CLDR tailorings itself, in sysl, at the Unicode and CLDR versions the on-disk format pins; it uses no
     host collation library (decision Q92);
   - an optional trailing `collation: text` argument on `eq`, `ne`, `lt`, `le`, `gt`, `ge`, `same`, `like`,
     `position`, `min`, `max`, an optional `collation` field on `SortKey`, and optional `collations` on
     `Aggregate` (one per key), `Distinct` and `SetOp` (one per column) and on a window call's partition
     (`partition_collations`, one per value) and on a `distinct` aggregate call (`AggCall.collations`,
     one per operand), all of tree 1.1 (§13.2), whose absence means binary; a
     `Join`'s keys are its `on` equalities, which carry their collation argument (rule 9);
   - a column's declared collation in the catalog (`ddl.md` §2.3), which the SQL front end applies by ISO's
     derivation rules (`sql.md` §4.2); the tree itself never applies a collation it is not given;
   - a **nondeterministic** collation makes different strings `same`, so its `same`, hash and keys use the UCA
     sort key (DISK §4.6 rule 4), and a unique index under it is unique by the collation's equality;
   - `char(n)`'s PAD SPACE (§2.8 rule 4) under every collation; every other comparison is NO PAD.
   `lower`/`upper` stay locale-free.
3. **Names and arguments.** `ucs_basic` and `unicode` are matched without regard to case; `unicode` is the
   collation of the locale `und`, the CLDR root order. Any other name is a BCP 47 tag, resolved as CLDR's
   lookup resolves it, so a well-formed tag of a language CLDR has no tailoring for names the root order, as
   ICU's does. A name that is not a well-formed tag (`C`, `de--DE`), or whose `-u-` collation keyword has a
   value the key does not take (`de-u-ks-level9`), is `Q3021`, wherever it appears: a call, a `SortKey`, a
   column or an index key (`ddl.md` §2.3 rule 4). A call's collation argument MUST be a non-null `text`
   `Literal` (`Q3002`), and the call's operands (a comparison's common type, `min`'s and `max`'s argument)
   MUST hold a character string (`Q3002`); so MUST a `SortKey`'s expression that names a collation. A
   function the list above does not name takes no collation argument: an extra argument is an arity error.
4. **Order of operations.** A comparison under a collation first pads a `char(n)` operand with U+0020 to its
   declared length `n` in code points, the value ISO stores, or to the other operand's length where that is
   longer (§2.8 rule 4), then compares the two by the collation's UCA
   order, and, where the UCA weighs them alike, by code point (PAD SPACE again where it applies). So every
   collation a name of rule 3 names is **deterministic**, as PostgreSQL's ICU collations are unless created
   otherwise: it changes the order of strings and never which strings are equal, `eq`,
   `ne`, `same` and the hash are those of binary order, and `cmp(a, b) = 0` still holds exactly where
   `same(a, b)` does (§3.3). `und-u-ks-level1` orders `A` before `a` before `B`, and `eq('a', 'A')` under it
   is `false`. A `like` or `position` under a collation matches as without one.
5. **Compilation.** A server compiles a locale's collation once and keeps it for later statements: no row and
   no comparison compiles one.
6. **Keys.** A primary key orders by its columns' declared collations, and an index by each key's own, else
   its column's (`ddl.md` §2.3 rule 4); the key holds the sort key, then the string (DISK §4.6 rule 4). A
   unique key under a deterministic collation is unique by `same`, as under none. A scan is narrowed through
   a collated key by an `eq` under any collation, binary order included, since every collation of rule 3
   has the same equality, and by `lt`, `le`, `gt` or `ge` only under that key's own collation (names of one
   locale in any case, `unicode` and `und` alike); any other ordering reads the key's rows unnarrowed, and
   the filter decides. A `char(n)` column is no exception: its key holds the value padded to `n`, as rule 4
   pads it. Under a nondeterministic collation (rule 7) an equality narrows only under that collation; a
   primary-key character-string component under one is narrowed by the value's sort key alone, which every
   equal key begins with (DISK §4.6 rule 4), and no later component narrows further; an array component
   under one reads its rows unnarrowed.
7. **Nondeterministic collations.** A collation created with `deterministic = false` (`ddl.md` §2.14) leaves
   strings the UCA weighs alike unordered and equal: under it `eq`, `ne` and `same` compare the sort keys
   alone, with no code-point tie-break; the hash is of the sort key (§3.4), so equal strings hash alike; an
   ordering's ties stay unbroken and a sort keeps them in input order; and a primary key or unique index whose
   key orders by it is unique by its equality (`T3001`), so `'a'` and `'A'` under `und-u-ks-level2` are duplicates. Its keys
   hold the sort key, then the string, as any collated key does (DISK §4.6 rule 4); a secondary index compares
   its entries through their values under the collation, so the string is payload to order and uniqueness.
   `like` and `position` under one are `Q3002`, as PostgreSQL 17 refuses LIKE and substring searches under
   one. Before a tree runs, each created collation it names is resolved to its locale, behind `~` for a
   nondeterministic one (`~und-u-ks-level2`); that spelling is the resolved name, and a tree may use it.
9. **Grouping and matching.** Every operator that groups or matches equal values does so by the equality
   of the collation it is given, so under a nondeterministic one the strings the collation makes equal
   (case or accent variants, composed and decomposed forms) are one value to it:
   - **Fields.** `Aggregate.collations` holds no entry or one per key, `Distinct.collations` and
     `SetOp.collations` none or one per column of the rows (§8.4; a `Distinct` with any reads one
     binder), a window call's `partition_collations` none or one per partition value, an aggregate
     call's `collations` none or, with `distinct`, one per operand (its arguments but a trailing
     collation argument of `min` or `max`); an entry is a collation name or null for binary. The wrong
     count, a `Distinct` with collations over more than one binder, or an aggregate call with
     collations and without `distinct`, is `Q5009`; a name that names no collation is `Q3021`; a name on a column that holds no
     character string is `Q3002`. Under a deterministic collation each groups as binary (rule 4).
   - **Grouping.** An `Aggregate`'s keys, a `Distinct`'s rows and a window's partitions group by each
     column's collation: nulls form one group of their own, and the empty string another. A group's
     value is its **first row in input order**; where the input's order is unspecified (a bag), it is
     one of the group's values, which only an order the input has fixes. A DISTINCT aggregate
     (`count(distinct x)`) judges each operand by its entry of the call's `collations`, as binary
     without one; of the values one collation makes equal, the call reads the first in its reading
     order (§6.7 rule 6), so `string_agg(distinct v, ',')` and `array_agg(distinct v)` hold that
     variant, and an `order` decides which. The call's collations are its own: the `Aggregate`'s key
     collations do not reach its operands.
   - **Set operations.** `union`, `intersect` and `except`, with and without `all`, judge rows equal by
     each column's collation; a row kept is the **leftmost input's**: of `union`, the first of the run
     from the leftmost input holding it; of `intersect` and `except`, the first input's (`intersect
     all` and `except all` keep the first input's first rows of the run, as many as §6.12 rule 2
     counts). `union all` keeps every row.
   - **Joins.** An equi-join key `eq(a, b, c)` or `same(a, b, c)` under a nondeterministic collation
     `c` hashes and matches by the operands' sort keys, so a hash join pairs every variant; a key of a
     type other than a character string under one is tested on each pair. A nested-loop join tests
     `on` as written, with the same result. TernDB has no merge join (`docs/design/executor.md` §4).
   - **Mixed collations.** The tree names one collation per comparison, key and column, so it holds no
     mixture; deciding one from columns of different collations, and refusing two different implicit
     ones (`Q8014`, as PostgreSQL 17 refuses with 42P21/42P22), is the SQL front end's, which derives
     each expression's collation and writes the one it decided at every site (`sql.md` §4.2).
10. *Required by:* ISO/IEC 9075-2:2023 `<collate clause>`, `<collation definition>`; PostgreSQL 17
   §24.2.

## 3. Value semantics: equality, ordering, hashing

TernDB has two notions of equality. Both are defined over every type.

### 3.1 Identity equality `same`

`same(a, b)` is total: it always returns `true` or `false`, never null. It is the equality used by
grouping, `DISTINCT`, set operations, `Nest`, join keys produced by the decorrelator, unique
constraints and hash indexes.

1. `same(null, null)` is `true`; `same(null, x)` for non-null `x` is `false`.
2. Integers and decimals compare by numeric value after coercion to a common type (§4.2).
3. Floats: `same(NaN, NaN)` is `true` for every NaN payload; `same(-0.0, +0.0)` is `true`; otherwise
   IEEE equality.
4. `bytes` and `json` (in canonical form, §3.5) compare as octet sequences, and so does `text` where no
   collation is named: binary UTF-8 order. A collation is a property of the **comparison**, never of the
   type (§2.21). The optional `collation` argument of `same` and the other comparison calls, and the
   `collation` field of `SortKey`, both of tree 1.1, name it. Under a deterministic collation `same` is
   that of binary order; under a nondeterministic one (§2.21 rule 7), strings the collation makes equal
   are `same`. An index on a collated key stores UCA sort keys (§2.21 rule 6, `on-disk-format.md` §4.6).
5. `interval` compares **componentwise**: `same('1 month', '30 days')` is `false`.
   *Rationale: Postgres's normalisation makes equal intervals produce different dates.*
6. Records: fieldwise `same`, all fields.
7. Unions: same discriminant and `same` payloads.
8. `list<E>`: same length and `same` element by element.
9. `bag<E>`: equal as multisets under `same` — there is a bijection pairing each element of one with a
   `same` element of the other.
10. The types of §2.8–§2.21: as each section's comparison rule says. In short: `char(n)` pads (§2.8 rule 4);
    `numeric`, large `decimal`s and `decfloat` compare by value, whatever the display scale or cohort; `timetz`
    by UTC time and offset; `interval_ym` and `interval_dt` by their one number; arrays and multiranges
    elementwise as `list`; ranges by canonical form; `jsonb` structurally with numbers by value; `xml`, the
    string types other than `char`, the binary types, `inet`, `cidr`, the MAC and bit types and `money` by
    their encodings' octets or numbers; a distinct type as its source; a structured type by most specific type,
    then attributes.

### 3.2 SQL equality `eq` and comparisons

`eq`, `ne`, `lt`, `le`, `gt`, `ge` follow three-valued logic: if either operand is null the result is
null.

1. On scalars `eq` agrees with `same` for non-null operands (so `eq(NaN, NaN)` is `true`).
   *Rationale: one equality on non-null values keeps indexes and predicates consistent.*
2. On records, `eq` is SQL row comparison: `false` if any field pair is `eq`-false; else null if any
   pair is null; else `true`. `lt` etc. compare lexicographically by field: the field pairs are taken
   in order, the first pair that is not equal decides, and a pair that is null before any pair has
   decided makes the comparison null (`(1, null) < (2, 0)` is `true`, `(1, null) < (1, 3)` is null);
   when every pair is equal the operands are equal. A nested record field follows the same rules.
3. On unions, `eq` is `false` if the discriminants differ, otherwise `eq` of the payloads.
4. `eq`/`ne` on a relation type, and `lt`/`le`/`gt`/`ge` on a relation type, a union type,
   `interval` or `json`, MUST be refused with `Q3006` (relations) or `Q3007` (unions, intervals, `json`).
   The refusal is by type, whatever the operands' values: it applies equally to a record or union
   that holds such a type in a field or payload at any depth, and a relation is `Q3006` for every
   operator.
   *Rationale: three-valued multiset equality has no useful definition; use `same`. Intervals and
   unions have no natural order; `Sort` still orders them through `cmp`.*
   The `interval` of this rule is the (months, days, µs) triple; `interval_ym` and `interval_dt` are
   orderable (§2.12). Arrays, ranges, multiranges, `jsonb`, enums and records of orderable fields are
   orderable; a multiset is a relation type (`Q3006`, use `multiset_eq`, §2.14).
5. `eq`, `ne` and the orderings on `xml`, or on a structured type without an ordering (§2.20), are
   `Q3018`, by type as in rule 4. A distinct type compares only with its own type.
6. Arrays: `eq` is elementwise (§2.13 rule 5), three-valued as for records.

### 3.3 Total order `cmp`

`cmp(a, b)` returns −1, 0 or +1 and is a total order consistent with `same` (`cmp(a,b) = 0` iff
`same(a,b)`). It is used by `Sort`, ordered indexes and the bag comparison below.

1. Null sorts below every non-null value. (`Sort` keys override this at the top level, §6.9.)
2. `false < true`. Integers and decimals by numeric value.
3. Floats: −∞ < negative < −0 = +0 < positive < +∞ < NaN.
4. `text`, `bytes` and `json` (canonical form): unsigned octet-lexicographic (for valid UTF-8 this is
   code point order); a proper prefix sorts first.
5. `date`, `time`, `timestamp`, `timestamptz`: chronologically, `-infinity` first and `infinity` last
   (§2.11 rule 9). `uuid`: as a 128-bit big-endian unsigned
   number. `interval`: lexicographically on (`months`, `days`, `micros`).
6. Records: lexicographic by field. Unions: by discriminant, then payload.
7. `list<E>`: lexicographic by element; a proper prefix sorts first.
8. `bag<E>`: compare the two bags' elements each sorted ascending by `cmp`, as lists.
9. The types of §2.8–§2.21 in the order each section gives; that order is the one their key encoding
   (`on-disk-format.md` §4.6) yields with `memcmp`. `xml` and a structured type without an ordering
   order by their stored octets, for `Sort` only.

### 3.4 Hashing

1. Any hash a server uses for grouping, joining or indexing MUST satisfy `same(a,b) ⇒ hash(a) =
   hash(b)`. In particular every NaN hashes alike, −0.0 and +0.0 hash alike, numerically equal
   decimals of different scales hash alike, and a bag's hash is independent of element order. So do a
   `char(n)` value and its trailing-space variants, `numeric` values of different display scales,
   members of one `decfloat` cohort, `jsonb` numbers equal in value, and strings equal under a
   nondeterministic collation (whose hash is of the sort key, §2.21).
2. The hash function itself is not part of this specification. Where a hash is persisted, it is fixed
   by `on-disk-format.md`.

### 3.5 Values: canonical text forms

The text form of each scalar is what `Cast` to `text` prints and what `Cast` from `text` parses (§7.6).
Printing MUST produce exactly the form below; parsing MUST accept it and the stated variants, and
MUST raise `R0006` (or yield null under `try`) on anything else, including surrounding whitespace.

| Type | Printed form | Also parsed |
|---|---|---|
| `bool` | `true`, `false` | — |
| integers | `-`? then decimal digits, no leading zeros (`0`, `-42`); unsigned types have no sign | a leading `+` |
| `decimal(p, s)` | `-`? digits, then `.` and exactly `s` digits when `s > 0` (`12.50` for `decimal(4, 2)`) | fewer or more fraction digits, rounded half away from zero to `s` |
| floats | the shortest decimal that reads back to the same value, `e` exponent when it is outside 10⁻⁶ … 10²¹; `-0`, `inf`, `-inf`, `nan` | any decimal or exponent form; `Infinity`, `-Infinity`, `NaN` |
| `text` | the value itself | — |
| `bytes` | `\x` then two lowercase hex digits per octet | uppercase hex digits |
| `date` | ISO 8601 `YYYY-MM-DD`, astronomical year numbering; a year outside 0000–9999 has a sign and at least five digits (`-04713-11-24`) | — |
| `time` | `HH:MM:SS`, then `.` and 1–6 digits when the fraction is non-zero, trailing zeros removed | 0–6 fraction digits |
| `timestamp` | the `date` form, `T`, the `time` form; no zone | a space in place of `T` |
| `timestamptz` | the `timestamp` form of the instant in UTC, then `Z` | an offset `±HH:MM` in place of `Z`, converted to UTC; no zone at all is refused |
| `interval` | `P`, then `<n>M`, `<n>D` and `T<s>S` for each non-zero component, `n` a signed integer and `s` signed seconds with the `time` fraction rule; `PT0S` for zero (`P14M-3DT90.5S`) | — |
| `uuid` | RFC 9562 `8-4-4-4-12` lowercase hex | uppercase hex |
| `json` | its canonical form: the RFC 8785 serialisation of the parsed text | any RFC 8259 JSON text, canonicalised on parse |
| `varchar(n)`, `char(n)` | the value (`char(n)` padded to `n`) | a longer text by the rules of §2.8 |
| `varbinary(n)`, `binary(n)` | as `bytes` | as `bytes` |
| `numeric`, `decimal(p > 38)` | as `decimal`, with the display scale's fraction digits; `NaN`, `Infinity`, `-Infinity` | an exponent (`1.5e3`), which sets the display scale; `inf`, `-inf`, `nan` in any case |
| `decfloat` | IEEE 754 to-scientific-string, keeping the exponent (`1.50`, `1.5E+10`); `-0`, `Infinity`, `-Infinity`, `NaN` | any decimal or exponent form; `inf`, `nan`, `sNaN` (read as `NaN`) in any case |
| `money` | `-`? digits, `.`, two digits | one fraction digit or none |
| `time(p)`, `timestamp(p)`, `timestamptz(p)` | as the type without a precision | more fraction digits, rounded (§2.11) |
| `timetz` | the `time` form, then `±HH:MM`, and `:SS` when the offset has seconds | `Z` |
| `interval_ym`, `interval_dt` | §2.12 rule 4 | — |
| arrays | §2.13 rule 4 | white space around elements and braces; `NULL` in any case; any element double-quoted, with `\` before any character in it standing for that character |
| records | §2.15 rule 3 | white space outside quotes; `\` in a quoted field before any character |
| enums | the tag | — |
| `jsonb` | §2.16 rule 2 | any RFC 8259 JSON text |
| `xml` | the value | any well-formed content (§2.17) |
| `inet`, `cidr`, `macaddr`, `macaddr8`, `bit`, `varbit` | §2.18 | §2.18 |
| ranges, multiranges | §2.19 rule 3 | white space around bounds |

A `json` value is always held in canonical form, so `same` on `json` is octet equality of canonical
forms. A `json` literal or parameter value that is not canonical is `Q1007`. Unions other than enums,
`bag` and `list` relations, structured types and multisets have no text form.

The table is made exact by these rules:

1. **Integers.** A signed type also parses `-0` as zero; an unsigned type refuses `-` in any form. A
   text outside the type's range is `R0006`.
2. **Decimals.** The whole part has no redundant leading zero (`0.5`, never `00.5` or `.5`); a `.`
   is followed by at least one digit, and no `.` at all is a text with no fraction digits (`12` is
   `12.00` in `decimal(4, 2)`). A leading `+` is accepted, as for integers. A value that needs more
   than `p` digits after rounding is `R0006`.
3. **Floats.** Plain notation is used from 10⁻⁶ up to but not including 10²¹, as ECMAScript's
   `Number.prototype.toString` does; outside it the form is the first digit, `.` and the rest when
   there are more, then `e` and the exponent, with `-` for a negative exponent and no sign otherwise
   (`1e21`, `1.5e-7`). Parsing accepts `[+-]? digits ("." digits)? ([eE] [+-]? digits)?`, leading
   zeros allowed, and exactly the six names `inf`, `-inf`, `nan`, `Infinity`, `-Infinity`, `NaN`. A
   finite text whose value rounds past the type's largest finite value is `R0006`, not an infinity.
4. **Dates.** The parsable range is `-04713-01-01` through `+294276-12-31`. A `timestamp` or
   `timestamptz` must also fit the `int64` of microseconds it is held in, short of the two integers
   reserved for the infinities, so the latest finite `timestamptz` is `+294247-01-10T04:00:54.775806Z`.
   `date`, `timestamp` and `timestamptz` also print and parse `infinity` and `-infinity` (§2.11 rule 9;
   `+infinity` and any case parsed). A date or interval text is accepted only where it is exactly the
   printed form of the value it reads as: no redundant sign or zero in the year, no zero component,
   no day past its month's end.
5. **Offsets.** A `timestamptz` offset is `+` or `-`, then hours `00`–`23`, `:` and minutes `00`–`59`.
6. **`json`.** The canonical form is RFC 8785's, so a positive number exponent is written `e+`
   (`1e+21`) and `-0` is `0`. A text RFC 8785 cannot canonicalise is refused: a name twice in one
   object, a number outside binary64's finite range, an unpaired surrogate escape, and arrays and
   objects nested more than 256 deep.

## 4. Inference and coercion

The tree is explicitly typed at its leaves: every column has a catalog type, every parameter a
declared type, every `Null` a type. Types of all other expressions are inferred bottom-up. There is no
inference of a parameter's type from its context: the front end that builds the tree decides it.

### 4.1 Implicit coercions

Only these coercions are applied implicitly, and only where an expected type is known (a function
argument, a `SetOp` column, an insert or update target, an `If` arm, a `Values` column):

1. **Integer widening**: `int8 → int16 → int32 → int64 → int128`; `uint8 → uint16 → uint32 →
   uint64`; and `uintN → int(2N)` (`uint8 → int16`, …, `uint64 → int128`), each lossless. A signed
   type never coerces to an unsigned one.
2. **Integer to decimal**: `intN → decimal(p, 0)` with `p` = 3, 5, 10, 19, 38 for `int8`, `int16`,
   `int32`, `int64`, `int128`, and `p` = 3, 5, 10, 20 for `uint8`, `uint16`, `uint32`, `uint64`; and
   onward by decimal widening.
3. **Decimal widening**: `decimal(p, s) → decimal(p', s')` when `s' ≥ s` and `p' − s' ≥ p − s`.
4. **Float widening**: `float32 → float64`.
5. **Null widening**: `T → T?`, at any depth (a record field, a relation's element).
6. **Order forgetting**: `list<E> → bag<E>`.
7. **Structural**: a record, union or relation coerces to another of the same shape (names, tags,
   order) when each component coerces; so does an array (rule 13), a range or a multirange.
8. **String widening**: `varchar(n) → varchar(m) → text` for `m ≥ n`; `char(n) → varchar(m)` for
   `m ≥ n`, and `char(n) → text`, keeping the padding (§2.8 rule 3); `char(n) → char(m)` for `m ≥ n`,
   padded to `m`. Each is one step for overload resolution (§4.3).
9. **Binary and bit widening**: `varbinary(n) → varbinary(m) → bytes` and `binary(n) → varbinary(m)`
   for `m ≥ n`, `binary(n) → bytes`; `varbit(n) → varbit(m) → varbit` and `bit(n) → varbit(m)` for
   `m ≥ n`.
10. **Exact widening**: every integer type and every `decimal(p, s)` `→ numeric`, one step.
11. **Decimal float widening**: `decfloat(16) → decfloat(34)`; `int8` … `int32`, `uint8` … `uint32`
    and `decimal(p ≤ 16, s) → decfloat(16)`; `int64`, `uint64` and `decimal(p ≤ 34, s) →
    decfloat(34)`.
12. **Precision widening**: `time(p) → time(p')`, and likewise `timestamp`, `timestamptz` and
    `timetz`, for `p' ≥ p`; `interval_ym` and `interval_dt` to a qualifier and precisions of the same
    family that hold every value; `interval_ym → interval` and `interval_dt → interval` (§2.12 rule 3).
13. **Array widening**: `array<T, m> → array<T, m'> → array<T>` for `m' ≥ m`.
14. **Network widening**: `cidr → inet`; `macaddr → macaddr8`.
15. **Assignment**: only where the expected type is that of an `Insert`, `Update` or `Upsert` target
    column, a field of one, or a type declared with a domain (§2.20): any character string type to
    `varchar(n)` or `char(n)` (§2.8 rule 2, `R0009`); any binary string type to `varbinary(n)` or
    `binary(n)` (§2.9 rule 2); `bit` and `varbit` to `bit(n)` (`R0010`) or `varbit(n)` (`R0009`); an
    array to `array<T, m>` (`R0012`); and a datetime type to the same type of smaller precision,
    rounded (§2.11 rule 2). A field is one at any depth: of a record, of a union's payload or of
    a relation's element, the other components coercing by rules 1–14. These checks run on the
    value at the write, the default and generated values included; they are the store assignment
    of ISO/IEC 9075-2 §9.2.
16. **Subtype to supertype**: a structured type to each of its supertypes (§2.20 rule 4).

Everything else MUST be refused with `Q3001`, in particular: integer or decimal to float and back,
any type to or from `text` or `json`, `bool` to or from integer, `timestamp` to or from `timestamptz`,
`date` to `timestamp`, a distinct type to or from its source, `T?` to `T`, and `bag<E>` to `list<E>`. These are written as an explicit `Cast` (§7.6),
an `assert_not_null` call, or a `Sort`.
*Rationale: every implicit conversion Postgres performs has a known silent-wrong-answer case; the
ones kept are lossless.*

### 4.2 Common type

Where two or more types must unify (`SetOp` columns, `If` arms, `coalesce`, `Values` rows, binary
arithmetic and comparison operands), the **common type** is the least type every input coerces to by
§4.1. If none exists, the node is refused with `Q3001` (or `Q3010` for `SetOp`).

The least type is unique for the types of §2.7, which makes it, for example: `varchar(n)` and
`varchar(m)` → `varchar(max(n, m))`; `char(n)` and `char(m)` → `char(max(n, m))`; `char(n)` and
`varchar(m)` → `varchar(max(n, m))`; any character string type and `text` → `text`; `bit(n)` and `bit(m)`
(`n ≠ m`), `bit(n)` and `varbit(m)`, or `varbit(n)` and `varbit(m)` → `varbit(max(n, m))`, `varbit` when either
is unbounded; `decimal` and
`numeric` → `numeric`; `time(p)` and `time(q)` → `time(max(p, q))`; `interval_dt` qualifiers → the
one spanning both, with the larger precisions. Assignment (§4.1 rule 15) does not take part: the
common type of `text` and `varchar(3)` is `text`. A comparison of which an operand, or a field of one at
any depth, is `char(n)` keeps PAD SPACE after coercion, for that value or field (§2.8 rule 4).

### 4.3 Function and operator resolution

Operators are functions with stable names (§7.12). A call `f(a₁…aₙ)` resolves as follows:

1. If one overload of `f` accepts the argument types exactly, it is chosen.
2. Otherwise, the overloads reachable by implicit coercions are collected; if exactly one needs the
   fewest coercion steps, it is chosen. If several tie, `Q3003`. If none, `Q3002`. A call's steps are
   the sum over its arguments; each arrow of a chain in §4.1 is one step (`int8 → int32` is two,
   `uint8 → int16` one, `int32 → decimal(12, 2)` two: to `decimal(10, 0)`, then widening), `T → T?`
   is one, `list → bag` is one, and a record, union or relation takes the sum of its components'.
3. A function is **strict** unless the catalog says otherwise: its result is `R?` if any argument is
   nullable, and null when any argument is null. A strict overload's parameters are non-null types,
   and an argument is matched against one by its non-null base type.

### 4.4 Arithmetic result types

1. Integer `add`, `sub`, `mul`, `div`, `mod`, `neg`: operands widen to their common type (§4.2; a
   signed and an unsigned operand meet at the signed type that holds both); the result has that type.
   `neg` of an unsigned value is refused (`Q3002`). Overflow is the runtime error `R0001`; integers never wrap. `div` truncates toward zero;
   `mod`'s sign follows the dividend; division by zero is `R0002`.
2. Decimal `add`/`sub`: `s = max(s₁, s₂)`, `p = min(P, max(p₁ − s₁, p₂ − s₂) + s + 1)`. `mul`:
   `s = s₁ + s₂`, `p = min(P, p₁ + p₂)`; if `s > P` the call is refused with `Q3011`. `div`:
   `s = max(6, s₁, s₂)`, `p = P`, rounded half away from zero. `mod`, whose result is smaller than
   its divisor: `s = max(s₁, s₂)`, `p = min(P, p₂ − s₂ + s)`. `P` is 38 when both operands have
   `p ≤ 38`, so the fixed-width decimals stay fixed-width, and 1000 otherwise. An integer operand of a
   decimal one is its `decimal(p, 0)` of §4.1 rule 2. A result outside the result type's range is
   `R0001`.
3. Float arithmetic is IEEE 754 in the operands' common type; it never raises errors.
4. Mixing float with integer, decimal, `numeric`, `decfloat` or `money` operands is refused
   (`Q3002`).
5. `numeric`: an operand of an integer or decimal type beside a `numeric` one widens to `numeric`
   (§4.1 rule 10), and the result is `numeric`, with the display scales of §2.10 rule 8.
6. `decfloat`: operands meet at `decfloat(16)` or `decfloat(34)` (§4.1 rule 11); a `numeric` or a
   `decimal(p > 34)` beside a `decfloat` is `Q3002`. IEEE 754 arithmetic, rounding half to even.
7. `money`: §2.10 rule 9; overflow `R0001`, division by zero `R0002`.
8. Intervals: `add`, `sub`, `neg`, `abs` within `interval_ym` or within `interval_dt` (the result
   qualifier spans both operands', the precisions are the larger); `mul` and `div` of an interval by an
   exact number or a float (§2.12 rule 5). `interval` keeps its existing calendar rules (§7.12).
9. Datetimes: `add`/`sub` of `date` and an `int32` of days → `date` (any integer type that coerces to
   `int32` counts days; `add` takes the operands either way round, `sub` only with the date first; a
   wider integer is `Q3002`; an infinite date is itself and a finite result reaching a reserved integer
   is `R0001`, §2.11 rule 9); `date` and `interval_ym` →
   `date` (day clamped, §7.12 rule 4); `date` and `interval_dt` or `interval` → `timestamp`;
   `timestamp(p)` or `timestamptz(p)` and any interval → the same type, with precision `max(p,
   interval p)`; `time(p)` or `timetz(p)` and `interval_dt` → the same type, with precision `max(p,
   interval p)`, wrapping modulo 24 hours (a `time` and an `interval_ym` is `Q3002`); and the differences of
   §2.11 rule 7. An interval's `p` is its fraction precision when its last field is `second` and 0
   otherwise; `add` takes the datetime and the interval either way round, `sub` only with the datetime
   first. An infinite `date`, `timestamp` or `timestamptz` plus or minus any interval is itself. `timestamptz` and `interval_dt` add exact µs; `timestamptz`
   and `interval_ym` add calendar months in UTC.

## 5. Statements

A tree on the wire or across the C ABI is an **envelope**:

```
Envelope  = { version: (major, minor), params: [ParamDecl], statement: Statement, spans: Spans? }
ParamDecl = { name: text?, type: Type }
Statement = Query | Insert | Update | Delete | Explain | DDL statement (ddl.md §3)
```

1. `Query { rel: Rel }` returns `rel`'s value. Its result type is `rel`'s relation type.
2. `Insert`, `Update`, `Delete` are defined in §9. With a `returning` list they return a `bag` of
   records. Without one they return **no value**: the statement has no result type. Every statement
   also reports its **row count** as an outcome of execution, not as a value: for a `Query` or a DML
   statement with `returning`, the number of top-level rows of the result; for a DML statement without
   `returning`, the number of rows it inserted, updated or deleted (skipped upsert rows are not
   counted, §9.3); for a DDL statement, 0. The count is unsigned. The wire carries it in `Complete`
   (`wire-protocol.md` §4.3) and the C ABI in `terndb_result_counts`, one count per parameter tuple.
   *Rationale: every value a statement returns is then a relation, decoded by the one result decoder;
   a count is a fact about an execution, like its commit sequence number, and a batch has one per
   tuple, which a single `int64` value could not express.*
3. The **result type** of a statement is determined by validation alone, and so is whether it has
   one. A server MUST be able to return it without executing the statement (the wire spec's describe
   step).
4. `spans`, when present, maps nodes (by pre-order index) to byte ranges in a front end's source text.
   It is metadata: it changes neither meaning nor shape, and it lets errors point at source.
5. The output columns of the root `Rel`, of every `Relation`/`Scalar` subquery and of every `SetOp`
   input and `Insert` source MUST have unique names (`Q2005`).
6. `Explain { statement: Statement, analyze: bool, verbose: bool }` describes how `statement` runs.
   `statement` MUST be a `Query`, `Insert`, `Update` or `Delete`; an `Explain` or a DDL statement there
   is `Q5002`, with the path `/statement/statement`. `statement` is validated as the statement of an
   envelope with the same `params` would be, its nodes keeping their paths under
   `/statement/statement`; a parameter it reads is a parameter the envelope uses. The result type of
   every `Explain` is `bag` of the one record
   `{tree: text, digest: bytes, plan: list<{id: int32, parent: int32?, depth: int32, op: text,
   detail: text, est_rows: float64?, est_cost: float64?, confidence: text?, actual: {rows: int64,
   batches: int64, loops: int64, time_us: int64?, q_error: float64?, counters: list<{name: text, est:
   float64?, actual: int64}>}?}>, notes: list<text>}`: `tree` is `statement` in the §15 text form,
   `digest` its shape digest (§10.2), `plan` its operators in pre-order. A server MAY leave the
   estimates and `actual` null where it has none.
7. `actual` is what an `Explain` with `analyze` measured of the operator over the whole execution:
   `rows` and `batches` it handed up (for the root of a DML statement, the rows it wrote and the batches
   of its `returning` result), and `loops`, the times it was opened — once per plan of it, so the
   operators of a correlated input planned per outer row are opened once per such row, and an operator
   never pulled has 0. `q_error` is null where `est_rows` is. `counters` lists each engine counter the
   operator's cost predicted or that grew while the operator itself ran, the latter attributed
   *exclusively*: the growth while the operator ran less the growth while the operators it pulled ran,
   so the figures of every operator sum to the statement's. `est` is null where nothing predicted the
   counter. The counters are `pairs`, `built`, `probed` and `compared` (the joins'), `slots_read`,
   `entries_read`, `rows_fetched`, `copied`, `images`, `stored_rows` (the `StoredRow`s a read built),
   `values`, `columns` and `skipped` (the store's reads'). An operator that only reshapes its input's
   batches one for one (`Flatten`) has its input's `rows`, `batches` and `loops` and no counters; an
   operator of a view's stored query has a null `actual`, its work counted to the `ViewScan`; and a
   subquery expression's operators, which the plan does not list, count to the operator evaluating it.

## 6. Relational nodes

Every `Rel` has an **output type**: `bag<E>` or `list<E>`, where `E` is a record of its output
columns (or a union, §6.15). The column of the output, their names and their types are fixed by the
rules below. A node that exposes one binder has that binder's element type as `E` (a record, a union,
or the scalar of a scalar relation); a node that exposes several has the record of all their columns
in the order of §8.4. "Exposes" refers to the binders a node makes visible to the expressions of its parent
(§8.2).

| Node | Fields | Output kind | Exposes |
|---|---|---|---|
| `Scan` | `table: QualName, as: binder` | bag | `as` |
| `Values` | `as, columns: [(name, Type)], rows: [[Expr]]` | list | `as` |
| `ParamScan` | `as, param: index` | the parameter's kind | `as` |
| `Filter` | `input, predicate: Expr` | input's | input's |
| `Project` | `input, as, items: [(name, Expr)]` | input's | `as` |
| `Join` | `kind, left, right, on: Expr?, mark: name?, as: binder?` | bag | see §6.5 |
| `Apply` | `kind, left, right, on: Expr?, mark: name?, as: binder?` | bag | see §6.6 |
| `Aggregate` | `input, as, keys: [(name, Expr)], aggs: [(name, AggCall)]` | bag | `as` |
| `Window` | `input, as, items: [(name, WinCall)]` | input's | input's + `as` |
| `Sort` | `input, keys: [SortKey]` | list | input's |
| `Limit` | `input, count: Expr?, offset: Expr?, ties: bool, arbitrary: bool` | input's | input's |
| `Distinct` | `input` | bag | input's |
| `SetOp` | `op, all: bool, as, inputs: [Rel]` | bag | `as` |
| `With` | `recursive: bool, ctes: [CteDef], body: Rel` | body's | body's |
| `CteRef` | `name, as` | the CTE's | `as` |
| `Nest` | `input, as, keys: [(name, Expr)], name, items: [(name, Expr)], order: [SortKey]` | bag | `as` |
| `Unnest` | `input, as, value: Expr, outer: bool, ordinality: name?` | bag | input's + `as` |
| `Tag` | `input, as, type: Type, tag` | input's | `as` |

### 6.1 Scan

Reads every row of a table or view visible in the statement's snapshot. Output columns are the
table's columns in catalog order, with catalog types. An unknown table is `Q2001`. A `Scan` of a view
reads the view's stored query in its place (`ddl.md` §2.9).

### 6.2 Values

1. Each row MUST have one expression per declared column (`Q5009`), each coercing to its column's type
   (`Q3001`). Zero rows is allowed.
2. The output is a `list` in row order. Row expressions MAY reference parameters and outer binders
   (§8.3) but no binder of a sibling.

### 6.3 ParamScan

Reads a relation-valued parameter as a source. The parameter MUST have a relation type (`Q3001`), and
not a nullable one (`Q3005`); its element type's fields are the output columns. This is the bulk-load path: one execution, any number of
rows (§10.4).

### 6.4 Filter and Project

1. `Filter` keeps the input rows whose `predicate` is `true`; null and `false` drop the row. The
   predicate MUST have type `bool` or `bool?` (`Q3004`). A list input stays a list in the same order.
2. `Project` evaluates each item once per input row. `items` MUST be non-empty (`Q5009`) with unique
   names (`Q2005`). Items MAY be relation-valued (`Relation`, §7.9); this is how nested results are
   written. A list input stays a list in the same order.
3. When `predicate` is an `and` (at any nesting) one of whose conjuncts is not `true` for a row, the
   other conjuncts MAY go unevaluated for that row, and a runtime error they would raise then does
   not occur; this relaxes §7.12 rule 1 for a `Filter`'s predicate, and for an `Update`'s or
   `Delete`'s `filter` (§9.4). If every row's predicate evaluates without error, the `Filter` raises
   no error from it. *Rationale: a scan that reads only the key range a conjunct on the primary key
   allows, or the range of a secondary index's entries, never evaluates the predicate on the rows
   outside it.*

### 6.5 Join

`kind` is one of `inner`, `left`, `right`, `full`, `semi`, `anti`, `mark`, `single`.

1. `on` is evaluated with both sides' binders visible; absent means `true` (a cross join when
   `kind = inner`). It MUST be `bool`/`bool?` (`Q3004`).
2. The right input MUST NOT reference a binder exposed by the left input (`Q5006`); that is an `Apply`.
3. `inner`, `left`, `right`, `full` expose both inputs' binders. `left` makes every right-side column
   nullable, `right` every left-side column, `full` both.
4. `semi` keeps left rows with at least one right row for which `on` is `true`; `anti` keeps left rows
   with none. Both expose only the left binders.
5. `mark` keeps every left row and adds column `mark` (required, `Q5009` if absent) under binder `as`
   (required): `true` if some right row makes `on` `true`; else null if some makes it null; else `false`.
   Its type is `bool?` when `on` is nullable, else `bool`. This is SQL `IN` semantics.
6. `single` is a left join that MUST raise `R0003` if a left row matches more than one right row. It is
   the decorrelated form of a scalar subquery.
7. The output is a bag. *Rationale: preserving order across joins forbids hash joins; order is
   restored with `Sort`.*
8. `on` is a condition on **pairs** of rows, one from each input, and is evaluated only for pairs:
   when either input is empty it is not evaluated at all, so a runtime error in it does not occur.
   When `on` is an `and` (at any nesting) one of whose conjuncts is not `true` for a pair, the other
   conjuncts MAY go unevaluated for that pair, and a runtime error they would raise then does not
   occur; this relaxes §7.12 rule 1 for `on` alone. If every pair's `on` evaluates without error, the
   join raises no error from `on`. *Rationale: a join that finds its pairs by their keys (sorting or
   hashing on the `eq` conjuncts) never forms the pairs whose keys differ.*
9. `single` raises `R0003` once a second right row makes `on` `true` for one left row; which of a
   statement's runtime errors is raised first, when there are several, is not specified.
10. An `inner` or `semi` join whose right input is empty MAY leave its left input unevaluated, and a
    runtime error the left input would raise then does not occur. *Rationale: neither can emit a row;
    an unnested `Apply` joins its correlated side to the outer side's bindings this way round, so that
    over an empty outer side the correlated side raises nothing (§6.6 rule 4).*

### 6.6 Apply (correlated source form)

`Apply` has `Join`'s fields; its `kind` is one of `cross`, `outer`, `semi`, `anti`, `mark`, `single`, but
its right input MAY reference the left input's binders: the right side is evaluated once per left row,
conceptually. Output columns follow §6.5 with `cross` as `inner` and `outer` as `left`.

1. `Apply` is the form every correlated subquery denotes: `Relation`, `Scalar`, `Exists` and `In`
   expressions (§7.9–7.11) are equivalent to an `Apply` of kind `outer`-with-collect, `single`, `mark`
   and `mark` respectively.
2. A conforming planner MUST remove every `Apply`, at every nesting depth, by general unnesting
   (Neumann–Kemper, "Unnesting Arbitrary Queries", BTW 2015) before execution. The executed plan
   MUST contain no operator that re-evaluates a subtree once per outer row, and `EXPLAIN` of the
   physical plan MUST show no `Apply`. An **index nested-loop join** is not such an operator: for each
   batch of outer rows it probes **one access path** of its inner table (the primary key or a `ready` index) at
   the distinct probe keys, with the inner's remaining filters and the join's residual applied to the pairs, and
   it evaluates no other subtree per outer row. A probe is permitted only where the inner is a bare `Scan` of
   one table whose filters are safe (they follow §6.5 rules 8 and 9, so that evaluating them at the probe keys
   alone raises no error and drops no row that evaluating them over the whole scan would keep), and each
   probe key is logged as a read (`isolation.md` §4.4). A probed inner containing a `Limit`, `Sort`, `Aggregate`,
   join, subquery expression or another `Apply` is not an index nested-loop join and is refused by this
   rule. A per-level `Limit`, `Sort` or `Aggregate` inside the right side
   keeps its per-outer-row meaning through unnesting (it becomes a partitioned window or a grouped
   aggregate on the outer key).
3. A client MAY send `Apply` directly. Its meaning is the per-row one, whatever the plan.
4. The right input is evaluated for each left row and for no other: when the left input is empty it is
   not evaluated at all, so a runtime error in it does not occur. A runtime error the right input
   raises for some left row is raised by the `Apply`. `on` is evaluated as §6.5 rules 8 and 9 say, on
   the pairs of one left row and the right rows evaluated for it. The subquery expressions (§7.9–§7.11)
   follow the same rule for the rows they are evaluated on, so an `If` arm that is not selected
   (§7.5) does not evaluate its subqueries.

### 6.7 Aggregate

1. Groups the input by `keys` under `same` and emits one row per group: the keys, then the aggregates,
   under binder `as`. With no keys, it emits **exactly one row**, also for empty input.
2. `AggCall = { function, args: [Expr], distinct: bool, filter: Expr?, order: [SortKey],
   collations: [str?] }`, `collations` being of tree 1.1 and empty by default (§2.21 rule 9). `filter`
   restricts the rows the call sees. `order` is honoured by order-sensitive aggregates (`collect`,
   `string_agg`, `array_agg`, `xmlagg`, `jsonb_agg`, `jsonb_object_agg`, `json_agg`, `json_object_agg`) and
   refused on the others (`Q3002`).
3. Aggregate calls MUST appear only in `Aggregate.aggs` and `Window.items` (`Q3013`). `HAVING` is a
   `Filter` above the `Aggregate`.
4. Core aggregates: `count()` (rows) and `count(x)` (non-null `x`) → `int64`; `sum` → `int128` for
   integer inputs, `decimal(38, s)` for `decimal(p ≤ 38, s)`, `decimal(1000, s)` for
   `decimal(p > 38, s)`, `numeric` for `numeric`, `float64` for floats; `avg` → `decimal(38, 6)` for
   integer inputs, `decimal(38, max(s, 6))` for `decimal(p ≤ 38, s)`, `decimal(1000, max(s, 6))` for
   `decimal(p > 38, s)`, `numeric` for `numeric`, `float64` for floats, and any other argument
   (`decfloat`, `money` among them) is `Q3002`; the statistical aggregates `var_samp`, `var_pop`,
   `stddev_samp` and `stddev_pop` → `numeric` for integer, `decimal` and `numeric` inputs and `float64`
   for floats, any other argument being `Q3002`; `min`, `max` (any type
   with `cmp`); `bool_and`, `bool_or`; `collect(x)` where `x` is a record, union, scalar, array or relation
   (§2.5 rule 2) → `bag<X>`, or `list<X>` when `order` is non-empty; `fusion` and `intersection` (§2.14 rule 2);
   `array_agg(x)` → `array<X>?` (§2.13 rule 6); `xmlagg(x)` → `xml?` (§2.17 rule 4); `jsonb_agg(v)`,
   `jsonb_object_agg(k, v)` → `jsonb?` and `json_agg(v)`, `json_object_agg(k, v)` → `json?` (§2.16 rule 5.6);
   `range_agg` and `range_intersect_agg` of a range or a multirange (§2.19 rule 5). Over an empty set every
   core aggregate except `count` and
   `collect` (empty relation) yields null, so its result type is nullable.
5. A group's key is the value of its first row in input order (it matters where `same` values differ:
   `−0.0` and `+0.0`, two NaN payloads). `filter` is evaluated on every row; the call sees a row on
   which it is `true` and drops one on which it is `false` or null. The call's arguments and `order`
   keys are evaluated only on the rows it sees, so a runtime error in them does not occur on a dropped
   row. A call reads its rows in its `order` (stably), or in input order without one.
6. `distinct` drops every row whose arguments are all `same` (§3.1) as those of a row read before it,
   keeping the first; `count()` with `distinct` is therefore 1 over a non-empty set. Under
   `collations` each operand is judged by its own entry's equality (§2.21 rule 9), so under a
   nondeterministic collation the variants it makes equal are one value, and the one an aggregate
   reads is the **first read**: in the call's `order` (stably) where it has one, else in input order
   (`string_agg(distinct v)` and `array_agg(distinct v)` hold that variant).
7. Every core aggregate but `count()`, `collect`, `array_agg` and the JSON aggregates ignores a null argument;
   `collect` and `array_agg` keep nulls, and the JSON aggregates keep a null value as JSON `null` (§2.16 rule
   5.6).
   `sum` of integers or decimals is exact and is `R0001` exactly when the sum lies outside the result
   type (`int128`, or an unscaled value beyond `10³⁸ − 1`, or `10¹⁰⁰⁰ − 1`, in magnitude), whatever
   the order of the rows. `sum` of `numeric` is exact at the largest display scale among its finite
   values (0 where it has none), as PostgreSQL 17 sums: a NaN makes it NaN, `Infinity` with
   `-Infinity` is NaN, and otherwise an infinity among the values is the sum; it is `R0001` exactly
   when the sum is past `numeric`'s digit limits (§2.10 rule 1), whatever the order of the rows.
   `avg` of `numeric` is that sum, its digits unbounded and the special values as there, divided by
   the count of non-null values as `numeric` `div` divides (§2.10 rule 8: PostgreSQL's display scale,
   rounded half away from zero), so `avg(x)` equals `div(sum(x), count(x))` wherever the sum fits. `sum` of floats is the IEEE sum in `float64`, taken in reading order **starting from the first
   value** (so the sum of `−0.0` alone is `−0.0`); a NaN makes it NaN, and `+∞` with `−∞` is NaN.
   `avg` of integers or decimals is the exact sum (an integer being its `decimal(p, 0)`, §4.1 rule 2)
   divided by the count of non-null values, rounded **half away from zero** to the result's scale, as
   decimal `div` rounds (§4.4 rule 2). The sum is never bounded, so only the average can overflow: it
   is `R0001` exactly when the rounded average lies outside the result type (an unscaled value beyond
   `10³⁸ − 1`, or `10¹⁰⁰⁰ − 1`, in magnitude), whatever the order of the rows. `avg` of floats is the `sum` of floats
   above divided by the count in `float64`. *Rationale*: a scale of 6 is decimal `div`'s least scale,
   so `avg(x)` of a decimal equals `div(sum(x), count(x))` in type and value wherever the sum fits,
   and it leaves 32 integer digits, room for the mean of any `int64` or `uint64` column.
   The statistical aggregates are PostgreSQL 17's. Over no non-null values each is null, and over
   one `var_samp` and `stddev_samp` are null while `var_pop` and `stddev_pop` are 0. Over exact
   inputs (an integer being its `decimal(p, 0)`, a `decimal` read at its scale) the count `n`, `Σx`
   and `Σx²` are kept exactly, so the result never depends on the order of the rows: a NaN or an
   infinity among the values makes it NaN; else, with `d` the largest display scale among the
   values, `N = n·Σx² − (Σx)²` at display scale `2d` is divided by `n·(n − 1)` (`_samp`) or `n²`
   (`_pop`) at `div`'s display scale for those operands (§2.10 rule 8, PostgreSQL's
   `select_div_scale`), rounded half away from zero, and `stddev_*` is the square root of that
   variance at the same scale, rounded half away from zero; where `N` is 0 the result is `0` at
   display scale 0. It is `R0001` only past `numeric`'s digit limits. Over floats, read as
   `float64`, the count, the sum and the sum of squared deviations are updated in reading order by
   the Youngs-Cramer step PostgreSQL's `float8_accum` takes, which does not cancel where `Σx²` and
   `(Σx)²` would: a NaN or an infinity among the values makes the result NaN, and so does a sum or
   sum of squares that overflows (where PostgreSQL raises an error, since float arithmetic never
   raises, §4.4 rule 3); the variance is the sum of squares over `n − 1` or `n`, and the deviation
   its IEEE square root. *Rationale*: an exact argument's variance squares its magnitude (the
   variance of two `int64` extremes needs 38 integer digits) and its deviation is irrational, so no
   fixed `decimal(38, s)` holds either as `avg`'s does; `numeric` grows its scale with the value
   as PostgreSQL's does, and every digit agrees with it.
   `min` and `max` keep the first of values equal under `cmp`. `string_agg(v, sep)` joins the non-null
   values in reading order, each after the first preceded by its own row's `sep` (nothing where `sep`
   is null), and is null where there is no non-null value.

### 6.8 Window

`WinCall = { function, args, partition: [Expr], order: [SortKey], frame: Frame? }`. Each item adds one
column under binder `as`; the input's rows, binders, kind and order are unchanged. Ranking functions
(`row_number`, `rank`, `dense_rank`) take no arguments → `int64`; `lag(x)`, `lag(x, n)` and `lead`
likewise → `X?`, `lag(x, n, d)` → the common type of `x` and `d`, with `n` coercing to `int64`;
`first_value(x)`, `last_value(x)` → `X?`; and every core aggregate, typed as in §6.7. Any other
function there is `Q3002`, or `Q2007` when no catalog has it. `Frame = { unit: rows | range | groups, start: Bound, end: Bound, exclude: none |
current | group | ties }`; `Bound = { kind: unbounded_preceding | preceding | current |
following | unbounded_following, offset: Expr? }`. An invalid frame (start after end, in the order
the kinds are listed; a start of `unbounded_following` or an end of `unbounded_preceding`; an offset
absent from a `preceding` or `following` bound or present on another; `range` with an offset and not
exactly one order key) is `Q5008`. A `rows` or `groups` offset is `int64`; a `range` offset coerces
to a numeric key's type, or is an `interval`, `interval_ym` or `interval_dt` (any qualifier) for a `date`,
`time`, `timestamp` or `timestamptz` key of any precision, or an interval of the key's own family for an `interval_ym` or `interval_dt` key
(`Q3001`). A frame's offsets see no binder (they MAY be parameters or literals).

1. **Partitions, order and peers.** A call's `partition` and `order` expressions are evaluated on
   every input row. The rows are partitioned under `same` (§3.1) on the partition values, so nulls
   share a partition, as do every NaN and both zeros; with no `partition` every row is in one
   partition. Within its partition a call reads the rows in its `order` (§6.9, each key's `desc` and
   `nulls_first` honoured), **stably**: rows equal on every key keep their input order. Two rows of a
   partition are **peers** when they are `same` on every order key, and a run of peers is a **peer
   group**; with no `order` the whole partition is one peer group. Each call partitions and orders
   on its own, and the output keeps the input's rows in the input's order.
2. **Ranking.** `row_number` is the row's 1-based position in its partition's order; `rank` is 1 plus
   the number of rows of the partition before its first peer; `dense_rank` is 1 plus the number of
   peer groups before its own. The ranking functions and `lag` and `lead` ignore `frame`.
3. **Offsets.** `lag(x, n, d)` is `x` on the row `n` rows before the current one in its partition's
   order, `lead(x, n, d)` on the row `n` after; `n` defaults to 1, and 0 is the current row. Where
   the partition has no such row the value is `d` on the current row, or null without `d`. `x`, `n`
   and `d` are evaluated on every input row. `n` is never null (`int64?` does not coerce to `int64`);
   a negative `n` is `R0006`.
4. **Frames.** An absent `frame` is `range` from `unbounded_preceding` to `current`, excluding
   `none`: with an `order`, the partition's rows up to the current row's last peer; without one, the
   whole partition. In the partition's order:
   - `rows`: an offset `k` counts rows. `k preceding` is the row `k` before the current row, `k
     following` the row `k` after, and `current` the current row.
   - `groups`: an offset counts peer groups. A start of `k preceding` or `k following` is the first row
     of the peer group `k` groups before or after the current row's; an end, the last row of that
     group. `current` is the current row's group: its first row as a start, its last as an end.
   - `range`: `current` is as for `groups`. An offset `k` bounds the one order key's value. With `v`
     the current row's key, let `p = v − k` and `f = v + k` for an ascending key, `p = v + k` and
     `f = v − k` for a `desc` one; a start of `k preceding` admits the rows whose key is not before
     `p` in the order, an end of `k preceding` those not after `p`, and `k following` likewise with
     `f`. Integers and decimals compute `p` and `f` exactly (they never overflow). Floats compute them
     in `float64`; an infinite `v` moved toward the opposite infinity by an infinite `k` is that
     opposite infinity, so it admits every non-NaN key. A `date`, `time`, `timestamp` or `timestamptz`
     computes them as the calendar `add` (§7.12 rule 4) of `v` and `k`, or of `v` and `k` with each
     part negated, in microseconds (a `date` as its midnight, a `time` as that time of 1970-01-01, so
     it does not wrap); a value past `int64` microseconds is `R0001`. A null key lies before or after
     every value per its `nulls_first`, and a NaN after every number (before, for `desc`). Where the
     current row's key is null or NaN, an offset bound is the edge of its peer group.
   - A bound past the partition stops at its edge; `unbounded_preceding` is its first row and
     `unbounded_following` its last. A start after the end leaves the frame empty.
   - The offsets of a frame a call uses (not one rule 2 ignores) are each evaluated once, before any
     row, also over an empty input. A null offset, a negative or NaN number, and an
     interval with a negative part (a qualified interval below zero) are `R0006`. A calendar key moved by an
     `interval_ym` or `interval_dt` offset moves as `add` and `sub` move it (§4.4 rule 9).
   - `exclude current` removes the current row from the frame, `group` the current row and its peers,
     `ties` its peers but not the current row; the rest stay in order.
5. **Values over a frame.** `first_value(x)` and `last_value(x)` are `x` on the frame's first and last
   row, null for an empty frame. An aggregate is §6.7's over the frame's rows, read in the partition's
   order (which is the order a float `sum` adds in and `string_agg` joins in); over an empty frame it
   is what it is over an empty group (§6.7 rule 4). `x` and an aggregate's arguments are evaluated on
   every input row.

### 6.9 Sort

`SortKey = { expr: Expr, desc: bool, nulls_first: bool, collation: text? }`. Both flags are always present
in the tree; front ends supply the defaults. `collation`, a field of tree 1.1, names the collation the key's
character strings order by (§2.21); absent, binary order. The output is a `list` ordered by the keys using `cmp` (§3.3), with
null placed per `nulls_first` for each key's top-level value. The sort is **stable**: when the input is
a list, rows equal on every key keep their input order. A key MAY be of any type, including unions and
relations.

### 6.10 Limit

1. `count` and `offset` MUST be `int64` (`Q3001`; no coercion, and `int64?` is `Q3005`) and MUST NOT reference the input's binders; they MAY
   reference parameters and outer binders. A negative value is `R0006`. Absent `count` means no limit;
   absent `offset` means 0.
2. The input MUST be a list (`Q3008`) unless `arbitrary` is `true`, in which case any `count` rows of a
   bag are chosen. *Rationale: an unordered `LIMIT` is a nondeterminism bug far more often than a
   wish; the flag makes the wish explicit.* The GraphQL front end never sets `arbitrary`: a `first:`
   without `orderBy` sorts by the table's primary key, so its pages are deterministic.
3. `ties = true` also keeps every row equal on all sort keys to the last kept row; it requires the input
   to be a `Sort` node directly (`Q3008`).

### 6.11 Distinct

Removes duplicates under `same`. The output is a bag with the input's binders.

### 6.12 SetOp

`op` is `union`, `intersect` or `except`; `all` selects multiset (`true`) or set (`false`) semantics.
`inputs` holds at least two relations (`Q5009`), each with the same number of columns (`Q3010`);
columns unify positionally to their common type (§4.2, `Q3010`); output names are the first input's.
Duplicates are judged by `same`, so two nulls in one column are duplicates. The output is a bag;
`union all` of lists is a bag. More than two inputs fold from the left: `op(a, b, c)` is
`op(op(a, b), c)`, so `except` keeps the rows of the first input that no later input has, and an
`intersect`/`except` with `all = true` counts a row's copies the same way, one fold at a time.

### 6.13 With and CteRef

1. `CteDef = { name, columns: [(name, Type)]?, rel: Rel }`. Names are unique in one `With` (`Q2004`).
   A `CteRef` names a CTE of an enclosing `With` (`Q2008`); its output is the CTE's, under its own
   binder. In a non-recursive `With`, a CTE is in scope in the CTEs after it and in the body, not in its
   own `rel`; in a recursive one, every CTE of the `With` is in scope in every `rel` and the body. The
   nearest enclosing `With` that defines a name is the one a reference names.
2. Every `CteRef` of a non-recursive CTE observes one and the same value within a statement. The
   planner MAY inline a CTE whose body is free of volatile functions. A CTE is evaluated at most once,
   on its first read; a CTE no reference reads is never evaluated, so an error its `rel` would raise
   (a division by zero, `R0005`) is never raised.
3. With `recursive = true`, each CTE MUST declare `columns` (`Q5001`) and its `rel` MUST be a `SetOp`
   with `op = union` whose first input does not reference the CTE (the seed) and whose remaining inputs
   each reference it exactly once (linear recursion) (`Q5001`). The reference MUST NOT stand where a
   step's rows could not be computed from the previous step's new rows alone (`Q5001`): under an
   `Aggregate`, a `Distinct` or a `Nest`; on the null-supplying side of an outer join (the right of
   `left`, the left of `right`, either side of `full`); the right input of an `anti` or `single` join;
   the right input of an `outer`, `anti` or `single` `Apply`; or anywhere inside an expression's
   subquery (`Relation`, `Scalar`, `Exists`, `In`). The preserved side of an outer join, `Window`,
   `Sort`, `Limit`, `Unnest` and `Tag` are allowed. A nested `With` that defines the same name hides
   the outer CTE from the count. A CTE that reaches itself through another is mutual recursion and is
   refused (`Q5001`).
4. Evaluation iterates: the working set is the seed; each step evaluates the recursive inputs against
   the previous step's new rows; with `all = false`, rows `same` as any earlier row are discarded. It
   ends when a step yields no new rows. A server MAY bound the number of steps; exceeding the bound is
   `R0005`. TernDB's bound is 10000 steps that yield new rows: the step after the 10000th that still
   yields new rows is `R0005`.

### 6.14 Nest and Unnest

1. `Nest` groups its input by `keys` under `same` and emits, per group, the keys followed by one
   column `name` holding the group's rows as `bag<{items}>` (or `list<{items}>`, sorted by `order`, when
   `order` is non-empty). It MUST equal `Aggregate` with the same keys and the single aggregate
   `collect(Record(items))` with that `order`. So with no `keys` the whole input is one group, also when
   it is empty: one row whose `name` is the empty relation (§6.7 rule 1). The keys of a group are those
   of its first row in input order, and within a bag the rows keep no particular order.
2. `Unnest` evaluates `value`, a relation-typed or array-typed expression (an array read as the list of its
   elements, §2.13 rule 1) that MAY reference the input's binders, per
   input row, and emits one row per element: the input's columns followed by the element's columns
   (for a scalar relation, the one column `value`, §2.5) under binder `as`. With `outer = true`, an input row whose relation is empty or null emits one row
   with every element column null (so they are nullable); with `outer = false` it emits none, and a
   null relation is treated as an empty one. Without an ordinality, `Row(as)` of the padded row is null. `ordinality` adds an `int64` column, 1-based,
   under `as`; it requires `value` to be a list or an array (`Q3008`). With `outer = true` the ordinality column is
   nullable too, null in the padded row; with an ordinality, `Row(as)` is the record of every column
   under `as`, the element's then the ordinality.

### 6.15 Tag and union-element relations

1. `Tag` turns a relation of records into a relation of union values: each row becomes variant `tag` of
   `type`, which MUST be a union (`Q3001`) with a variant `tag` (`Q2010`) whose payload the input's
   element type coerces to (`Q3001`).
2. A relation whose element type is a union exposes, under its binder, the union's **shared columns**
   (§2.4) as ordinary columns, and the whole element through `Row(binder)` (§7.2). Variant-specific
   fields are read with `Match` (§7.7).
3. `SetOp` inputs of union element type MUST have identical union types (`Q3010`).

## 7. Expressions

| Expr | Fields | Type |
|---|---|---|
| `Col` | `binder, name` | the column's |
| `Row` | `binder` | the binder's element type |
| `Param` | `index` | the declared type |
| `Null` | `type` | `type?` |
| `Literal` | `type, value` | `type` |
| `Call` | `function, args: [Expr]` | per §4.3 |
| `Cast` | `expr, type, mode: strict \| try` | `type` (`type?` for `try`) |
| `If` | `arms: [(cond, value)], else: Expr?` | common type of values |
| `Match` | `expr, arms: [(tag, binder, Expr)], else: Expr?` | common type of arms |
| `Record` | `fields: [(name, Expr)]` | record |
| `Field` | `expr, name` | the field's |
| `Variant` | `type, tag, expr` | `type` |
| `Relation` | `rel` | `rel`'s relation type |
| `Scalar` | `rel` | the single column's |
| `Exists` | `rel` | `bool` |
| `In` | `exprs: [Expr], rel` | `bool` or `bool?` |
| `Action` | — | the DML action union (§9.5) |

### 7.1 Col

Names a column of a binder visible at this point (§8). Its type is the column's as seen there,
including nullability added by an outer join between the binder and this point.

### 7.2 Row

The whole current row of `binder` as a record (or, for a union-element relation, the union value).

### 7.3 Param, Null and Literal

`Param` refers to the envelope's parameter `index` (0-based; `Q4001`). `Null(type)` is the null value
of `type?`. `Literal(type, value)` is a constant: `type` MUST be a non-nullable scalar (§2.1, or a
scalar of §2.7 — not an array, range, multirange, record, union, relation or catalog type reference; `Q3017`;
a constant of a distinct type is a `Cast` of its source's literal, §2.20 rule 3),
and `value` is that type's §12.6 encoding (a `json` value in canonical form, `Q1007`; any other value
outside its type's domain, `Q3020`). A
`decimal(p, s)` literal's unscaled value MUST have at most `p` digits, `−10ᵖ < v < 10ᵖ` whatever `s`
is (`Q3011`, found by the decoder like `Q3017`, since the value is read by its type). A literal is
kept in the shape form (§10.2); a front end puts a value in a literal only when it is a constant of
the statement, and in a parameter when it varies between executions.

### 7.4 Call

Applies a catalog function (§7.12). Unknown function: `Q2007`.

### 7.5 If

Evaluates conditions in order; the first `true` selects its value. No arm `true` and no `else` yields
null (so the type is nullable). Conditions MUST be `bool`/`bool?` (`Q3004`). Unselected arms MUST NOT
be evaluated, so their runtime errors do not occur.

### 7.6 Cast

`strict` raises `R0006` on a value that does not convert; `try` yields null. Permitted casts: between
any two numeric types (range-checked; rounding half away from zero into decimal and integer targets);
between `text` and every scalar (parsing and printing the forms of §3.5); `bytes` ↔ `uuid` (16 octets); records, unions and relations
componentwise where shapes match (field and tag names equal in position), a record target also holding **nullable fields
appended after the source's**, which the value reads as null, at any depth; `list<E> → bag<E>`; and the casts each section of §2.8–§2.21
lists under **Casts** (lengths truncate, precisions round, `date ↔ timestamp`, intervals, arrays, ranges,
`jsonb`, `xml`, the network and bit types, enums from text, a distinct type and its source). Anything
else, including `bag → list`, `timestamp ↔ timestamptz` and `T? → T`, is `Q3012`. Nullability is
judged at every level: a nullable
value (or component) casts only to a nullable type, except that a `try` cast's target is `type?`
whatever `type` says, so `try` takes a nullable value to any permitted base. The zone conversions are functions
(`at_zone(timestamptz, text) → timestamp`, `from_zone(timestamp, text) → timestamptz`, each keeping its
operand's precision); a non-null value is
obtained from a nullable one with `assert_not_null(x) → T` (`R0004` on null).

The zone conversions are strict. A zone is a name of the IANA time zone database (`Europe/Paris`), `UTC`, or a
fixed offset written `+HH:MM` or `-HH:MM`; the database is the host's, so its version is the server's. Any other
text is `R0006`. `at_zone` reads the instant on the zone's wall clocks at the offset in force then. `from_zone`
finds the instant the reading names there: a reading the zone shows twice (its clocks set back) is the **earlier**
of the two instants, and a reading the zone skips (its clocks set forward) is read at the offset in force before
the gap, so `02:30` in a skipped hour is `03:30` in the hour after. A finite value within two days of either end of
the `int64` range is `R0001`; an infinity converts to itself (§2.11 rule 9).

### 7.7 Match

1. `expr` MUST have a union type (`Q3001`). Each arm names a tag (`Q2010`; a tag twice is `Q3009`) and a
   binder through which the payload's fields are read as `Col(binder, field)`.
2. Arms MUST cover every tag unless `else` is present (`Q3009`, naming the missing tags). *Rationale:
   adding a variant to a stored union then fails validation of every query that would silently
   mishandle it.*
3. A null `expr` yields null.

### 7.8 Record, Field, Variant

`Record` builds a record (unique names, `Q2005`). `Field` reads a field of a record-typed expression
(`Q2011`); null record yields null. `Variant` builds variant `tag` of union `type` from a record
expression.

### 7.9 Relation

The value of `rel`, evaluated with the enclosing row's binders visible (§8.3). It is the only way a
nested result is written: TernDB never encodes a nested relation as JSON. A per-level `Sort`, `Limit`
or `Aggregate` inside `rel` applies per enclosing row.

### 7.10 Scalar and Exists

1. `Scalar` requires `rel` to have exactly one column (`Q5009`). More than one row is `R0003`. Zero rows
   yields null, so the type is `T?` — **unless** `rel` is cardinality-one: an `Aggregate` with no keys,
   or a `Project` or `Window` whose input is cardinality-one. Then the type is the column's own.
2. `Exists` is `true` iff `rel` has at least one row.

### 7.11 In

`In(exprs, rel)` requires `rel` to have one column per expression, pairwise comparable by `eq`
(`Q3001`). It is `true` if some row is `eq`-true to the tuple; else null if some comparison is null;
else `false` (SQL semantics, including `NOT IN`'s behaviour with nulls).

### 7.12 The core function catalog

The function catalog is versioned with the tree schema (§13) and published with it. This spec fixes
the core operators' names and typing:

- comparison: `eq ne lt le gt ge` (§3.2), `same` (§3.1, always `bool`), `is_null`, `is_not_null`
  (non-strict, `bool`);
- logic: `and or not` (three-valued, non-strict; `and` is `false` if either side is `false`);
- arithmetic: `add sub mul div mod neg abs` (§4.4);
- integer bitwise (PostgreSQL 17 §9.3, SQL `& | # ~ << >>`), all strict, on every integer type, signed and
  unsigned, as two's complement: `bitand`, `bitor`, `bitxor` of two integers give their common type (§4.2;
  `int16` with `int64` is `int64`, and a pair with no integer common type is `Q3002`); `bitnot` keeps its
  operand's type (`bitnot(0::uint8)` is 255); `shiftleft`, `shiftright` of an integer and an `int32` count
  keep the integer's type. A shift is computed in `w` bits, `w` being 32 for a type of 32 bits or fewer and
  the type's width above that, on the count modulo `w` (taken non-negative: `-1` shifts by `w − 1`), and the
  result wraps to the type, never failing: `1 << 31` is `-2147483648`, `1 << 32` is `1`, `8 >> -1` is `0`,
  `1::int16 << 16` is `0`, `1::int64 << 64` is `1`. `shiftright` is arithmetic on a signed type and logical
  on an unsigned one. This is what PostgreSQL 17 computes, where C leaves the shift undefined;
- `coalesce(x₁…xₙ)`: common type, nullable iff every argument is nullable;
- `assert_not_null`, `at_zone`, `from_zone` (§7.6);
- text: `concat length lower upper contains starts_with like` (`like` takes its escape character as an
  argument), all strict: `concat` of two character strings typed by §2.8 rule 6, `length(text) → int64`, `lower(text)` and
  `upper(text) → text`, `contains(text, text)` and `starts_with(text, text) → bool`,
  `like(text, text, text) → bool`;
- time: `add(timestamptz, interval)` computes calendar parts in UTC; `add(timestamp, interval)` and
  `add(date, interval) → timestamp` compute in civil time; `statement_timestamp() → timestamptz`;
- the operators and functions of §2.8–§2.21, as each section's **Operators** rule names them, with
  the typing of §4.4 rules 5–9 (§2.7 rule 3 for those given no rule yet);
- sequences: `next_value(schema: text, name: text) → int64`, which draws the next value of a sequence
  (`ddl.md` §2.7). It is **volatile**: each call draws a new value, and it is never folded. The other
  sequence functions are PostgreSQL 17's `currval`, `setval` and `lastval` (§9.17), equally volatile, all
  strict (null, doing nothing, where an argument is), and all naming a sequence that does not exist `Q6003`:
  - `current_value(schema: text, name: text) → int64`: the value this **session** (connection) last took
    from the sequence, by a draw or by a `set_value` with `is_called`, whatever other sessions have drawn
    since; `R0031` (`currval of sequence "s" is not yet defined in this session`) if it has taken none. A
    sequence dropped and created again under the same name is a new sequence. Needs `usage`.
  - `set_value(schema: text, name: text, v: int64 [, is_called: bool]) → int64` is `v`, and moves the
    sequence: with `is_called` (the default) `v` counts as handed out, so the next draw takes the value one
    `increment` past it — wrapping a cycling sequence, and exhausting a non-cycling one at its bound
    (`ddl.md` §2.7 rule 6) — and `v` becomes the session's value of it (its `current_value`,
    and its `last_drawn_value` only if it is the sequence last drawn from); without, the next draw takes `v` itself. `v` outside the sequence's committed `min`
    to `max` is `R0032` (`setval: value v is out of bounds for sequence "s" (min..max)`). Needs `update`
    on the sequence and `usage` on its namespace, and not `usage` on the sequence (`ddl.md` §2.10 rule 3).
  - `last_drawn_value() → int64`: the session's value of the sequence it last drew from (a `next_value`,
    a default's or an identity column's). A `set_value` never changes *which* sequence that is, but a
    `set_value` with `is_called` on that same sequence changes the value returned, as PostgreSQL's
    `lastval` after `setval` does: draw 1, `set_value(…, 9)`, then `last_drawn_value()` is 9. `R0031`
    (`lastval is not yet defined in this session`) if it has drawn none, or the sequence it last drew
    from no longer exists in the statement's catalog. Needs `usage` on that sequence and no namespace
    `usage`, since no name is looked up. (The name is not `last_value`, which is the window function of §6.8.)

  **They are not transactional**, as PostgreSQL's are not: a `set_value` moves the shared position at once,
  seen by every transaction, and a rollback does not take it back; the session's values belong to the
  connection, not to a transaction, so a rollback leaves them too. A `set_value` reads the sequence's
  committed options, as a draw does (`ddl.md` §2.7 rule 8).

The operands of the comparisons, `same` and `coalesce` meet at their common type (§4.2, `Q3001`);
`eq`/`ne` then refuse a relation type anywhere in it (`Q3006`) and the orderings an unorderable one
(`Q3007`). A comparison other than `same` is `bool?` when an operand is nullable **or when the common
type holds a nullable type in a record field, a union payload or an array element at any depth**,
since §3.2 rules 2, 3 and 6 make it null where a field or element pair is; otherwise it is `bool`. `and`, `or` and `not` take
`bool`/`bool?` (`Q3002`) and are `bool?` when an argument is.

How the functions evaluate, where the tables above leave it open:

1. `and` and `or` are non-strict in their **values**, not lazy in their **evaluation**: both operands
   are evaluated for every row, so a runtime error in either occurs whatever the other's value.
   `coalesce` evaluates an argument only on the rows on which every earlier argument was null, as the
   `If` it abbreviates would (§7.5), so a later argument's runtime error does not occur on a row an
   earlier one decided.
2. `length` counts code points (Unicode scalar values), not octets. `lower` and `upper` apply the
   Unicode simple case mappings, one code point to one, with no locale. `contains` and `starts_with`
   compare octets.
3. `like(s, pattern, escape)`: in `pattern`, `%` matches any run of zero or more code points, `_`
   exactly one, and every other code point itself, case-sensitively. `escape` is the empty text (no
   escape) or one code point, and makes the `%`, `_` or escape that follows it literal. An escape of
   more than one code point, an escape followed by any other code point, and an escape that ends the
   pattern are `R0006`.
4. The calendar `add(t, interval)` adds the months first, keeping the day of the month but clamping
   it to the last day of the month reached (`2024-01-31` plus one month is `2024-02-29`), then the
   days, then the microseconds. A `date` is midnight of its day. A result beyond `int64`
   microseconds, or on one of the two integers reserved for the infinities, is `R0001`; an infinite
   operand gives itself (§2.11 rule 9).
The core functions resolve before a catalog's own; a name no catalog has is `Q2007`. A function the
catalog has that is not an aggregate, written as an `AggCall`, is `Q3002`.

## 8. Names, binders and scoping

### 8.1 Catalog names

A `QualName` is `(schema, name)`, both required. There is no search path in a tree; the front end
resolves one. Names compare byte-for-byte.

### 8.2 Binders

1. Columns are referenced by **binder and name**: `Col(binder, name)`. Ordinals are never used in a
   tree. *Rationale: names survive column reordering, read well in `EXPLAIN`, and are what a client
   building trees by hand already has; resolution to positions is the server's job.*
2. A binder is a non-empty string (`Q5009`) introduced by a node's `as` field (or a `Match` arm, or
   a DML node's `old` or `excluded`). Every binder MUST be unique across the whole statement
   (`Q2004`). A `Match` arm's binder is visible in that arm's expression only. *Rationale: no shadowing, so a reference has
   exactly one possible meaning and the error is always "unknown", never "ambiguous".*
3. The nodes listed with `as` in §6 introduce a binder; their consumers see their columns only
   through it. `Filter`, `Sort`, `Limit` and `Distinct` pass their input's exposed binders through
   unchanged. `Join` and `Apply` expose per §6.5; `Window` and `Unnest` add their own binder to the
   input's.
4. A `Join` or `Apply` binder and its `mark` column name are both required for `mark` and otherwise
   MUST both be absent (`Q5009`). A reference from a `Join`'s right input to a binder of its left
   input is `Q5006` (§6.5 rule 2), not `Q2006`.

### 8.3 Scope

The binders **visible** to an expression attached to node `N` are, in order of search:

1. the binders exposed by `N`'s inputs (for `Join` and `Apply`'s `on`, both inputs; for `Project`,
   `Aggregate`, `Window`, `Filter`, `Sort`, `Nest`, `Unnest`, its one input; for a DML node, §9);
2. then, if `N` lies inside a subquery expression (`Relation`, `Scalar`, `Exists`, `In`) or the right
   input of an `Apply`, the binders visible at that expression (or exposed by the `Apply`'s left
   input), recursively outward.

A reference to a binder found by step 2 is a **correlated** reference. A binder that exists in the
statement but is not visible is `Q2006`; one that does not exist is `Q2002`; a column the binder does
not have is `Q2003`.

Expressions under `Limit.count`/`offset` and `Values.rows` see only step 2.

### 8.4 Output names

A node's output columns are its exposed binders' columns, in the order the binders were exposed
(left before right), each binder's columns in their own order. Where §5 rule 5 requires unique names, the
plain column names (without binder) MUST be unique.

## 9. DML

All DML nodes are statement roots only; a DML node elsewhere is `Q5002`. Data-modifying CTEs are not
in 1.0.

### 9.1 Binders in DML

Each DML node has a binder `as` for the target row and an optional binder `old`. In `filter`, `set`
and the conflict action, `as` denotes the existing row. In `returning`, `as` denotes the row as it was
written (or, for `Delete`, as it was removed), and `old` denotes the row as it was before the
statement, with every column nullable (null for a newly inserted row).

**Visibility of a statement's own writes.** Every read a DML statement makes — its `source`,
`from`/`using`, its target rows and `filter`, an upsert's conflict check, and every subquery of a
`set`, conflict action or `returning` item — sees the transaction's state as of the statement's start
(its snapshot, `isolation.md` §4.1, with the transaction's earlier statements' writes), and none sees
the statement's own writes. A statement's writes are applied together after those reads; a
statement that must wait for a row lock (`isolation.md` §4.2 rule 1) has written nothing, and is run
again whole once the holder has ended. Constraints (`ddl.md` §2.6) are judged on what the statement
writes: two rows of one statement with one key are a `unique_violation` (`T3001`), as two
statements' would be.
*Rationale: statement-level visibility is what SQL gives, and it makes a statement's meaning
independent of the order it visits rows in.*

### 9.2 Insert

`Insert { table, as, old: binder?, columns: [name], source: Rel, on_conflict: OnConflict?, returning:
[(name, Expr)] }`

1. `columns` MUST name distinct (`Q5005`) insertable columns (`Q5003`). Source columns pair with
   `columns` by position; their counts MUST match (`Q3001`) and each MUST coerce to the target column
   (`Q3001`). A nullable source column into a non-null target is `Q3005`.
   *Rationale: a NOT NULL violation that can be found statically is found statically.*
2. Columns not named take their defaults, identity values or generated values (`ddl.md` §2.7). A
   generated column, or an identity column declared `always`, MUST NOT be named (`Q5003`).

### 9.3 Upsert

`OnConflict { target: columns [name] | constraint name, excluded: binder, action: nothing | update {
set: [(name, Expr)], where: Expr? } }`

1. `target` MUST identify a unique constraint or unique index of the table (`Q5004`).
2. For each source row: if no existing row conflicts on `target`, the row is inserted. Otherwise, with
   `nothing` the row is skipped; with `update`, if `where` is absent or `true` the existing row is
   updated by `set`, evaluated with `as` (the existing row) and `excluded` (the proposed row) visible;
   else it is skipped. Skipped rows produce no `returning` row and are not counted. Both `as` and
   `excluded` have the table's row type; `target`'s columns match a unique key's in any order, and a
   constraint name matches a unique constraint's or a unique index's name. The existing row is found
   through `target` alone: a source row with a null in `target`'s columns conflicts with no row and is
   inserted (`ddl.md` §2.5 rule 2), and a row inserted or updated by the upsert that conflicts on
   another unique key is `T3001`, as an insert's would be.
3. A statement that would insert or update the same target row twice is `R0007`. Source rows are
   taken in source order, and a row whose key an earlier row of the same statement inserted or
   updated conflicts with that row: with `nothing`, or with a `where` that is not `true`, it is
   skipped; otherwise it is `R0007`.

### 9.4 Update and Delete

`Update { table, as, old: binder?, from: Rel?, filter: Expr?, set: [(name, Expr)], returning }`,
`Delete { table, as, old: binder?, using: Rel?, filter: Expr?, returning }`.

1. `set` MUST be non-empty (`Q5009`) and name each column at most once (`Q5005`); values coerce to the
   column's type (`Q3001`, `Q3005`).
2. `from`/`using` is joined to the target by `filter`; its binders are visible in `filter`, `set` and
   `returning`. A target row matched by more than one `from` row MUST raise `R0007` (Postgres picks one
   arbitrarily; TernDB refuses).
3. Absent `filter` means every row.
4. An `Update` that sets a primary-key column moves the row to its new key. Every moved row leaves
   its old key before any takes its new one, so keys may be exchanged or shifted within one
   statement; a new key that another row still holds is `T3001`.

### 9.5 Returning and Action

`returning` items see `as`, `old`, and the `from`/`using` binders. `Action()` is valid only in
`returning` (`Q5002`), outside any subquery of a returning item, and has type `union<inserted: {}, updated: {}, deleted: {}>`. The result is a bag
of the returning records, one per row the statement wrote. `returning` is evaluated before the
statement's writes are applied (§9.1), so a subquery in it does not see them.

## 10. Parameters, shape and batches

### 10.1 Declaration and binding

1. Every parameter is declared in the envelope with a type (any type, including relation types).
   Every declared parameter MUST be referenced at least once (`Q4002`).
2. A bound value MUST have the declared type exactly (`Q4003`); no coercion happens at bind. The
   number of values MUST equal the number of declarations (`Q4004`). Null bound to a non-nullable
   parameter is `Q4005`.
3. Parameter names are documentation and error-message material only.

### 10.2 Shape

The **shape form** of a validated statement is its canonical encoding (§12) at the server's current
schema version, after: (a) every `ParamDecl.name` is made absent; (b) `spans` is made absent; (c) every
binder is replaced by `b<i>` and every CTE name by `c<i>`, numbered in order of first introduction in
pre-order. A binder is introduced by an `as`, a `Match` arm, a DML node's `as`, `old` or `excluded`; a
CTE name by its `CteDef`. A reference (`Col`, `Row`, `CteRef`) takes the number of what it resolves
to (§8.3, §6.13), so an inner CTE that reuses an outer name gets its own. Output column names, parameter types, literal types and values, table names and everything
else are kept.

1. Two statements have the **same shape** iff their shape forms are byte-identical.
2. The **shape digest** is the SHA-256 of the shape form (32 octets); the wire carries it as is
   (`wire-protocol.md` §4.3). A server's plan cache MUST key on the shape form or its shape digest,
   together with the catalog version the plan was made against. A server MAY re-plan for
   particular parameter values, but MUST NOT give two statements of the same shape different
   validation results.
3. `EXPLAIN` MUST report the shape digest, so a test can check that two trees share a plan.

### 10.3 Batches

An execution MAY bind a **batch**: a sequence of parameter tuples. The statement then runs once per
tuple, in order, within one transaction (the caller's, or an implicit one), atomically: if any run
fails, none take effect. Results are returned per tuple, in order, tagged with the tuple's index.

### 10.4 Relation-valued parameters

A parameter of relation type, read through `ParamScan` or used as a `Relation`-typed expression, is
the preferred form of bulk input: one execution, one plan, set-based. *Rationale: a batch of 10,000
inserts is 10,000 executions; a `ParamScan` of 10,000 rows is one.* The wire MAY carry such a
parameter in the columnar result layout instead of §12.6 (`wire-protocol.md` §4.2); the value bound
is the same.

## 11. Validation and the error model

### 11.1 Errors

A validation error is `{ code, path, message, details }`. `code` is stable across releases and is what
clients and tests match on; `message` is human text and not stable. `path` locates the node: a
sequence of steps, each a field name from the schema with an index for list elements, written
`/statement/source/rows/0/1`. An error in a bound parameter value has the path
`/params/<tuple>/<index>` (both 0-based: the tuple of the batch, §10.3, and the declaration), followed
by one `/<field or element index>` step per level into a composite value. `details` is a map from stable keys (`binder`, `column`, `expected`,
`actual`, `missing_tags`, …) to text. When `spans` is present, the error also carries the source span.

1. **Steps.** Field names are the schema's (§5–§9, `ddl.md` §3.2–§3.3: `as`, `else`), not an
   implementation's. A component of a tuple the schema writes in parentheses is a step by its name
   where the schema names it (`If`'s `arms/0/cond`) and otherwise by its 0-based position: the
   expression of a `(name, Expr)` item is `items/0/1`, an aggregate's call `aggs/0/1`, a `Match` arm's
   expression `arms/0/2`, an `append_fields` fill `fields/0/2`, a `change_fields` add's fill `actions/0/fill`. A `choice` adds no step: the chosen
   alternative's fields follow the field that holds it (`constraints/0/body/expr`,
   `actions/2/def/default`, `on_conflict/set/0/1`). A `Statement` is a choice, so its fields follow
   `/statement` (`/statement/rel`, `/statement/source`); a view's query is the node `/statement/query`
   and its relation `/statement/query/rel`.
2. **What a path names.** An error about a node, or about something in it that is not a node (a
   binder, a name, a type, a duplicated item), has the path of that `Statement`, `Rel` or `Expr` node.
   A decode error has the path of the innermost node whose header or payload was being read. An error
   outside every node has the path of what was being read or is wrong: `/params/<i>` for the
   declaration of parameter `i` (a type that does not decode, a parameter never referenced, `Q4002`),
   `/params` for the list itself
   (`Q6001`), `/spans/<i>` for a span. An error about the envelope as a whole (its version, octets
   after it) has the empty path. A declaration's path has two steps and a bound value's at least
   three, so the two never collide.
3. **Order.** Paths are ordered by the pre-order of the tree: a path comes before every path it is a
   prefix of, and siblings come in the order the schema lists them, which is the order of the
   encoding (§12), so `/params` comes before `/statement`. Two errors with the same path are ordered
   as what in the node each is about comes in the schema (a table's name before its columns); two
   about the same thing come in either order.
4. **Details.** Each key appears at most once, and the wire carries them sorted by key
   (`wire-protocol.md` §8.1). The keys are `binder`, `column`, `field`, `tag`, `table`, `function`,
   `cte` and `param` for the name an error is about, `expected` and `actual` for types in their §15
   text form, and `missing_tags` for the tags a `Match` leaves uncovered, comma-separated in
   declaration order. A key is given where the error has what it names; a client MUST NOT rely on any
   key being present.

### 11.2 Order of checks

Validation runs in phases: decode (`Q1…`), names (`Q2…`), types (`Q3…`), parameters and structure
(`Q4…`, `Q5…`). A server MUST stop after the first phase that finds an error. Within that phase it MUST
report the error whose path comes first in pre-order, and SHOULD report every other independent error
in that phase, sorted by path (§11.1 rule 3). An error is independent when it is not a consequence of
another: a node that cannot be typed because a child could not be gets no error of its own.

### 11.3 Codes

The validation codes (`Q…`) and the runtime codes (`R…`) this spec raises, with their names, are
registered in `errors.md` §2 and §3; that registry is the one list of them, and its rules (code form,
names as aliases, no reuse) apply here. Constraint violations and transaction errors (`T…`) are raised
under `isolation.md` and registered in `errors.md` §4.

## 12. Canonical binary encoding

The same bytes cross the C ABI and the wire. `wire-protocol.md` frames them and MUST NOT alter them.

### 12.1 Primitives

| Primitive | Encoding |
|---|---|
| `uvar` | unsigned LEB128, minimal (no redundant `0x80` continuation bytes) |
| `svar` | zigzag, then `uvar` |
| `bool` | one octet, `0x00` or `0x01` |
| `str` | `uvar` byte length, then UTF-8 |
| `list<X>` | `uvar` count, then each `X` |
| `opt<X>` | `0x00`, or `0x01` then `X` |
| `enum` | `uvar` ordinal, from 0 in the order the spec lists the values; one past the last is `Q1002` |
| `node` | `uvar` kind, `uvar` payload length, then the payload: the node's fields in the order this spec lists them |

The encoding is **canonical**: one tree has exactly one encoding. A decoder MUST refuse with `Q1003` a
non-minimal `uvar`, a `bool` other than 0/1, an `opt` tag other than 0/1, or a nullable wrapper around
a nullable type. *Rationale: canonical bytes make shape equality a byte comparison.* Pairs
`(name, X)` encode as `str` then `X`. A binder is a `str`.

### 12.2 Envelope

```
Envelope  := uvar major, uvar minor, list<ParamDecl>, node Statement, opt<Spans>
ParamDecl := opt<str> name, Type
Spans     := list<(uvar node_preorder_index, uvar start, uvar end)>   ordered by index
```

A span's index counts the statement's `Statement`, `Rel` and `Expr` nodes from 0 (the `Statement`) in
the order their kinds appear in the encoding; `Type` nodes are not counted. The indexes MUST strictly
increase (`Q1003`, so a set of spans has one encoding). An index past the last node, or a `start`
after its `end`, is `Q1001`.

### 12.3 Types

`Type` is a `node` with kind:

| Kind | Type | Payload |
|---|---|---|
| 0 | `bool` | — |
| 1–4 | `int16`, `int32`, `int64`, `int128` | — |
| 5, 6 | `float32`, `float64` | — |
| 7 | `decimal` | `uvar p, uvar s` |
| 8, 9 | `text`, `bytes` | — |
| 10–13 | `date`, `time`, `timestamp` (`datetime`), `timestamptz`, each of precision 6 | — |
| 14, 15 | `interval`, `uuid` | — |
| 16 | record | `list<(str, Type)>` |
| 17 | union | `list<(str, Type)>` |
| 18 | `bag` | `Type` |
| 19 | `list` | `Type` |
| 20 | nullable | `Type` (not itself nullable) |
| 21 | `int8` | — |
| 22–25 | `uint8`, `uint16`, `uint32`, `uint64` | — |
| 26 | `json` | — |
| 27–31 | `numeric`, `jsonb`, `xml`, `money`, `inet` | — |
| 32 | named type reference (`ddl.md` §2.8): a record, union, enum, domain or range alias | `str schema, str name` |
| 33 | distinct type reference (§2.20 rule 3) | `str schema, str name` |
| 34 | structured type reference (§2.20 rule 4) | `str schema, str name` |
| 35–63 | reserved (named catalog types, `ddl.md`) | |
| 64, 65 | `varchar(n)`, `char(n)` | `uvar n` |
| 66, 67 | `varbinary(n)`, `binary(n)` | `uvar n` |
| 68 | `decfloat(p)` | `uvar p` (16 or 34) |
| 69–71 | `time(p)`, `timestamp(p)`, `timestamptz(p)` | `uvar p` (0–5) |
| 72 | `timetz(p)` | `uvar p` (0–6) |
| 73 | `interval_ym(q, l)` | `uvar q` (0 `year`, 1 `month`, 2 `year to month`), `uvar l` |
| 74 | `interval_dt(q, l, p)` | `uvar q` (0 `day`, 1 `hour`, 2 `minute`, 3 `second`, 4 `day to hour`, 5 `day to minute`, 6 `day to second`, 7 `hour to minute`, 8 `hour to second`, 9 `minute to second`), `uvar l`, `uvar p` |
| 75 | `array` | `Type` element, `uvar m` (0 for no bound) |
| 76, 77 | `range`, `multirange` | `Type` subtype |
| 78–80 | `cidr`, `macaddr`, `macaddr8` | — |
| 81, 82 | `bit(n)`, `varbit(n)` | `uvar n` (`varbit`: 0 for no bound) |
| 83–127 | reserved (scalar and constructed types) | |

The precision-6 forms of `time`, `timestamp` and `timestamptz` are kinds 11–13, never kinds 69–71
(`Q1003`), so one type has one encoding; `timetz` has kind 72 at every precision. `decimal` (kind 7)
takes `1 ≤ p ≤ 1000`. A parameter out of its range is `Q3019` (§2.7 rule 1). Kinds 27–31, 33, 34 and
64–82 are tree schema 1.1 (§13.2): an envelope of minor 0 that uses one is `Q1002`, and an encoder
refuses to write one there with the same code. Kind 32, the named type reference, is of tree 1.0.

A named type reference denotes the structure its catalog type defines, resolved at validation against
the statement's catalog snapshot (an unknown name is `Q6004`); it is an alias, so type identity (§2.6)
compares the structures. It MAY appear wherever a statement declares a type: a `ParamDecl`, `Values`
columns, `Cast`, `Tag`, `Variant`, inside another type, and in DDL statements. A named type is never
nullable, so a nullable wrapper around a reference is canonical. Kinds 33 and 34 are references too,
resolved the same way, but **nominal** (§2.6): their identity is the name, and their structure is
what is stored and sent (§2.20). Because
the reference is kept in the encoding, it is part of the statement's shape (§10.2). A result type is always **structural**: a server MUST NOT send a named catalog
type (kinds 32–63) in a statement's result type, and sends the structure the name denotes
(`wire-protocol.md` §6.1).

### 12.4 Relational and expression kinds

Each payload is the fields in the order of the tables in §6, §7 and §9; an `Expr?` is `opt<node>`, a
`[X]` is `list<X>`, a name or binder is `str`, `QualName` is `str schema, str name`, a kind/op/mode is
an `enum` in the order the spec lists its values.

Rel kinds: 1 `Scan`, 2 `Values`, 3 `ParamScan`, 4 `Filter`, 5 `Project`, 6 `Join`, 7 `Apply`,
8 `Aggregate`, 9 `Window`, 10 `Sort`, 11 `Limit`, 12 `Distinct`, 13 `SetOp`, 14 `With`, 15 `CteRef`,
16 `Nest`, 17 `Unnest`, 18 `Tag`. Expr kinds: 1 `Col`, 2 `Row`, 3 `Param`, 4 `Null`, 5 `Call`, 6 `Cast`,
7 `If`, 8 `Match`, 9 `Record`, 10 `Field`, 11 `Variant`, 12 `Relation`, 13 `Scalar`, 14 `Exists`, 15 `In`,
16 `Action`, 17 `Literal` (payload `Type`, then the value's §12.6 encoding). The auxiliary records `AggCall`, `WinCall`, `Frame`, `Bound`, `SortKey`, `CteDef`,
`OnConflict` are encoded inline as their fields in order (not as nodes); `SortKey.collation` (`opt<str>`)
is of tree 1.1, and so is a call's trailing collation argument (§2.21), encoded as any argument is: an
envelope of minor 0 that holds either is `Q1002`, and an encoder refuses to write one there. The
grouping collations of §2.21 rule 9 are of tree 1.1 too, each a `list<opt<str>>` after the node's other
fields (`Aggregate`, `Distinct`, `SetOp`), after a window call's frame or after an aggregate call's
`order` (`AggCall.collations`); under minor 0 they are absent,
and an encoder refuses a non-empty one there (`Q1002`). A choice inside them
(`OnConflict.target`, `action`) is an `enum` followed by the chosen alternative's fields (`target`: 0
`columns`, then `list<str>`, 1 `constraint`, then `str`; `action`: 0 `nothing`, 1 `update`, then `set`
and `where`). An optional list (`CteDef.columns`) is `opt<list<…>>`; `Values.rows` is
`list<list<node>>`. Kind 0 and kinds 64 and above in every family are reserved, except the type
kinds §12.3 assigns.

A `Literal`'s value can be read only through its type, so the decoder checks that type as it reads
it: one that is not a non-null scalar is refused with `Q3017` during decoding, the one `Q3…` code the
decode phase (§11.2) raises.

### 12.5 Statement kinds

1 `Query`, 2 `Insert`, 3 `Update`, 4 `Delete`, 5 `Explain` (payload: `node statement, bool analyze,
bool verbose`; the inner statement is one level deeper for `Q1006`); 32–63 DDL, assigned and encoded
by `ddl.md` §3.

### 12.6 Parameter and literal values

A parameter value is encoded by its declared type, with no tags (the type is known):

| Type | Encoding |
|---|---|
| `bool` | one octet |
| `intN` | N/8 octets, little-endian two's complement |
| `uintN` | N/8 octets, little-endian unsigned |
| `decimal(p ≤ 38, s)` | 16 octets, little-endian unscaled `int128` |
| `float32`/`float64` | IEEE 754, little-endian |
| `text`, `bytes`, `json` | `uvar` length, octets (`json`: its canonical form, §3.5) |
| `date` | `int32` LE, days since 1970-01-01; −2³¹ and 2³¹ − 1 are `-infinity` and `infinity` (§2.11 rule 9), as −2⁶³ and 2⁶³ − 1 are for the timestamps below |
| `time`, `timestamp`, `timestamptz`, any precision | `int64` LE microseconds (since midnight; since 1970-01-01T00:00 civil; since the Unix epoch) |
| `timetz` | `int64` LE microseconds since midnight, then `int32` LE offset in seconds east of UTC |
| `interval` | `int32` months, `int32` days, `int64` micros, each LE |
| `interval_ym` | `int32` LE months |
| `interval_dt` | `int64` LE microseconds |
| `uuid` | 16 octets, RFC 9562 order |
| `varchar`, `char`, `xml` | as `text` (`char(n)` padded to `n` code points) |
| `varbinary`, `binary` | as `bytes` |
| `numeric`, `decimal(p > 38)` | `uvar` length, then the value's text form (§3.5), ASCII; any form §3.5 reads is accepted (a decimal's rounded half away from zero to its scale), text it does not read and a special value for a decimal are outside the domain (§2.7 rule 2), and a decimal with more digits than its precision is `Q3011` |
| `jsonb` | `uvar` length, then its text form (§2.16 rule 2) |
| `decfloat(16)`, `decfloat(34)` | 8 or 16 octets, IEEE 754-2008 BID encoding, LE |
| `money` | `int64` LE hundredths |
| `inet`, `cidr` | 18 octets: family (4 or 6), prefix length, 16 address octets (IPv4 in the first 4, the rest zero) |
| `macaddr`, `macaddr8` | 6 or 8 octets |
| `bit`, `varbit` | `uint32` LE bit count, then ⌈count/8⌉ octets, most significant bit first, padding bits zero |
| `array` | `uvar` count, then each element (by the element type, so a nullable element has its tag) |
| `range` | one flags octet (§2.19 rule 6), then the lower bound when finite, then the upper when finite |
| `multirange` | `uvar` count, then each range |
| distinct type | as its source |
| structured type | as its structure, a union (§2.20 rule 4) |
| `T?` | `0x00` for null, or `0x01` then the `T` encoding |
| record | each field in order |
| union | `uvar` discriminant, then the payload record |
| `bag`/`list` | `uvar` count, then each element |

Fixed-width scalars are fixed-width so a decoder can read a column without a varint loop. This table
is the encoding of parameter values and of `Literal` values. Results are not encoded this way: they
use the columnar result encoding of `wire-protocol.md` §6, which holds each **fixed-width scalar
payload** in exactly the octets this table gives that scalar, so one scalar decoder serves parameters,
literals and result columns. If the wire spec needs a different fixed-width scalar encoding, it changes
this table in the same commit.

### 12.7 Worked encoding

`(query :rel (filter :input (scan :table app.t :as t) :predicate (call eq t.id $0)))`, with one
parameter `$0` named `id` of type `int64` and no spans, is these 40 octets:

```
01 00                      major 1, minor 0
01  01 02 69 64  03 00     one ParamDecl: name "id", Type int64 (kind 3, empty payload)
01 1c                      Statement Query, 28-octet payload
  04 1a                    Rel Filter, 26 octets
    01 08 03 61 70 70 01 74 01 74          Scan: "app", "t", binder "t"
    05 0e 02 65 71 02                      Call "eq", two arguments
      01 05 01 74 02 69 64                 Col "t" "id"
      03 01 00                             Param 0
00                         no spans
```

Its shape form (§10.2) drops the parameter's name and renames the binder `t` to `b0`, which grows
the `Scan`, the `Col` and every length around them:

```
01 00  01 00 03 00  01 1e  04 1c  01 09 03 61 70 70 01 74 02 62 30
05 0f 02 65 71 02  01 06 02 62 30 02 69 64  03 01 00  00
```

## 13. Versioning and negotiation

1. The tree schema has a version `major.minor`, published with every release as a machine-readable
   schema file together with the function catalog and error codes. The schema file is a JSON
   description of every node kind, field, enum and type kind, **generated from the implementation's
   source** at build time, so it cannot drift from what the server decodes.
2. A **minor** version MAY add node kinds, enum values, functions, error codes and fields. An added
   field MUST be appended to the end of its node's payload and MUST have a default value under which the
   node means exactly what it meant before. A minor version MUST NOT change the meaning of any existing
   tree.
3. A **major** version MAY change anything. A server MUST accept its current major and the two
   previous majors.
4. **Negotiation.** On the wire, the client offers the list of `(major, max_minor)` it supports; the
   server answers with the highest common major and, for it, `min(client max_minor, server max_minor)`.
   No common major ends the connection with `Q1005`. Through the C ABI, `terndb_tree_version()` reports
   the library's `(major, minor)`, and that is the negotiated version.
5. An envelope's version MUST have the negotiated major and a minor at most the negotiated minor
   (`Q1005`). Its fields are decoded per its own minor; fields of a later minor take their defaults.
   An encoder MUST NOT emit a field or kind beyond the envelope's minor.
6. Shape forms are computed after re-encoding at the server's current version (§10.2), so one query
   sent by clients of different minors has one shape.

## 14. Substrait

A server MUST accept a Substrait plan in place of a tree, in the one Substrait version pinned for its
release (`Q7004` otherwise), and MUST translate it to a tree that is then validated as any other.
Errors from the translation are `Q7…` with a path into the Substrait plan; errors from validation carry
the tree path and the Substrait relation's anchor. Substrait is **import-only**: TernDB never exports
its plans as Substrait.

### 14.1 What maps

| Substrait | Tree |
|---|---|
| `ReadRel` named table | `Scan` |
| `ReadRel` virtual table | `Values` of `Literal`s |
| `FilterRel`, `SortRel` | `Filter`, `Sort` |
| `ProjectRel` (+ `emit`) | `Project` listing the kept input fields and the new expressions |
| `JoinRel` inner/left/right/outer/left_semi/left_anti/left_single/left_mark | `Join` inner/left/right/full/semi/anti/single/mark; the `right_*` kinds swap inputs |
| `CrossRel` | `Join` inner, no `on` |
| `HashJoinRel`, `MergeJoinRel`, `NestedLoopJoinRel` | `Join`; the physical choice is dropped |
| `AggregateRel` with one grouping set | `Aggregate` |
| `FetchRel` | `Limit`, with `arbitrary = true` unless its input maps to a `Sort` |
| `SetRel` union/minus/intersection (primary and multiset forms with two inputs) | `SetOp` |
| `ConsistentPartitionWindowRel`, window function expressions | `Window` |
| `WriteRel` insert/delete/update | `Insert`/`Delete`/`Update`; output mode "modified records" becomes `returning` of every column |
| field reference (ordinal, `outer_reference` steps) | `Col` by the referenced column's name; outer steps become correlated references |
| literal of a mapped scalar type | `Literal`; a null literal is `Null` |
| scalar function in a mapped extension URI | `Call` per the published mapping table |
| `IfThen`, `SwitchExpression` | `If` |
| `Cast` (throw / return null) | `Cast` strict / try |
| scalar, in-predicate and `exists` subqueries | `Scalar`, `In`, `Exists` |
| `SingularOrList`, `MultiOrList` | `In` over `Values` |
| types `boolean i8 i16 i32 i64 fp32 fp64 string binary date time uuid decimal(p≤38)` | the matching scalar |
| `timestamp`, `timestamp_tz`, precision variants with precision ≤ 6 | `timestamp(p)`, `timestamptz(p)` |
| `varchar<L>`, `fixed_char<L>`, `fixed_binary<L>` | `varchar(L)`, `char(L)`, `binary(L)` |
| `interval_year` | `interval_ym(year to month, 9)` |
| `interval_day<P>` with `P ≤ 6` | `interval_dt(day to second, 9, P)` |
| `interval_compound` | `interval` |
| `struct` (names from the enclosing `NamedStruct`, else `f0`, `f1`, …) | record |
| `list<struct>`, `list<T>` of a mapped scalar `T` | `list<record>`, `list<T>` |

### 14.2 What does not map, and why

| Substrait | Code | Why |
|---|---|---|
| precision > 6 timestamps and day intervals | `Q7002` | Microsecond values cannot hold them losslessly. |
| `map`, `list` of a list, user-defined types | `Q7002` | No equivalent type in 1.0. |
| multiple grouping sets, `ExpandRel` | `Q7001` | Grouping sets are not in 1.0. |
| `ExtensionLeaf/Single/MultiRel`, `ExchangeRel`, `DdlRel`, local files | `Q7001` | Opaque, distributed or DDL: outside the tree. |
| functions outside the mapping table | `Q7003` | No silent approximation of a function's semantics. |
| `unique` set predicate | `Q7001` | No tree equivalent in 1.0. |

Tagged unions, `bag`-typed nested relations, upsert and `Action` have no Substrait form; they are
reachable only through a tree.

## 15. Text form and EXPLAIN

`EXPLAIN` (§5 rule 6) returns the validated tree in the text form below, the physical plan and the shape
digest; §15.1 gives the plan's text and how a client prints the whole. The text form is also how this spec writes examples. A server SHOULD provide a parser for it
(tests are written in it); the binary encoding stays the only input format a client is required to
produce.

```
node    = "(" kind field* ")"
field   = ":" fname value
value   = node | "[" item* "]" | binder "." column | "$" index | literal | name | type
literal = "'" text-form "'::" type
item    = value | name ":" value
```

A `Col(b, c)` prints as `b.c`; a `Param(i)` as `$i`; a `Literal` as its §3.5 text form quoted, with
`'` doubled inside, then `::` and its type (`'3'::int64`); a pair list as `[name: value …]`; `SortKey` as
`(asc|desc expr nulls_first|nulls_last)`, followed by ` collation: 'name'::text` before the `)` when it
names one; types as `int64`, `text?`, `{a: int64}`, `bag<…>`,
`list<…>`, `union<T: {…}, …>`, and a named type reference (§12.3 kind 32) as its qualified name,
`app.status`. A field holding its default is omitted.

A node's `kind` is its name from §6 or §7 in snake case (`scan`, `param_scan`, `set_op`, `cte_ref`, `null`,
`variant`), and its fields are named and ordered as those tables list them, the binder field as `as`; a reader
matches fields by name. A field's default is its empty value: an absent option, `false`, an empty list, or an
enumeration's first value as the spec lists them (`inner`, `cross`, `union`, `strict`, `rows`,
`unbounded_preceding`, `none`); every other enumeration value prints as its name (`mark`, `try`, `current`). A
`Call` prints as `(call f arg …)`, its arguments positional. An `AggCall` or `WinCall` prints as `(f arg …)`
followed by its other fields (`(count)`, `(sum x.a :distinct true)`, `(row_number :partition [x.k])`). The other
auxiliary records print as nodes named after them: `(if_arm :cond … :value …)`, `(match_arm :tag … :binder …
:expr …)`, `(cte_def :name … :columns […] :rel …)`, `(frame :unit … :start … :end … :exclude …)`, `(bound :kind …
:offset …)`. A `ParamScan`'s `param` prints as `$i`, like a `Param`. A list of lists (`Values.rows`) nests
brackets: `[['1'::int64] ['2'::int64]]`.

### 15.1 The plan and its text rendering

Each `plan` row of an `EXPLAIN` result names an operator (`op`, `HashJoin`, `IndexScan`, …) and gives its
arguments as `detail`, exactly the text a rendering prints after the name:

1. A detail is a run of words separated by single spaces, possibly none: a bare word for a flag or a kind
   (`inner`, `distinct`), `name=value` for an argument, an expression in the text form above
   (`predicate=(call gt t.c '10'::int64)`), and a list as `[a, b]`, its elements separated by `, ` (`cols=[id, b]`,
   `keys=[(asc t.b nulls_last)]`). An argument holding its default (an absent option, an empty list or name) is
   left out. A table is its qualified name, or `oid:n` when the catalog no longer has it.
2. The rows are in pre-order: a row's `id` is its position, `parent` its parent's `id` (null at the root), and
   `depth` its distance from the root. The root of an explained DML statement is the statement itself
   (`Insert`, `Update`, `Delete`), its detail the target table and its arguments, over the operators that
   produce its rows.

The **text rendering** is what a shell prints for an `EXPLAIN` result and what tests compare. Every line ends in
a line break and has no trailing blanks:

3. Each plan row is one line: two spaces per `depth`, `op`, and, when `detail` is not empty, a space and
   `detail`. After it come the row's figures, space-separated, each left out when its field is null:
   `rows=n` (`est_rows` rounded half away from zero, digits grouped by threes with commas: `9,980`),
   `cost=c` (`est_cost` in thousands with at most three significant figures — two decimals under 1, one
   under 100, none above — suffixed `k`, and `M`, `G`, `T` past each thousand: `0.31k`, `41.2k`, `1.5M`);
   then, from `actual`, `actual=n` (its `rows`, grouped), `batches=n` and `loops=n` (grouped), `q=x`
   (`q_error` to two decimals) and `time=nus` (`time_us`, grouped). Under `VERBOSE` these are followed by
   `confidence=c` and `counters=[name=est/actual, …]` (each counter's estimate as a row count, its actual
   grouped; `name=actual` alone when its estimate is null). The figures of every line that has any
   start in one column: two spaces past the widest such line's operator and detail, measured in terminal
   columns. A line without figures ends at its detail.
4. A plain `EXPLAIN` renders the plan lines, then one `note: text` line per note. Under `VERBOSE` a line
   `tree: <the tree field>` comes first and a line `digest: <hex>` (the shape digest, two lowercase hex digits
   an octet) follows the plan, before the notes. A label whose text is empty prints as `label:` alone.

```
Filter predicate=(call gt t.c '10'::int64)     rows=12 cost=0.31k
  TableScan app.t access=full cols=[id, b, c]  rows=1,000 cost=5.1k
```

## 16. Worked examples

### 16.1 Users, their 3 newest posts with comments, and a post count

GraphQL:

```graphql
query { users(first: 50, orderBy: {id: ASC}) {
  id name postCount
  posts(first: 3, orderBy: {createdAt: DESC}) { id title comments { id body } } } }
```

Parameters: `$0: int64` = 50, `$1: int64` = 3. Every column is `NOT NULL`.

```
(query :rel
 (project :as r
  :input (limit :count $0
           :input (sort :keys [(asc u.id nulls_last)]
                    :input (scan :table app.users :as u)))
  :items [
   id: u.id
   name: u.name
   post_count: (scalar :rel
     (aggregate :as pc
       :input (filter :input (scan :table app.posts :as p1)
                      :predicate (call eq p1.author_id u.id))
       :aggs [n: (count)]))
   posts: (relation :rel
     (project :as pp
       :input (limit :count $1
                :input (sort :keys [(desc p.created_at nulls_last) (desc p.id nulls_last)]
                         :input (filter :input (scan :table app.posts :as p)
                                        :predicate (call eq p.author_id u.id))))
       :items [
        id: p.id
        title: p.title
        comments: (relation :rel
          (project :as cc
            :input (filter :input (scan :table app.comments :as c)
                           :predicate (call eq c.post_id p.id))
            :items [id: c.id body: c.body]))]))]))
```

Result type:

```
list<{id: int64, name: text, post_count: int64,
      posts: list<{id: int64, title: text, comments: bag<{id: int64, body: text}>}>}>
```

`post_count` is `int64`, not `int64?`, because a keyless `Aggregate` is cardinality-one (§7.10). The
second sort key makes the per-user order total, so the result is deterministic. `comments` is a bag
because nothing ordered it.

*Informative — what the unnester produces.* `U` = the 50 users. `P` = `posts` semi-joined to `U` on
`author_id`, with window columns `rn = row_number()` and `cnt = count()` partitioned by `author_id`
and ordered by `(created_at desc, id desc)`, filtered to `rn ≤ $1`. `C` = `comments` semi-joined to `P`
on `post_id`. Then `Nest C` into `P` by `post_id`, `Nest P` into `U` by `author_id` with a left join,
and `post_count` = `cnt` or 0 for a user with no posts (Neumann–Kemper's treatment of the COUNT bug).
Three scans, three batched joins, no per-user work.

### 16.2 A list of union elements

GraphQL `search(text: $q, first: 10)` returns `[SearchResult]`, where `SearchResult = Post | Photo`
and both implement an interface with `id` and `createdAt`.

```
SR = union<Post: {id: int64, created_at: timestamptz, title: text},
           Photo: {id: int64, created_at: timestamptz, url: text}>
```

Parameters: `$0: text`, `$1: int64` = 10.

```
(query :rel
 (limit :count $1
  :input (sort :keys [(desc s.created_at nulls_last) (asc s.id nulls_last)]
   :input (setop :op union :all true :as s
    :inputs [
     (tag :as t1 :type SR :tag Post
       :input (project :as a
                :input (filter :input (scan :table app.posts :as p)
                               :predicate (call contains p.title $0))
                :items [id: p.id created_at: p.created_at title: p.title]))
     (tag :as t2 :type SR :tag Photo
       :input (project :as b
                :input (filter :input (scan :table app.photos :as f)
                               :predicate (call contains f.caption $0))
                :items [id: f.id created_at: f.created_at url: f.url]))]))))
```

Result type `list<SR>`. `s.created_at` and `s.id` are SR's shared columns (§2.4), so the sort needs no
`Match`. A projection that reads variant fields must match:

```
(project :as out :input … :items [
  id: s.id
  label: (match :expr (row s) :arms [(Post x x.title) (Photo y y.url)])])
```

Dropping the `Photo` arm is refused with `Q3009`, `details.missing_tags = "Photo"`.

### 16.3 Upsert with returning

SQL intent: add `$1` to counter `$0`, creating it if absent, and report what happened.

Parameters: `$0: text`, `$1: int64`. Table `app.counters(key text primary key, n int64 not null)`.

```
(insert :table app.counters :as t :old o
  :columns [key n]
  :source (values :as v :columns [key: text n: int64] :rows [[$0 $1]])
  :on_conflict (on_conflict :target (columns [key]) :excluded x
                 :action (update :set [n: (call add t.n x.n)]))
  :returning [key: t.key n: t.n previous: o.n action: (action)])
```

Result type `bag<{key: text, n: int64, previous: int64?, action: union<inserted: {}, updated: {},
deleted: {}>}>`. First run with (`"hits"`, 1): one row `{hits, 1, null, inserted}`. Second run with
(`"hits"`, 5): `{hits, 6, 1, updated}`. Binding `$1` to null is `Q4005`. Declaring `$1: int64?`,
and the `Values` column `n: int64?` that carries it, makes the source column `n` nullable into a
`NOT NULL` column and is refused with `Q3005` (§9.2 rule 1); with the `Values` column left `int64`,
the nullable parameter is refused where it meets that column, with `Q3001` (§6.2).

## 17. Open questions

The questions this section listed have been answered; the answers, and what to revert for each, are in
`docs/decisions.md` (Q1–Q12). One remains:

1. **`int128`.** Decision Q2 lists the integer types as `int8…int64` and `uint8…uint64`, without
   `int128`. This spec keeps `int128` (§2.1), because `sum` over `int64` (§6.7) and the `uint64`
   coercion (§4.1) rely on it. Should it stay a user-visible type?
