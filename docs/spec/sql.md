# TernDB SQL

**Status:** normative, draft. **Dialect version:** 0.0.1. **Produces:** tree schema 1.1.

This document defines TernDB's own SQL dialect: its lexical structure, the grammar of the statements it has, and for
each construct the query tree (`query-tree.md`, [QT]) or DDL tree (`ddl.md`, [DDL]) it produces. SQL is a **front
end**: it has no meaning beyond the tree it produces ([QT] §1 rule 3), and the native protocol never carries SQL
text ([WIRE] §0 rule 4). The front end is a library that runs in the client (the shell, a driver, later the
Postgres-wire layer); `docs/design/sql.md` documents its API.

The key words MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are used as in RFC 2119. Every MUST is meant to be
checkable by a test that translates SQL text and compares the tree, or the error code and position, with the one
this document gives. *Rationale* text explains a choice and is not a rule. Where nothing here argues otherwise the
dialect follows standard SQL, and PostgreSQL where the standard leaves a choice; where it departs from PostgreSQL it
says so.

## 1. Model

1. **Input.** A **script** is UTF-8 text holding zero or more statements separated by `;`. Translation turns each
   statement into one **action**: a tree envelope ([QT] §5) to execute, or a transaction request ([WIRE] §5) for
   the transaction statements of §6. The first error in a script, lexical, syntactic or of translation, is the
   result of the whole script, and no action is produced.
2. **Positions.** Every error carries the byte offset in the script of the token it is about, and the 1-based line
   and column of that offset, the column counted in characters (Unicode scalar values). Every action carries the
   byte range of its statement, without the `;`.
3. **Names.** A tree names every table by `(schema, name)` ([QT] §8.1). An unqualified name is in the **default
   schema**, which the caller gives and which is `public` when it gives none. Names are case-sensitive in the tree;
   SQL folds unquoted identifiers (§2.2).
4. **Columns of tables.** A tree resolves table and column names at validation, so translation needs no catalog
   to produce a tree. It does need a table's **column list** (names and types, and the primary key) for what SQL
   leaves to the database and a tree spells out: which source an unqualified column belongs to when there are
   several (§5.2), what `*` stands for beside other items or over several tables (§5.4), the columns of an
   `INSERT` without a column list (§3.2), the conflict target and referenced columns that default to a primary key
   (§3.2, §3.5), the type a constant takes from a column (§5.9), and the nullability a retyped column keeps
   (§3.6). The caller supplies column lists through a **resolver**. A table the resolver does not know is
   **opaque**: statements naming it are still translated, and only a construct that needs its columns is refused,
   with `Q8010`.
5. **Scripts change what is known.** A `CREATE TABLE`, `ALTER TABLE` or `DROP TABLE` earlier in the same script
   replaces what the resolver says of that table for the statements after it: the created or altered columns, or,
   after a drop, an opaque table. A rename makes the old name opaque.
6. **Binders.** Every binder a statement's tree introduces is unique in the statement ([QT] §8.2 rule 2). The
   binder of a table or subquery is its alias, else its name; a name already used in the statement is suffixed
   `_2`, `_3`, …. Nodes the translation adds take the binders `select`, `group`, `values`, `one`, `excluded` and
   `subquery`, suffixed the same way. Binders are invisible in results ([QT] §10.2 renames them for the shape).
7. **Spans.** The envelope's `spans` is absent in this version; errors from validation name tree paths.
8. **Depth.** A statement's expressions and queries nest at most 256 levels, the tree's own limit ([QT] §12,
   `Q1006`): each expression, query, `NOT` and unary minus is a level, and each operator of a chain of one
   left-associative operator (`a + b + c`, `a AND b AND c`, `x::T::U`, `UNION`, `JOIN`) one more. Deeper text is
   refused with `Q1006`, at the token that passes the limit, before it is translated.
   *Rationale: the server refuses a deeper tree anyway, and refusing it while reading keeps the front end's own
   recursion bounded, so no input can exhaust its stack.*

## 2. Lexical structure

### 2.1 Whitespace and comments

1. Space, tab, line feed, carriage return and form feed are whitespace. Whitespace separates tokens.
2. `--` starts a comment that ends at the end of the line. `/*` starts a comment that ends at the matching `*/`;
   block comments **nest**. An unterminated block comment is `Q8002`, at its `/*`. Comments are whitespace,
   except that they do not continue a string (§2.4 rule 3).

### 2.2 Identifiers and keywords

1. An unquoted identifier starts with an ASCII letter, `_` or any non-ASCII character, and continues with those,
   ASCII digits and `$`. It is **folded to lower case**, ASCII letters only: `Users`, `USERS` and `users` are one
   name, and `ÉTÉ` is `ÉtÉ`.
2. A quoted identifier is `"…"`, with `""` standing for one `"`. It is kept exactly, may hold any character, and is
   never a keyword. An empty one is `Q8003`; an unterminated one is `Q8002`, at its opening quote.
3. A **keyword** is an unquoted identifier spelled as one. **Reserved** words are identifiers only when quoted:
   `all and any as asc between both case cast check collate constraint create cross current_date current_time
   current_timestamp default desc distinct do else end except exists false fetch for foreign from full group having
   ilike in inner intersect into is join lateral left like limit localtime localtimestamp natural not null offset on
   only or order outer over primary references returning
   right select similar some table then true union unique using values when where window with`. Every other
   keyword (`key`, `set`, `index`, `first`, `date`, …) is also a name wherever a name is expected. A reserved word
   where a name is expected is `Q8001`.
   *Rationale: folding to lower case matches PostgreSQL, which most SQL TernDB users will have written; only
   ASCII folds, as in PostgreSQL's UTF-8 databases, so folding needs no Unicode tables and never depends on a
   locale.*

### 2.3 Operators and punctuation

The tokens are `( ) , ; . + - * / % = < > <= >= <> != || :: [ ] : @> <@ << <<= >> >>= && & | # ~`, each taking
its longest spelling (`a<<<b` is `a << < b`); `!=` is `<>`. Any other character outside a string, identifier or
comment (`^ ! ? { } ` and the like, and a lone `@`) is `Q8003`.

### 2.4 String constants

1. `'…'` is a string constant, with `''` standing for one `'`. A backslash is an ordinary character.
2. `E'…'` (or `e'…'`, the `E` not part of a longer identifier) also decodes backslash escapes: `\n \t \r \b \f \\
   \' \"`, `\uXXXX` and `\UXXXXXXXX` (hexadecimal, a Unicode scalar value). Any other escape, a `\u` with too few
   hexadecimal digits, and a surrogate or a value past U+10FFFF are `Q8003`, at the backslash.
3. Two string constants separated only by whitespace that includes a line feed are one constant (standard SQL).
4. An unterminated string is `Q8002`, at the quote (or `E`) that opened it.

### 2.5 Typed constants

`type 'text'`, a type name of §4 followed by a string constant, is a constant of that type read from its text form
([QT] §3.5): `DATE '2024-02-29'`, `TIMESTAMP '2024-01-01 09:00:00'`, `INTERVAL 'P1D'`, `UUID '…'`. The text forms are the tree's, not
PostgreSQL's: an unqualified interval is written `P1D`, not `1 day`. It is
`Literal(type, value)`. A text that is not a value of the type is `Q8004`, at the type name. These follow ISO/IEC
9075-2 §5.3 `<literal>`:

1. A `TIME` or `TIMESTAMP` literal whose text ends in an offset (`±HH:MM`) or `Z` is `WITH TIME ZONE`:
   `TIMESTAMP '2024-01-01T00:00:00Z'` is a `timestamptz`, `TIMESTAMP '2024-01-01 00:00:00'` a `timestamp`. Its
   precision is the number of fraction digits written (`TIME '10:00:00.25'` is a `time(2)`), unless the type
   name gives one (`TIME(0) '10:00:00.5'` is a `time(0)`, rounded to `10:00:01`). `WITH` or `WITHOUT TIME ZONE`,
   when written, decides the zone instead of the text. `TIMESTAMPTZ`, `TIMETZ` and `DATETIME` constants are of
   the type they name, precision 6 when none is written; so a printed constant of `time` or `timestamp`
   (precision 6) that writes fewer digits names its precision, `time(6) '10:00:00'`.
2. `INTERVAL 'text' qualifier` reads ISO's interval string for the qualifier ([QT] §2.12): `'[-]Y-M'` for `YEAR
   TO MONTH`, `'[-]D H:M:S.F'` for `DAY TO SECOND`, the fields the qualifier names and no others, the leading one
   at most its precision's digits (`INTERVAL '100' DAY(3)`). The qualifier's leading precision defaults to 9.
   A non-leading field stays below its limit (12 months, 24 hours, 60 minutes, 60 seconds) and has exactly two
   digits when it is a clock field. Only `SECOND` takes a fraction: up to 9 digits, rounded half away from zero
   to the qualifier's fraction precision (`INTERVAL '1.25' SECOND(9, 1)` is 1.3 s). A sign may lead the string
   (`'-1-2'`) and, as ISO's `<interval literal>` allows, stand before it (`INTERVAL -'1-2' YEAR TO MONTH`),
   where `-` negates the string's value (`INTERVAL -'-1-2' YEAR TO MONTH` is 1 year 2 months); a sign before
   an unqualified `INTERVAL` string is `Q8004`. `'- 1-2'`, `'--1-2'` and `'1--2'` are `Q8004`, and so is a value
   past the type's range ([QT] §2.12 rule 1).
3. `X'…'` (an even number of hexadecimal digits in either case, white space between pairs allowed) is a `bytes`
   constant, as ISO reads it (PostgreSQL reads it as a bit string); an odd count, white space inside a pair or any
   other character is `Q8003`. `B'…'` (or `b'…'`) is a `varbit` constant: only the digits `0` and `1`, no white
   space (any other character is `Q8003`), and `B''` is the empty bit string ([QT] §2.18 rule 3).
4. `N'…'` is a national character constant, the same as `'…'`. `U&'…'` reads `\XXXX` and `\+XXXXXX` escapes
   (Unicode scalar values) and `\\`; `UESCAPE 'c'` names another escape character. A bad escape is `Q8003`.
5. `ARRAY[e, …]` is `array_of(e, …)`, its elements typed as `CASE` results are (§5.9 rule 2); `ARRAY[]` needs a
   cast (`CAST(ARRAY[] AS int[])`, `ARRAY[]::int[]`; `Q3002` without one), and `ARRAY[NULL]` a typed `NULL`
   (`Q8007`). An element written `[…]` is a nested `ARRAY[…]`, so `ARRAY[[1, 2], [3]]` is an array of arrays.
   `ARRAY(query)` is `array_from(Relation(rel))` ([QT] §2.13 rule 2): the rows' one column, in the query's order;
   a query of more than one column is `Q5009`. A string where an array type is the context (§5.9 rule 1), or cast
   to one, is the array's text form ([QT] §2.13 rule 4), read as `Cast(text, T, strict)`, since the tree has no
   array literal; a text that is not one is `Q8004`. `MULTISET[e, …]` is a `bag` of its items (decision Q264): `Scalar` of a keyless `Aggregate` collecting the
   column `value` of one single-row `Project` per item, under `union all` when there are several, so the items
   take their common type; it is never null. `MULTISET[]` needs a cast to a multiset type (`Q3002` without
   one), and is then a `bag` built from a `Values` of no rows of the cast's element type. `ROW(e, …)` is a `Record` with fields `f1`, `f2`, ….
   A string where a row type is the context, or cast to one, is likewise the record's text form ([QT] §2.15 rule 3)
   read as `Cast(text, T, strict)`, and a constant text that is not one is `Q8004` at translation; a cast of a
   text that is not a constant is checked when it runs, `R0006`.

### 2.6 Numbers

1. A number is `digits[.[digits]][e[±]digits]` or `.digits[e[±]digits]`: `1`, `1.`, `.5`, `1.5`, `1e10`, `2.5E-3`.
   A sign is an operator. An exponent without digits, and a letter, digit, `_`, `$` or `.` straight after a
   number, are `Q8003`.
2. Without context (§5.9) a number's type is:
   - an integer (digits only) is `int32` when it fits, else `int64`, else `decimal(p, 0)` with `p` its digits;
   - a number with a point and no exponent is `decimal(p, s)`, `s` the digits after the point and `p` the
     significant digits (leading zeros dropped), at least `s` and at least 1: `1.50` is `decimal(3, 2)`, `.5` is
     `decimal(1, 1)`, `1.` is `decimal(1, 0)`;
   - a number with an exponent is `float64`;
   - a number without an exponent and with more than 38 digits is `numeric`, its display scale the digits after
     the point it writes ([QT] §2.10 rule 1): `0.000000000000000000000000000000000000001` is a `numeric` of scale 39.
   A number past `numeric`'s digit limits, and a `float64` out of range, are `Q8004`. A negated number (`-5`) is one constant, so
   `-2147483648` is an `int32`.
   *Rationale: TernDB has exact decimals, so a point means exact, as standard SQL's exact numeric literal; only
   an exponent makes an approximate one.*

### 2.7 Parameters

`$n`, `1 ≤ n ≤ 100000000`, is parameter `n − 1` of the envelope ([QT] §7.3, §10.1). `$0`, a larger `n`, a `$`
without digits (dollar quoting is not supported) and digits followed by a letter are `Q8003`. A parameter's type is never inferred by the server
([QT] §4), so the front end decides it: from a cast written on it (`$1::int64`, which is the parameter itself, not
a `Cast`), from the column it is assigned to (its exact type, nullability included), or from the column it is
compared with (that column's type without nullability) (§5.9). A parameter whose type nothing gives, and one given
two different types, are `Q8007`. Every `$1 … $n` up to the highest written MUST be used.

### 2.8 Statements and complete input

1. Statements are separated by `;`. Empty statements are skipped.
2. Text is **complete**, for a shell reading a statement line by line, when its last token outside strings,
   quoted identifiers and comments is `;`, followed by nothing or only whitespace and comments. Text ending inside
   an unterminated string, quoted identifier or block comment is not complete. A lexical error of another kind
   does not make text incomplete, so that the shell sends it and reports the error.

## 3. Statements

The grammar is given in a compact EBNF: `[x]` optional, `{x}` zero or more, `a | b` alternatives, keywords in
upper case (any case is accepted), `name` an identifier of §2.2, `qname` = `[name .] name`.

### 3.1 Script

```
script    = [statement] { ";" [statement] }
statement = query | insert | update | delete | create_table | drop | alter_table | create_index
          | create_schema | create_view | create_type | alter_type | explain | transaction
```

A `query` statement is `Query { rel }` ([QT] §5) with `rel` per §5.

### 3.2 INSERT

```
insert   = INSERT INTO qname [AS name] [ "(" name {"," name} ")" ] ( query | DEFAULT VALUES )
           [ ON CONFLICT [ "(" name {"," name} ")" | ON CONSTRAINT name ]
             DO ( NOTHING | UPDATE SET set {"," set} [WHERE expr] ) ]
           [ RETURNING item {"," item} ]
set      = name "=" expr
```

1. It is `Insert { table, as, old: absent, columns, source, on_conflict, returning }` ([QT] §9.2). `as` is the alias
   or the table name (§1 rule 6).
2. `columns` is the column list, or every column of the table in order when there is none (§1 rule 4; `Q8010` for
   an opaque table). `DEFAULT VALUES` is `columns = []` and `source = Values(values, [], [[]])`, one row of no
   columns, so every column takes its default.
3. A `VALUES` source with no `ORDER BY`/`LIMIT` is `Values(values, [(c, T)…], rows)` with one column per target,
   `T` the target column's type, made nullable (`T?`) when a value in that column is `NULL`, and each constant
   typed as `T` (§5.9, as an assignment). So a `NULL` into a `NOT NULL` column is refused as a nullable source
   column, `Q3005` ([QT] §9.2 rule 1). With an opaque table it is
   the `VALUES` query of §5.3, its columns named after the targets. A row with another number of values than
   targets is `Q8012`; `DEFAULT` as a value is `Q8005`.
4. Any other source is the query of §5, with the targets' types handed to it as assignments (§5.9 rule 1)
   where the table is known: each item of its select list that is a constant (§5.9), counted after `*` is
   expanded, is typed as the target in its position, and so is each column of a `VALUES` list whose values are
   all constants, made nullable when one is `NULL`. This holds in each input of a set operation and in the body
   of a `WITH`, not in a CTE, a derived table or a subquery, which are queries of their own. So `INSERT INTO t
   (small) SELECT 1` writes an `int16`, `SELECT NULL` a `Null(T)` (`Q3005` into a `NOT NULL` column, as in rule 3),
   and a constant that is not a value of its target is `Q8004`. An item with no target, or an item that is not a
   constant, keeps its own type, and validation refuses a type the target does not take (`Q3001`).
   *Rationale: PostgreSQL types an untyped constant by the column it is inserted into; the user chose this
   reading on 2026-11-19 (Q74).*
5. `ON CONFLICT` is `OnConflict { target, excluded, action }` ([QT] §9.3): the column list, `Constraint(name)`, or,
   when neither is written, the primary key's columns (`Q8010` when not known). `excluded` is the binder
   `excluded`, which `excluded.c` names; `DO NOTHING` is `nothing`, `DO UPDATE SET … [WHERE …]` is `update { set,
   where }`, each value an assignment to its column (§5.9).
6. `RETURNING` items are named as select-list items (§5.4) and see the target. `*` is every column of the target,
   in order (`Q8010` for an opaque table).

### 3.3 UPDATE and DELETE

```
update = UPDATE qname [[AS] name] SET set {"," set} [FROM from {"," from}] [WHERE expr] [RETURNING item {"," item}]
delete = DELETE FROM qname [[AS] name] [USING from {"," from}] [WHERE expr] [RETURNING item {"," item}]
set    = name ( {"." name} | {"[" expr "]"} ) "=" expr
```

1. `UPDATE` is `Update { table, as, old: absent, from, filter, set, returning }` and `DELETE` is `Delete { table, as,
   old: absent, using, filter, returning }` ([QT] §9.4). `from`/`using` is the `FROM` list of §5.1 (comma items
   cross-joined); `filter` is the `WHERE`; each `SET` value is an assignment to its column (§5.9).
2. A `SET` target names a column of the table (`Q2003` when the table is known and has none). `SET c = DEFAULT`
   and assigning a parenthesised row of columns are `Q8005`. `SET c.f = v` assigns one field of a composite
   column (§3.8a rule 8).
3. The `FROM`/`USING` items and the target are one scope; a `FROM` item named as the target is `Q2004`.
4. **Subscripted assignment** (Q237). `SET c[k₁]…[kₙ] = v` assigns `element_assign(c, v, k₁, …, kₙ)` to `c`
   ([QT] §2.16 rule 5.7 for a `jsonb` column, §2.13 rule 6 for an array), `c` read from the target row, so
   `UPDATE t SET j['a']['b'] = '1'` creates the path in `j` and `SET a[3] = 0` sets one element of an array.
   Beside a `jsonb` column `v` is read as `jsonb` and a `NULL` or parameter subscript as `text`; beside an
   array `v` takes the element type at depth `n` and a `NULL` subscript is `int64`. Several subscripted
   assignments of one column apply in turn, left to right, each to the value the last gave, as in
   PostgreSQL; a column assigned whole and assigned again, whole or through subscripts, is `Q8001`, as
   PostgreSQL's *multiple assignments to same column*. A slice target `c[i:j]` is `Q3002` on `jsonb` (as in
   PostgreSQL) and `Q8005` on an array. The same holds in `ON CONFLICT … DO UPDATE SET` (§3.2).

### 3.4 CREATE TABLE

```
create_table = CREATE TABLE [IF NOT EXISTS] qname "(" element {"," element} ")"
element      = column | table_constraint
column       = name ( type | SMALLSERIAL | SERIAL | BIGSERIAL ) { column_constraint }
column_constraint
             = [CONSTRAINT name] ( NOT NULL | NULL | DEFAULT bexpr | PRIMARY KEY | UNIQUE | CHECK "(" expr ")"
             | REFERENCES qname ["(" name {"," name} ")"] {fk_option}
             | GENERATED ALWAYS AS "(" expr ")" STORED | GENERATED ( ALWAYS | BY DEFAULT ) AS IDENTITY )
table_constraint
             = [CONSTRAINT name] ( PRIMARY KEY names | UNIQUE names | CHECK "(" expr ")"
             | FOREIGN KEY names REFERENCES qname [names] {fk_option} )
fk_option    = ON DELETE action | ON UPDATE action | DEFERRABLE [INITIALLY (DEFERRED | IMMEDIATE)]
             | NOT DEFERRABLE | MATCH SIMPLE
action       = NO ACTION | RESTRICT | CASCADE | SET NULL | SET DEFAULT
```

1. It is `CreateTable { table, columns, primary_key, constraints, if_not_exists }` ([DDL] §3.2).
2. A column's type is `T` when it is `NOT NULL` or in the primary key, and `T?` otherwise ([QT] §2.2 rule 3).
   Writing both `NULL` and `NOT NULL`, or two `DEFAULT`s, or a column twice, or two primary keys, is `Q8013`.
3. `DEFAULT` is the column's `default`: a definition expression seeing no column ([DDL] §2.7 rule 1), its constants
   typed as the column (§5.9). `bexpr` is an expression without a top-level `AND`, `OR`, `NOT` or `IS`, so `DEFAULT 0 NOT NULL` reads as a default and a constraint; parenthesise anything else.
4. `GENERATED ALWAYS AS (e) STORED` is `generated`; `GENERATED ALWAYS AS IDENTITY` and `… BY DEFAULT AS IDENTITY`
   are `identity` `always` and `by_default`, `sequence` absent (defaulted, [DDL] §3.3 rule 1). An identity column is
   `NOT NULL` whether or not that is written ([DDL] §2.7 rule 3), so writing `NULL` on one is `Q8013`. `SMALLSERIAL`,
   `SERIAL` and `BIGSERIAL` are `int16`, `int32` and `int64` `NOT NULL GENERATED BY DEFAULT AS IDENTITY`. Identity
   options in parentheses are `Q8005`.
5. `PRIMARY KEY` (of a column, or of the table) is `primary_key`; it is always named `<table>_pkey` ([DDL] §2.4
   rule 3), so a `CONSTRAINT name` on it is `Q8005`.
6. `UNIQUE`, `CHECK` and `REFERENCES`/`FOREIGN KEY` are `ConstraintDef`s, in the order written. One without a
   `CONSTRAINT name` is named as PostgreSQL names it: `<table>_<columns>_key` (columns joined by `_`),
   `<table>_check`, `<table>_<columns>_fkey`, a later one that would repeat a name taking the suffix `1`, `2`, ….
   A column-level constraint's columns are that column.
7. `CHECK`, `GENERATED` and index expressions are definition expressions ([DDL] §2.12): the row's columns are read
   as `Col(row, c)`, written `c` or `<table>.c`.
8. `REFERENCES t` without columns references `t`'s primary key (`Q8010` when not known; a table referencing itself
   uses its own). `ON DELETE`/`ON UPDATE` default to `no_action`; `DEFERRABLE INITIALLY DEFERRED` is `deferred`;
   any other `MATCH` than `SIMPLE` is `Q8005`.

### 3.5 DROP, CREATE INDEX, CREATE SCHEMA, CREATE VIEW

```
drop          = DROP ( TABLE | VIEW | SCHEMA | INDEX | TYPE | DOMAIN ) [IF EXISTS] qname [CASCADE | RESTRICT]
create_index  = CREATE [UNIQUE] INDEX [IF NOT EXISTS] name ON qname "(" key {"," key} ")" [WHERE expr]
key           = ( name | "(" expr ")" ) [ASC | DESC]
create_schema = CREATE SCHEMA [IF NOT EXISTS] name
create_view   = CREATE [OR REPLACE] VIEW qname AS query
```

1. `DropTable { table, if_exists, cascade }`, `DropView`, `DropNamespace { name, … }`, `DropIndex { index,
   if_exists, cascade }` and `DropType { type_name, if_exists, cascade }` ([DDL] §3.2), which `DROP DOMAIN` is too
   (§3.9 rule 4). `CASCADE` sets `cascade`; `RESTRICT`, the default, leaves it false. A list of names is `Q8005`.
   `DROP TYPE` drops an enum and a composite type alike; one still in use is the catalog's `Q6007`, and `CASCADE`
   drops the uses that can be dropped without dropping a column ([DDL] §2.8 rule 6). `DROP INDEX … CASCADE` drops
   nothing more than `RESTRICT` does, and an index backing a constraint is `Q6007` with either ([DDL] §2.13
   rule 5).
2. `CreateIndex { name, def: { table, unique, keys, predicate }, if_not_exists }`: a column key is `column`, a
   parenthesised one `expr` (§3.4 rule 7); `NULLS FIRST`/`LAST` is `Q8005` (an index orders nulls itself, [DDL]
   §2.5 rule 1), and so is `CONCURRENTLY`. An index needs a name.
3. `CreateNamespace { name, if_not_exists }`; `CreateView { view, query, replace }`, the query per §5. A view
   column list is `Q8005`.

### 3.6 ALTER TABLE

```
alter_table = ALTER TABLE qname action {"," action}
action      = ADD [COLUMN] column | ADD table_constraint [NOT VALID]
            | DROP [COLUMN] name [CASCADE | RESTRICT] | DROP CONSTRAINT [IF EXISTS] name [RESTRICT]
            | RENAME [COLUMN] name TO name | RENAME CONSTRAINT name TO name | RENAME TO name
            | ALTER [COLUMN] name ( [SET DATA] TYPE type [COLLATE name] [USING expr] | SET DEFAULT bexpr | DROP DEFAULT
                                  | SET NOT NULL | DROP NOT NULL )
            | VALIDATE CONSTRAINT name
```

It is `AlterTable { table, actions }` with one `AlterAction` per action, in order ([DDL] §3.3):

| SQL | AlterAction |
|---|---|
| `ADD COLUMN c …` | `add_column` (the `ColumnDef` of §3.4), then an `add_constraint` for each of its `UNIQUE`, `CHECK` and `REFERENCES` |
| `ADD PRIMARY KEY (…)` | `set_primary_key` |
| `ADD` other constraint `[NOT VALID]` | `add_constraint { def, defer_validation }`, `defer_validation` set by `NOT VALID` |
| `DROP COLUMN c [CASCADE]` | `drop_column { c, cascade }` |
| `DROP CONSTRAINT [IF EXISTS] n` | `drop_constraint { n, if_exists }` |
| `RENAME COLUMN a TO b`, `RENAME CONSTRAINT a TO b`, `RENAME TO t` | `rename_column`, `rename_constraint`, `rename_table` |
| `ALTER c TYPE T [COLLATE x] [USING e]` | `retype_column { c, T or T?, e, x }`, keeping the column's nullability (`Q8010` when its type is not known); `e` a definition expression typed as the new type; `x` the column's collation from then on (`ucs_basic` written for binary order, absent keeping the column's; `Q3021` for an unknown name), which the statements after it in the script see as the column's (DDL §3.3 rule 6) |
| `ALTER c SET DEFAULT e`, `DROP DEFAULT` | `set_default { c, e }`, `set_default { c, absent }` |
| `ALTER c SET NOT NULL`, `DROP NOT NULL` | `set_nullable { c, false }`, `set_nullable { c, true }` |
| `VALIDATE CONSTRAINT n` | `validate_constraint` |

`ADD COLUMN … PRIMARY KEY`, `ADD COLUMN IF NOT EXISTS`, `DROP COLUMN IF EXISTS`, `DROP CONSTRAINT … CASCADE`
and `ALTER TABLE IF EXISTS` are `Q8005`.

### 3.7 EXPLAIN

```
explain = EXPLAIN [ANALYZE] [VERBOSE] (query | insert | update | delete)
```

1. → `Explain { statement, analyze, verbose }` ([QT] §5 rule 6), `statement` the translation of the statement
   written, `analyze` and `verbose` whether those words are. Its parameters are the explained statement's.
2. The words come in this order, each at most once; `ANALYZE` after `VERBOSE`, a word twice, or `EXPLAIN`
   with no statement is `Q8001`. A parenthesised option list (`EXPLAIN (ANALYZE, TIMING) …`) is `Q8005`.
3. Any other statement after the words — `EXPLAIN` itself, DDL, a transaction statement — is `Q5002` at that
   statement, the code validation gives the same tree ([QT] §5 rule 6).
4. A client prints the result with the text rendering of [QT] §15.1.

### 3.8 CREATE TYPE and ALTER TYPE (enums)

```
create_type = CREATE TYPE qname AS ENUM "(" [string {"," string}] ")"
alter_type  = ALTER TYPE qname ( ADD VALUE [IF NOT EXISTS] string [(BEFORE | AFTER) string]
                               | RENAME VALUE string TO string | RENAME TO name )
```

1. `CREATE TYPE e AS ENUM ('l₁', …)` is `CreateType { e, union<l₁: {}, …>, if_not_exists: false, def: alias }`
   ([DDL] §2.8 rule 1), the labels in the order written. No label at all is a union of no variants, which
   validation refuses (`Q3016`, [QT] §2.4 rule 1); a label twice, or an empty label, is `Q3015`. `CREATE TYPE
   AS (…)` is a composite type (§3.8a); any other form of `CREATE TYPE`, and `IF NOT EXISTS` on an enum, is
   `Q8005`.
2. `ADD VALUE 'v'` is `AlterType { e, append_variants [(v, {})] }`, so `v` sorts last ([DDL] §2.8 rule 7);
   `BEFORE` or `AFTER` is `Q6018`, at that word. With `IF NOT EXISTS` a label the type already has is
   `append_variants []`, which changes nothing; deciding it needs the type's labels, from the resolver or an
   earlier statement of the script (§1 rule 5), and is `Q8010` when they are not known.
   *Rationale: PostgreSQL skips an existing label with a notice; the tree has no flag for it, and an empty append
   is the statement that changes nothing.*
3. `RENAME VALUE 'a' TO 'b'` is `rename_member { a, b }`; `RENAME TO n` is `rename { n }`, of an enum or a
   composite type alike. The attribute actions are §3.8a's; any other `ALTER TYPE` action is `Q8005`.
4. A type a script creates, changes or drops is known as it then is to the statements after it, as a table is
   (§1 rule 5): its name, its labels after `ADD VALUE` and `RENAME VALUE`, and, after `RENAME TO` or `DROP TYPE`,
   no longer under the old name.

### 3.8a CREATE TYPE and ALTER TYPE (composite types)

```
create_record = CREATE TYPE [IF NOT EXISTS] qname AS "(" [attribute {"," attribute}] ")"
attribute     = name type
alter_record  = ALTER TYPE qname ( attr_action {"," attr_action}
                                 | RENAME ATTRIBUTE name TO name [CASCADE | RESTRICT] )
attr_action   = ( ADD ATTRIBUTE name type
                | DROP ATTRIBUTE [IF EXISTS] name
                | ALTER ATTRIBUTE name [SET DATA] TYPE type ) [CASCADE | RESTRICT]
```

1. `CREATE TYPE q AS (f₁ T₁, …)` is `CreateType { q, {f₁: T₁?, …}, if_not_exists, def: alias }` ([DDL] §2.8
   rule 1): a record of the fields in the order written, each nullable as a column without `NOT NULL` is, and
   `if_not_exists` set by `IF NOT EXISTS`. A field's type is any type of §4.1, arrays and catalog types
   included — another composite type, an enum, a domain — known from the resolver or an earlier statement of the
   script (§1 rule 5), else `Q8006` at its name. A type is not known to its own statement, so one that names
   itself, directly or as an array's element, is `Q8006`; a cycle through other types is refused by validation
   (`Q6005`, [DDL] §2.8 rule 4). A field named twice is `Q3015` at the second, and a reserved word is a field
   name only when quoted (§2.2). `AS ()` is a record of no fields, which is allowed (Q435).
2. `ADD ATTRIBUTE f T` is `AlterType { q, append_fields [(f, T?, absent)] }` ([DDL] §2.8 rule 5): the field
   is appended last, nullable, and every value stored before the change reads it as null. Several `ADD
   ATTRIBUTE` actions are one `append_fields` of all their fields, in the order written (Q434); a field added
   twice in the list, with no `DROP ATTRIBUTE` of it between, is `Q3015` at the second, and one the type
   already has is validation's `Q6002`. An attribute's `COLLATE` is `Q8005`.
3. `RENAME ATTRIBUTE a TO b` is `rename_member { a, b }`, and stands alone: after another action, or with one
   after it, it is `Q8001`.
4. `CASCADE` and `RESTRICT` after an attribute action are accepted and change nothing (Q432): the tree's
   changes already carry every table whose column uses the type to a new schema version ([DDL] §2.8 rule 5),
   which is what PostgreSQL's `CASCADE` asks for, and a change that a view or definition depends on is refused
   whichever word is written ([DDL] §2.13 rule 6).
5. A list with a `DROP ATTRIBUTE` or an `ALTER ATTRIBUTE … TYPE` is `AlterType { q, change_fields [a₁, …] }`
   ([DDL] §2.8 rule 12) of every action in the order written (Q580): `ADD ATTRIBUTE f T` is `add (f, T?,
   absent)`, `DROP ATTRIBUTE [IF EXISTS] f` is `drop (f, if_exists)`, and `ALTER ATTRIBUTE f [SET DATA] TYPE
   T` is `retype (f, T?)`. So `DROP ATTRIBUTE x, ADD ATTRIBUTE x T` drops `x` and appends a new `x` last. As
   in PostgreSQL, a type that a table column uses, directly or within another type, has no field dropped or
   retyped (`Q6007`, Q581), whichever of `CASCADE` and `RESTRICT` is written (Q582); one no column uses
   changes freely, its views and definitions still bound by [DDL] §2.13 rule 6.
6. A composite type a script creates or changes is known as it then is to the statements after it (§1 rule 5),
   as an enum is (§3.8 rule 4): after `ADD ATTRIBUTE` a row cast to it takes the new field, after `RENAME
   ATTRIBUTE` the new name, after `DROP ATTRIBUTE` and `ALTER ATTRIBUTE … TYPE` the fields the actions leave,
   in order. `CREATE TYPE IF NOT EXISTS` of a type the script already has keeps the type as
   it was. `DROP TYPE`, with `CASCADE` or `RESTRICT`, is §3.5's.
7. **Composite values** are §5.8 rule 11's rows, with field access `(x).f`; `c.f` stays table `c`'s column `f`,
   as in PostgreSQL (Q430). **`(x).*`**, as a select-list or `RETURNING` item, stands for `(x).f₁, …, (x).fₙ`, one
   column per field of `x`'s composite type in field order, each named by its field (Q585): one level, so a
   composite field is one column, a null `x` gives null in every column, and the names are derived names, suffixed
   as §5.4 says when another item has one already (Q588). It takes no alias. A value of a known type that is no
   record is `Q3001` at the `*`, one whose type or structure is not known to the translation `Q8010`, and one of a
   structured type `Q8005` (Q587); a type of no fields stands for no columns, and a list left with none is `Q8001`
   (Q588). Anywhere else — `WHERE`, `ORDER BY`, an operand, a function's argument, and inside `ROW(…)` — `(x).*` is
   `Q8005` (Q586). A string beside a composite value, or cast to a
   composite type, is its text form ([QT] §2.15 rule 3), and `IS [NOT] NULL` on one tests every field (§5.8 rule
   12).
8. **`SET c.f₁…fₙ = v`** in `UPDATE` (and `ON CONFLICT … DO UPDATE SET`) assigns to `c` the record of its
   fields with `f₁` replaced, down the path, by `v`, typed as its field (Q431): `UPDATE t SET p.x = 1` is
   `p := {x: 1, y: Field(p, y)}`, so the other fields keep their values, and a null `p` becomes a record whose
   other fields are null. Several field assignments of one column apply in turn, left to right, as subscripted
   ones do (§3.3 rule 4); one after the column is assigned whole, or the other way round, is `Q8001`. A field the
   type lacks is `Q2011`; a column whose type's fields are not known — not a record, or a table the resolver
   does not know — is `Q8010`; a subscript after a field (`SET c.f[k] = v`) is `Q8005`.

### 3.9 CREATE DOMAIN, ALTER DOMAIN and DROP DOMAIN

```
create_domain = CREATE DOMAIN qname [AS] type { domain_clause }
domain_clause = DEFAULT bexpr | NOT NULL | NULL | domain_check
domain_check  = [CONSTRAINT name] CHECK "(" expr ")"
alter_domain  = ALTER DOMAIN qname ( SET DEFAULT bexpr | DROP DEFAULT | SET NOT NULL | DROP NOT NULL
                                   | ADD domain_check | DROP CONSTRAINT name [RESTRICT]
                                   | RENAME TO name | RENAME CONSTRAINT name TO name )
drop          = DROP DOMAIN [IF EXISTS] qname [CASCADE | RESTRICT]
```

The surface is ISO/IEC 9075-2 §11.24–§11.30 (`<domain definition>`, `<alter domain statement>`, `<drop domain
statement>`) and PostgreSQL 17's `CREATE DOMAIN`, `ALTER DOMAIN` and `DROP DOMAIN`.

1. `CREATE DOMAIN d AS T …` is `CreateType { d, T, if_not_exists: false, def: domain { default, not_null, checks }
   }` ([DDL] §2.8 rule 8). The clauses come in any order: `DEFAULT e` at most once (twice is `Q8013`), typed as a
   default of a column of type `T` (§3.4); `NOT NULL` sets `not_null`, `NULL` leaves it clear, and both is
   `Q8013`; each `CHECK (e)` is a check, in the order written. A check is named as written, else `d_check`,
   then `d_check1`, `d_check2`, … past the names already taken (§3.5's rule for a table's constraints). A
   `COLLATE` clause, and a `CONSTRAINT n` naming `NOT NULL` or `NULL`, are `Q8005`.
2. **`VALUE`.** Inside a domain's check the unqualified name `value` (written `VALUE` or `value`; a quoted
   `"value"` too, since nothing else is in scope) reads the value being checked: it translates to `Row("value")`,
   the binder [DDL] §2.8 rule 8 gives the check, and has the domain's type `T`. Nothing else is in scope: any
   other column name is `Q2003`.
3. `ALTER DOMAIN d` is `AlterType { d, change }`, one change per statement:

   | SQL | change |
   |---|---|
   | `SET DEFAULT e`, `DROP DEFAULT` | `domain_set_default { e }`, `domain_set_default { absent }` |
   | `SET NOT NULL`, `DROP NOT NULL` | `domain_set_not_null { true }`, `domain_set_not_null { false }` |
   | `ADD [CONSTRAINT n] CHECK (e)` | `domain_add_check { n, e }`; without a name, `n` is `d_check` |
   | `DROP CONSTRAINT n [RESTRICT]` | `domain_drop_check { n }` |
   | `RENAME CONSTRAINT a TO b` | `rename_member { a, b }` |
   | `RENAME TO n` | `rename { n }` |

   `e` is typed as in rule 1, against the domain's type where the resolver or an earlier statement of the script
   knows it. An unnamed `ADD CHECK` is named `d_check` whatever checks the domain has, since the front end does
   not see them; a domain that already has a check by that name refuses it (`Q6002`), and the check needs a
   name. `ADD … NOT VALID` (the job validates every added check, [DDL] §8.7), `VALIDATE CONSTRAINT`, `DROP
   CONSTRAINT IF EXISTS` (the tree has no flag for it), `DROP CONSTRAINT … CASCADE`, `OWNER TO` and `SET SCHEMA`
   are `Q8005`.
4. `DROP DOMAIN [IF EXISTS] d` is `DropType { d, if_exists, cascade }`, as `DROP TYPE` is. The tree
   does not say what kind of type it drops, so `DROP DOMAIN` of a named type that is not a domain drops it, as
   `DROP TYPE` of a domain does.
5. A domain a script creates, renames or drops is known to the statements after it as a type is (§3.8 rule 4).
6. *Required by:* ISO/IEC 9075-2:2023 `<domain definition>` (feature F251); PostgreSQL 17 `CREATE DOMAIN`.

### 3.10 CREATE SEQUENCE, ALTER SEQUENCE and DROP SEQUENCE

```
create_sequence = CREATE SEQUENCE [IF NOT EXISTS] qname { seq_option }
alter_sequence  = ALTER SEQUENCE qname alter_option { alter_option }
drop            = DROP SEQUENCE [IF EXISTS] qname [CASCADE | RESTRICT]
seq_option      = AS type | INCREMENT [BY] signed | MINVALUE signed | NO MINVALUE | MAXVALUE signed
                | NO MAXVALUE | START [WITH] signed | CACHE signed | CYCLE | NO CYCLE
alter_option    = seq_option | RESTART [[WITH] signed]
signed          = ["+" | "-"] digits
draw            = NEXT VALUE FOR qname | nextval "(" string ")"
```

The surface is ISO/IEC 9075-2 §11.72–§11.74 (`<sequence generator definition>`, `<alter sequence generator
statement>`, `<drop sequence generator statement>`) and `<next value expression>`, and PostgreSQL 17's `CREATE
SEQUENCE`, `ALTER SEQUENCE`, `DROP SEQUENCE` and `nextval`, as far as the tree's sequences ([DDL] §2.7) reach.

1. `CREATE SEQUENCE q …` is `CreateSequence { q, def, if_not_exists }` ([DDL] §3.2), `if_not_exists` set by `IF
   NOT EXISTS`. The options come in any order, each at most once: an option twice, or with its `NO` form too, is
   `Q8013`. `AS T` is `def.type` (`int64` when not written); `INCREMENT [BY] n`, `MINVALUE n`, `MAXVALUE n`,
   `START [WITH] n` and `CACHE n` are `increment`, `min`, `max`, `start` and `cache`; `CYCLE` sets `cycle`.
   `NO MINVALUE`, `NO MAXVALUE` and `NO CYCLE` leave theirs absent (or clear), which is the default. An option
   not written is absent, so it takes [DDL] §3.3 rule 1's default, PostgreSQL's: `increment` 1; `min` 1 and
   `max` the type's maximum ascending, the type's minimum and -1 descending; `start` the `min` ascending and
   the `max` descending; `cache` 32, no `cycle`.
2. Each `n` is an integer constant with an optional sign: a number with a point or an exponent, or one outside
   `int64`, is `Q8004`; anything but a number (a parameter, a string, an expression) is `Q8001`. A negative
   `CACHE` is `Q6017`, the code validation gives `CACHE 0`, since the tree's `cache` is unsigned. Everything
   else about the options — a zero `increment`, a value outside `T`, `min` above `max`, `start` outside them,
   a `T` that is not `int16`, `int32` or `int64` — is validation's ([DDL] §3.5, `Q6017` and `Q6005`).
3. `ALTER SEQUENCE q …` is `AlterSequence { q, def, restart }`, the options read as in rules 1 and 2, `def`
   holding those written ([DDL] §3.2 rule 3). The tree's `def.type` is never absent, so without `AS` it is the
   type the sequence has, known from an earlier statement of the script (rule 5) or the resolver (§1 rule 4);
   when neither knows it the statement is `Q8010`, at the sequence's name. An alter keeps every option it does
   not give; `NO MINVALUE`, `NO MAXVALUE` and `NO CYCLE` set `no_min`, `no_max` and `no_cycle`, which set theirs
   back to the default as PostgreSQL 17 does: `min` and `max` to rule 1's defaults for the type and increment the
   sequence has after the statement, `cycle` to clear. The start is kept, so a `NO MINVALUE` or `NO MAXVALUE`
   that leaves it, or the current value, outside the new range is `Q6017` ([DDL] §2.13 rule 8).
4. `RESTART WITH n` (or `RESTART n`) is `restart: n`. `RESTART` alone restarts at the sequence's start: the
   `START` the statement gives, else the start the script or the resolver knows, else `Q8010` at `RESTART`.
   `RESTART` appears only in `ALTER` (`Q8001` in `CREATE`).
5. A sequence a script creates, alters or drops is known as it then is to the statements after it, as a table is
   (§1 rule 5): its type and start after `CREATE` and `ALTER`, and nothing after `DROP`, or after a `CREATE …
   IF NOT EXISTS` of one not already known (it may exist with other options).
6. **Drawing.** `NEXT VALUE FOR q` and `nextval('q')` are `next_value(s, n)` ([QT] §7.12), `s` and `n` text
   constants naming `q`, `s` the default schema when `q` has none, so a column default that draws records its
   sequence as a dependency ([DDL] §2.11, §2.12 rule 5). `nextval`'s argument is one string constant holding the name as
   SQL writes one (`[schema.]name`, folded unless quoted, §2.2), read when translated: a string that is not a
   name has the code reading that name would give (`Q8001`, `Q8002`, `Q8003`, `Q8005`), at the string; any
   other argument is `Q8005` (`next_value(schema, name)` itself takes any text); none, or more than one, is
   `Q8001`. PostgreSQL's other sequence functions are the other calls of [QT] §7.12, their name argument read
   the same way: `currval('q')` is `current_value(s, n)` (one argument, `Q8001` otherwise); `setval('q', v)`
   and `setval('q', v, b)` are `set_value(s, n, v)` and `set_value(s, n, v, b)`, `v` and `b` any expressions
   (fewer than two arguments, or more than three, `Q8001`); `lastval()` is `last_drawn_value()` (an argument
   is `Q8001`). The printer writes `current_value` and `set_value` named by two text constants as `currval`
   and `setval`, the schema left out when it is the default, and `last_drawn_value()` as `lastval()`.
7. `DROP SEQUENCE [IF EXISTS] q [CASCADE | RESTRICT]` is `DropSequence { q, if_exists, cascade }`. A sequence a
   definition draws from is `Q6007`; `CASCADE` drops the column defaults that call it and keeps the columns
   ([DDL] §2.13 rule 4). A list of names is `Q8005`.
8. `OWNED BY`, `TEMPORARY`, `UNLOGGED`, `ALTER SEQUENCE IF EXISTS`, and `ALTER SEQUENCE`'s `RENAME`, `OWNER
   TO` and `SET …` are `Q8005`. An `ALTER SEQUENCE` with no option is `Q8001`.
9. *Required by:* ISO/IEC 9075-2:2023 `<sequence generator definition>` (feature T176) and `<next value
   expression>`; PostgreSQL 17 `CREATE SEQUENCE` and `nextval`.
### 3.11 Roles and privileges

```
create_role = CREATE ROLE [IF NOT EXISTS] role [[WITH] role_option {role_option}]
alter_role  = ALTER ROLE role ( [WITH] role_option {role_option} | RENAME TO role )
drop_role   = DROP ROLE [IF EXISTS] role
role_option = LOGIN | NOLOGIN | SUPERUSER | NOSUPERUSER | INHERIT | IN ROLE ( role {"," role} | NONE )
grant       = GRANT privileges ON object TO role [WITH GRANT OPTION]
            | GRANT role {"," role} TO role
revoke      = REVOKE privileges ON object FROM role
            | REVOKE role {"," role} FROM role
privileges  = ALL [PRIVILEGES] | privilege {"," privilege}
privilege   = SELECT | INSERT | UPDATE | DELETE | REFERENCES | USAGE | CREATE
object      = [TABLE] qname | SCHEMA name | SEQUENCE qname | TYPE qname | DOMAIN qname
role        = name
```

The surface is PostgreSQL 17's `CREATE ROLE`, `ALTER ROLE`, `DROP ROLE`, `GRANT` and `REVOKE`, cut to what the
tree has ([DDL] §2.10): a role is its name, `login`, `superuser` and the roles it is a member of, and a grant is a
privilege on one object to one role, perhaps `grantable`.

1. `CREATE ROLE r` with options is `CreateRole { r, { login, superuser, member_of } }`: `LOGIN` sets `login` and
   `NOLOGIN` clears it, `SUPERUSER` and `NOSUPERUSER` the same for `superuser`, and `IN ROLE a, b` makes `member_of`
   `[a, b]` in the order written, a role named twice kept once. An option not written is clear (`member_of` empty),
   so `CREATE ROLE r` cannot log in, as in PostgreSQL. `INHERIT` changes nothing: a member always has its roles'
   privileges. An option given twice, or with its opposite, is `Q8001` at the second.
2. `IF NOT EXISTS` decides from the role as the resolver or an earlier statement of the script knows it (§1 rules
   4, 5): a role that exists is `AlterRole { r, its definition, absent }`, which changes nothing; one that does not
   is `CreateRole`; and when the front end cannot tell, `Q8010`. *Rationale: the tree's `CreateRole` has no flag
   for it; §3.8 rule 2 settles `ADD VALUE IF NOT EXISTS` the same way.*
3. `ALTER ROLE r` with options is `AlterRole { r, def, absent }`, where `def` is the role's definition with the
   options written applied as in rule 1; `IN ROLE` replaces the whole membership, and `IN ROLE NONE` (`NONE`
   unquoted, alone) empties it. The tree's `AlterRole` carries the whole definition, so an option not written keeps
   the role's current value, from the resolver or the script; when a value it needs is not known, the statement is
   `Q8010`, and a role known not to exist is taken as having the empty definition, which validation then refuses
   (`Q6003`). `ALTER ROLE r RENAME TO n` is `AlterRole { r, its definition, n }`, needing the definition the same way.
4. `DROP ROLE [IF EXISTS] r` is `DropRole { r, if_exists }`; a role that owns objects, holds or granted
   privileges, or has members is refused by validation (`Q6007`).
5. `GRANT p₁, … ON o TO r₁, r₂, …` is `Grant { [p₁, …], o, r₁, grantable, [r₂, …] }` (`more_grantees`, the
   grantees after the first in the order written, a name written twice kept: [DDL] §2.10 rule 10 counts it
   once), the privileges in the order written, one
   written twice kept once; `WITH GRANT OPTION` sets `grantable`. `ON [TABLE] t` is `table { t }`, which names a
   table or a view; `ON SCHEMA n` is `namespace { n }`; `ON SEQUENCE s` is `sequence { s }`; `ON TYPE t` and `ON
   DOMAIN d` are `type { … }`. `ALL [PRIVILEGES]` is every privilege that applies to the object's kind ([DDL] §2.10
   rule 3): on a table `select, insert, update, delete, references`, on a schema `usage, create`, on a sequence or
   a type `usage`. A privilege that does not apply to its object is refused by validation (`Q6021`); granting what
   the role holds already changes nothing but may add `grantable` ([DDL] §2.10 rule 8).
6. `REVOKE p₁, … ON o FROM r₁, r₂, …` is `Revoke { [p₁, …], o, r₁, [r₂, …] }`, its privileges, object and
   grantees as in rule 5. Revoking a
   privilege the role does not hold changes nothing. A grant the role made from the revoked privilege stays.
7. `GRANT a, b TO m` is `AlterRole { m, def, absent }`, where `def` is `m`'s definition with `a` and `b` appended
   to `member_of` where not already there; `REVOKE a, b FROM m` removes them, and a role `m` is not a member of
   changes nothing. Both need `m`'s definition as rule 3 does (`Q8010`). A membership that would make a role a
   member of itself is refused by validation (`Q6020`).
8. **Names.** A role's name is a name (§2.2): a reserved word only quoted. As a grantee of rules 5 and 6,
   `PUBLIC` (in any case, or quoted as `"public"`, as in PostgreSQL) is the tree's grantee `public`, and
   unquoted `CURRENT_USER`, `CURRENT_ROLE` and `SESSION_USER` are the grantees of those names ([DDL] §2.10
   rule 10); quoted, those three are `Q8005`, since no role may take their names. Elsewhere, unquoted
   `current_user`, `current_role` and `session_user` are `Q8005`, and `public` is the name `public`, which no
   role holds: `CREATE ROLE public` (or `"public"`) is refused by validation (`Q6025`, SQLSTATE `42939`), while
   `"PUBLIC"` is an ordinary name.
9. **What is refused.** Each with `Q8005` at its first word:
   - the role options `PASSWORD` (also `ENCRYPTED PASSWORD`), `VALID UNTIL`, `CONNECTION LIMIT`, `CREATEDB`,
     `CREATEROLE`, `REPLICATION` (membership of `terndb_replication` is the replication right, [DDL] §2.10 rule
     6), `BYPASSRLS`, `NOINHERIT`, `ROLE`, `ADMIN`, `USER` and `SYSID`, and their `NO` forms. The database stores
     no credential ([DDL] §2.10 rule 1): a role's password is provisioned with the server's authentication, not in
     SQL. The error names the option and never the password's text;
   - `ALTER ROLE … SET`, `RESET`, and `ALTER ROLE ALL`; `CREATE USER`, `CREATE GROUP` and their `ALTER` and `DROP`;
   - `DROP ROLE` of several roles, and a membership `GRANT` or `REVOKE` (rule 7) to or from several members (each
     statement is one tree, and rule 7's tree changes one role);
   - column privileges (`SELECT (a, b)`, [DDL] §2.10 rule 5), the privileges `TRUNCATE`, `TRIGGER`, `EXECUTE`,
     `CONNECT`, `TEMPORARY` (`TEMP`) and `MAINTAIN`, objects other than those of the grammar (`FUNCTION`,
     `DATABASE`, `ALL TABLES IN SCHEMA`, …), and an `ON` clause naming several objects;
   - `WITH ADMIN OPTION` and `GRANTED BY`; `REVOKE GRANT OPTION FOR` and `REVOKE ADMIN OPTION FOR` (the tree
     revokes a privilege whole); and `CASCADE` or `RESTRICT` on `REVOKE`, since the tree neither revokes the grants
     made from a revoked privilege nor refuses for them (rule 6).
10. A role a script creates, alters, renames or drops, or whose membership a `GRANT` or `REVOKE` changes, is known
    as it then is to the statements after it, as a table is (§1 rule 5).
11. **Printing.** `sql_role_text` (`sql_print.sysl`) writes each of the five role trees as the statement of this
    section that translates back to it: `CREATE ROLE r WITH NOLOGIN NOSUPERUSER [IN ROLE …]`, `ALTER ROLE r WITH …
    IN ROLE … | NONE` (every option written, so no resolver is needed), `ALTER ROLE r RENAME TO n` (reading back
    against a catalog holding `r` as the tree defines it), `DROP ROLE [IF EXISTS] r`, and `GRANT`/`REVOKE … ON
    TABLE | SCHEMA | SEQUENCE | TYPE …`. A name is quoted where it would not read back as itself, and a role named
    `public`, `current_user`, `current_role`, `session_user` or `none` always, except a grantee of rule 8, written
    `PUBLIC`, `CURRENT_USER`, `CURRENT_ROLE` or `SESSION_USER`. Since no statement carries a
    password, none is ever printed.
12. *Required by:* ISO/IEC 9075-2:2023 `<grant statement>`, `<revoke statement>` and `<role definition>` (features
    T331, T332); PostgreSQL 17 `CREATE ROLE`, `GRANT`, `REVOKE`.

## 4. Types

### 4.1 Type names

| SQL | Query-tree type |
|---|---|
| `bool`, `boolean` | `bool` |
| `int8`, `tinyint`, `int1` | `int8` (8 bits: TernDB's name, **not** PostgreSQL's `bigint`; rule 2) |
| `int2`, `int16`, `smallint` | `int16` |
| `int4`, `int32`, `int`, `integer` | `int32` |
| `int64`, `bigint` | `int64` |
| `int128` | `int128` |
| `uint8`, `uint16`, `uint32`, `uint64` | the unsigned integers |
| `decimal(p)`, `decimal(p, s)`, `numeric(…)`, `dec(…)` | `decimal(p, s)`, `s` 0 when absent; outside `1 ≤ p ≤ 1000`, `0 ≤ s ≤ p` is `Q8006` |
| `numeric`, `decimal`, `dec` without a precision | `numeric` |
| `decfloat`, `decfloat(p)` | `decfloat(16)` for `p ≤ 16`, else `decfloat(34)`; `decfloat` alone is `decfloat(34)`; `p` outside 1–34 is `Q8006` |
| `float32`, `real`, `float4` | `float32` |
| `float64`, `float`, `double precision`, `double`, `float8` | `float64` |
| `float(p)` | `float32` for `1 ≤ p ≤ 24`, `float64` for `25 ≤ p ≤ 53`, else `Q8006` |
| `money` | `money` |
| `text`; `varchar`, `character varying`, `clob`, `character large object`, `nclob`, `national character large object` without a length | `text` |
| `varchar(n)`, `character varying(n)`, `char varying(n)`, `nvarchar(n)`, `national character varying(n)`, `nchar varying(n)`, `clob(n)` and the other large-object spellings with a length | `varchar(n)` |
| `char(n)`, `character(n)`, `nchar(n)`, `national character(n)`, `bpchar(n)`; without `(n)`, `n` is 1 | `char(n)` |
| `bytes`, `bytea`; `blob`, `binary large object`, `varbinary`, `binary varying` without a length | `bytes` |
| `varbinary(n)`, `binary varying(n)`, `blob(n)`, `binary large object(n)` | `varbinary(n)` |
| `binary(n)`; `binary` is `binary(1)` | `binary(n)` |
| `json`, `jsonb`, `xml`, `uuid`, `inet`, `cidr`, `macaddr`, `macaddr8` | the type of that name |
| `date` | `date` |
| `time(p)`, `time(p) without time zone`; `time` | `time(p)`; `time` |
| `time(p) with time zone`, `timetz(p)`; without `(p)` | `timetz(p)`; `timetz(6)` |
| `timestamp(p)`, `timestamp(p) without time zone`, `datetime`; without `(p)` | `timestamp(p)`; `timestamp` |
| `timestamp(p) with time zone`, `timestamptz(p)`; without `(p)` | `timestamptz(p)`; `timestamptz` |
| `interval` | `interval` |
| `interval` *qualifier*, e.g. `interval year to month`, `interval day(3) to second(2)` | `interval_ym(q, l)` or `interval_dt(q, l, p)`; `l` defaults to 9, `p` to 6 |
| `bit(n)`; `bit` is `bit(1)` | `bit(n)` |
| `bit varying(n)`, `varbit(n)`; without `(n)` | `varbit(n)`; unbounded |
| `T array[m]`; `T array` | `array<T?, m>`; `array<T?>` |
| `T[]`, `T[m]`, `T[][]` | `array<T?>`, as PostgreSQL ignores the size; `T[][]` is `array<array<T?>?>`; the suffixes mix (`int[] ARRAY[2]`), each taking the type so far as its element; a bound outside 1 to 2³¹ − 1 is `Q8006` |
| `T multiset` | `bag<T?>`; the suffix mixes with the array suffixes (`int[] multiset`, `int multiset multiset`), and a `MULTISET` followed by `UNION`, `INTERSECT` or `EXCEPT` is the operator of §5.10, not a suffix |
| `row(f T, …)` | `{f: T?, …}` |
| `int4range`, `int8range`, `numrange`, `tsrange`, `tstzrange`, `daterange`, and each with `multirange` in place of `range` | `range<int32>` … `range<date>`, `multirange<…>` |
| a name the resolver reports as a catalog type (§1 rule 4) | its reference ([QT] §12.3 kinds 32–34) |

1. A precision outside 0–6, a zero length, or a length past 2³¹ − 1 is `Q8006`. A large-object length may be
   followed by the word `K`, `M` or `G` (×1024, ×1024², ×1024³), separated from the number by white space
   (`clob(64 K)`), because a letter straight after a number is `Q8003` (§2.6). `CHARACTER SET` is accepted only as `UTF8`, `UTF-8`, `SQL_TEXT` or
   `UCS` (every string is UTF-8, [QT] §2.8); another name is `Q8006`. A `COLLATE` clause after a column's type is
   its collation ([DDL] §2.3 rule 4). `time` without a precision is precision 6, as PostgreSQL makes it; ISO's
   default for `TIME` is 0.
2. **`int8` is TernDB's 8-bit integer, not PostgreSQL's `bigint`** (the user's decision, Q81); `tinyint` and
   `int1` are further names of it. PostgreSQL's other numbered names (`int2`, `int4`, `float4`, `float8`) are
   accepted, since they mean the same in both dialects; `int8range` keeps PostgreSQL's meaning, `range<int64>`,
   because it is a name of its own. `double` alone is `double precision` (Q76), so `double` followed by
   `precision` is one type name: `x::double precision` is a cast, never a cast to `double` with an output name
   `precision`.
   *Rationale: the dialect is TernDB's own, and its type names are the tree's. PostgreSQL's `int8` is a 64-bit
   integer and TernDB's an 8-bit one; TernDB keeps its own, as the tree's bit-width names (`int8` … `int128`)
   read, and a PostgreSQL schema that writes `int8` is translated by the compatibility layer, which knows the
   type by its OID, not its name.*
3. `timestamp` is the standard's zoneless type and `timestamptz` the instant (Q79); `datetime` remains a name of
   the zoneless type.
4. Unions other than enums and relation types other than multisets still have no SQL spelling.
5. **Catalog types.** A type name that is no name of the table above — a word, a quoted identifier, or
   `schema.name` — names a catalog type, in the default schema when unqualified (§1 rule 3), and is its
   reference `Named(schema, name)`. The resolver (§1 rule 4) says which catalog types exist, and a type an earlier
   statement of the script created is known too (§3.8 rule 4); a name neither knows is `Q8006`, at the name. A
   modifier after a catalog type's name is `Q8006`. A constant typed as an enum (§5.9), `'l'::e` and `e 'l'` are
   `Cast('l', e)`, the text cast of [QT] §2.20 rule 1, and a text that is no label of `e` is `Q8004` where its
   labels are known: compared octet for octet, so `'OK'` and `'ok '` are not `'ok'`.

### 4.2 Collations

A character string expression has a collation and a **derivation**, as ISO/IEC 9075-2 and PostgreSQL 17 §24.2.1
define them: a column reference is **implicit** with its column's collation; `x COLLATE c` is **explicit**; a
constant or parameter is **default** (`ucs_basic`). An operator's or function's string result, and a comparison,
takes the explicit collation of its operands (two different explicit ones are `Q8014`), else their common implicit
one (two different implicit ones make the result **indeterminate**), else the default. A comparison, `LIKE`,
`ORDER BY` key, `GROUP BY` key, `DISTINCT` (of a query or of an aggregate's argument) or set operation whose
collation is indeterminate is `Q8014`. The
front end writes the collation it decided on each of these ([QT] §2.21 rule 2), and writes none for `ucs_basic`.
An unknown name is `Q3021`. Without a resolver (§1 rule 4) a column's collation is unknown and taken as
`ucs_basic`.

1. **The default yields.** An implicit `ucs_basic` — a column that declares no collation or declares `ucs_basic`,
   and a column without a known collation — is the default collation: beside another implicit collation the
   other one is taken, as PostgreSQL's default collation is. Only two different collations other than
   `ucs_basic` make a result indeterminate.
2. **What propagates.** `||`, a `CASE`'s results, a row's fields, a cast to a character string type, a field or
   element of a value, and the string functions that build their result from their arguments (`lower`, `upper`,
   `substring`, `trim`, `replace`, `concat`, `coalesce`, `nullif`, `greatest`, `least`, `min`, `max`,
   `string_agg` and the like, §5.10) take their operands' combined collation. Other functions and operators
   have none. Two different explicit collations anywhere in an expression are `Q8014`, even where the result
   is not used. An indeterminate result is refused (`Q8014`) only where it is compared, ordered or grouped.
3. **Sites.** The comparisons `= <> < <= > >=`, `IS [NOT] DISTINCT FROM`, each comparison that `BETWEEN`, an
   `IN` list and a simple `CASE` are made of, `LIKE`, `ANY`/`ALL`, `position`, `min` and `max` write the
   collation as their trailing argument; an `ORDER BY` key (in a query and in an aggregate) as
   `SortKey.collation`; `GROUP BY`, `DISTINCT` and a set operation as the node's per-key or per-column
   `collations` ([QT] §2.21 rule 9); a DISTINCT aggregate (`count(DISTINCT x)`, `string_agg(DISTINCT v, s)`)
   decides each argument's own collation and writes them as the call's `collations`, one per argument, none at
   all where every one is `ucs_basic`; `JOIN … USING` on each column's equality. **A row comparison** takes one
   collation, combined over every field on both sides.
4. **`COLLATE`** binds at precedence 11 (§5.8), postfix and left to right: `a || b COLLATE c` collates `b`,
   and an outer `COLLATE` overrides an inner one. On a value whose type the front end knows holds no character
   string, or on a number or boolean constant, it is `Q3002` (so a select-list position cannot take one).
5. **Across a query.** A subquery's, a CTE's, a derived table's or a set operation's column has its query's
   collation, implicit: an explicit `COLLATE` inside is implicit outside. A scalar subquery's value has its
   column's.
6. **Set operations.** `UNION`, `INTERSECT [ALL]` and `EXCEPT [ALL]` decide each column's collation from the
   inputs' (an explicit one in any input decides it). **`UNION ALL` compares nothing** and decides none; its
   column keeps the combined collation, refused only where it is then compared, ordered or grouped.
7. **`x IN (query)`** under a collation other than `ucs_basic` is `x = ANY (query)` (§5.8 rule 2), since `In`
   names no collation ([QT] §7.11); a row `(x, y) IN (query)` under one is `Q8005`.
8. **DDL.** A column's `COLLATE` in `CREATE TABLE` and `ALTER TABLE … ADD COLUMN` is `ColumnDef.collation`
   (a second one is `Q8013`), and the rest of the script derives with it, through `RENAME COLUMN` and
   `DROP COLUMN`. A `CREATE INDEX` key's `col COLLATE c` or `(expr) COLLATE c` is `IndexKey.collation`.
9. **Names.** A collation name is known when it is one of [QT] §2.21 rule 3 (`ucs_basic`, `unicode`, a
   well-formed BCP 47 tag), one an earlier `CREATE COLLATION` of the script made and no later `DROP COLLATION`
   dropped, or one the resolver reports defined.

## 5. Queries and expressions

```
query     = [WITH cte {"," cte}] body [ORDER BY order {"," order}]
            [LIMIT (expr | ALL)] [OFFSET expr [ROW | ROWS]] [FETCH (FIRST | NEXT) [expr] (ROW | ROWS) (ONLY | WITH TIES)]
cte       = name ["(" name {"," name} ")"] AS "(" query ")"
body      = term { (UNION | EXCEPT) [ALL | DISTINCT] term }
term      = primary { INTERSECT [ALL | DISTINCT] primary }
primary   = select | VALUES row {"," row} | "(" query ")"
select    = SELECT [DISTINCT | ALL] item {"," item} [FROM from {"," from}] [WHERE expr]
            [GROUP BY expr {"," expr}] [HAVING expr]
item      = "*" | name "." "*" | expr [[AS] name]
from      = from_primary { [INNER | LEFT [OUTER] | RIGHT [OUTER] | FULL [OUTER]] JOIN from_primary (ON expr | USING names)
                         | CROSS JOIN from_primary }
from_primary = qname [[AS] name] | "(" query ")" [[AS] name [names]] | "(" from ")"
             | [LATERAL] srf "(" expr ")" [WITH ORDINALITY] [[AS] name [names]]
srf       = UNNEST | jsonb_each | jsonb_each_text | jsonb_object_keys | jsonb_array_elements
            | jsonb_array_elements_text
order     = expr [ASC | DESC] [NULLS (FIRST | LAST)]
```

### 5.1 SELECT

A `SELECT` is the tree below, bottom to top; a part that is absent leaves its node out.

1. `FROM`: each item is a `Scan(table, binder)`, a `CteRef(name, binder)` of a `WITH` name in scope, or a
   subquery's relation; joins are `Join(kind, left, right, on)` with `INNER`/`CROSS` → `inner`, `LEFT` → `left`,
   `RIGHT` → `right`, `FULL` → `full`; `CROSS JOIN` and comma-separated items have no `on`. `USING (c, …)` is `on =
   and(eq(l.c, r.c), …)`, and makes `c` one column of the join: unqualified `c` reads `l.c` (`r.c` for `RIGHT`,
   `coalesce(l.c, r.c)` for `FULL`), and `*` lists it once, first. Without `FROM` the input is `Values(one, [], [[]])`,
   one row of no columns.
   **`UNNEST(a) [WITH ORDINALITY] [[AS] alias [(names)]]`** is `Unnest(input, alias, a, false, ordinality)`
   ([QT] §6.14) laid over the `FROM` items before it, so `a` may read them (`FROM t, UNNEST(t.a) AS x`); a first
   item's input is `Values(one, [], [[]])`. `CROSS JOIN UNNEST(…)` and `JOIN UNNEST(…) ON c` are the same, the
   latter under `Filter(…, c)`; `LEFT JOIN UNNEST(…) ON TRUE` is the outer `Unnest`. Any other join to an `UNNEST`,
   `USING`, and more than one argument are `Q8005`. A scalar element is one column, named by the first of `names`,
   else the alias, else `unnest` (the tree's column `value`); a record element's columns are its fields, renamed by
   `names` in order. The ordinality follows, named by the next name, else `ordinality`. More names than columns is
   `Q8012`. Without an alias the source is named `unnest`.
   **`XMLTABLE(…) [[AS] alias [(names)]]`** (§5.10) is the same `Unnest`, of the `xmltable` call, which returns a
   list of records (decision Q295): it is laid over, and joined to, the items before it as `UNNEST` is, its columns
   are the `COLUMNS` in order, renamed by `names` (more names than columns is `Q8012`), and without an alias the
   source is named `xmltable`. It takes no `WITH ORDINALITY`: its ordinality is a `FOR ORDINALITY` column.
   **`regexp_split_to_table(s, p[, flags])`** and **`regexp_matches(s, p[, flags])`** are the `FROM` items
   `UNNEST(regexp_split_to_array(s, p[, flags]))` and `UNNEST(regexp_matches(s, p[, flags]))` ([QT] §2.8
   rule 6), taking `WITH ORDINALITY`, an alias and names alike; without an alias the source is named after the
   function. They are no scalar functions: `regexp_split_to_table` in an expression is `Q2007`.
   **The set-returning `jsonb` functions** `jsonb_each`, `jsonb_each_text`, `jsonb_object_keys`,
   `jsonb_array_elements` and `jsonb_array_elements_text` are `FROM` items the same way: `f(j)` is
   `Unnest(input, alias, Call(f, [j]), false, ordinality)` over the `list` the tree's function gives ([QT] §2.16
   rule 5.1), `j` taking `jsonb`, with every rule of `UNNEST` above (joins, `ON`, `LEFT JOIN … ON TRUE`,
   `WITH ORDINALITY`, names). `jsonb_each[_text]`'s columns are `key` and `value`; `jsonb_object_keys`'s one
   column is named as an `UNNEST`'s scalar element, but `jsonb_object_keys` without an alias; and
   `jsonb_array_elements[_text]`'s one column is `value`, whatever the alias, unless `names` renames it
   (PostgreSQL's `OUT value`). Without an alias the source is named for the function. A null argument gives
   no rows. More than one argument is `Q3002`. **`LATERAL`** may come before any of these functions or
   `UNNEST`, and changes nothing: they always read the items before them (Q229). `LATERAL` before anything
   else is `Q8005`. Called anywhere but as a `FROM` item — the select list, `WHERE`, any expression — a
   set-returning function is `Q8005` (Q227).
   **`jsonb_path_query(…)` and `jsonb_path_query_tz(…)`** ([QT] §2.16 rule 5.8) are `FROM` items the same way:
   `jsonb_path_query(args) [WITH ORDINALITY] [[AS] alias [(names)]]` is `Unnest(input, alias,
   jsonb_path_query(args), false, ordinality)`, one `jsonb` column, and the source and column are named
   `jsonb_path_query` (or `jsonb_path_query_tz`) without an alias or names, as in PostgreSQL;
   `UNNEST(jsonb_path_query(…))` is the same item. Written anywhere else, either is `Q8005`: a set-returning
   function in an expression is not supported (Q241).
2. `WHERE` is `Filter(input, predicate)`.
3. **Grouping** (§5.5): `Aggregate(input, group, keys, aggs)`, then `HAVING` as a `Filter`.
4. `ORDER BY` (§5.6) is a `Sort` here, **below** the select list, so it may read columns the list does not output.
5. `LIMIT`/`OFFSET` (§5.7) is a `Limit` here.
6. The select list is `Project(input, select, items)` (§5.4). A lone `*` over one source, a lone `*` over several
   whose columns are not all known, and a lone `t.*` of the only source add no `Project`: the query is its input.
7. `DISTINCT` is `Distinct` above the `Project`; with `DISTINCT`, `ORDER BY` and `LIMIT` go above it instead of rules
   4 and 5, and an `ORDER BY` key MUST then name an output column (§5.6).

### 5.2 Scopes and names

1. Each `SELECT` is a **level**; a subquery's level sees its own sources first, then the enclosing levels' (a
   **correlated** reference, [QT] §8.3). A subquery in `FROM` sees the enclosing queries' levels but not its
   sibling `FROM` items (there is no `LATERAL` subquery; a function in `FROM` reads the items before it, §5.1
   rule 1).
2. A source is named by its alias, else its table (or CTE) name; two sources of one `FROM` with one name are
   `Q2004`. A subquery in `FROM` needs no alias; without one its columns are reached unqualified only.
3. `t.c` is column `c` of the innermost source named `t`: `Col(binder, c)`. No source `t` is `Q2002`; a known
   source without `c` is `Q2003`.
4. Unqualified `c`, level by level from the innermost: a `USING` column `c` (§5.1 rule 1); else the one known
   source that has `c` (two are `Q8008`); else, when the level has exactly one source and its columns are not
   known, that source; a level with an opaque source and no unambiguous answer is `Q8010`. A level with no
   candidate passes the search outward; none anywhere is `Q2003`.
5. `CHECK`, `GENERATED`, index and `USING` expressions of DDL see one source, the table, read through `row`
   (§3.4 rule 7).

### 5.3 VALUES

`VALUES (…), (…)` is `Values(values, [(column1, T₁), …], rows)`, a `list` ([QT] §6.2). Rows of different lengths
are `Q8012`. Column `j`'s type is the common type ([QT] §4.2) of its values' own types: a number's (§2.6), a
`TRUE`/`FALSE`'s, a typed constant's or cast's, a column's; `text` when only strings give one (a string is read as
the column's type when another value gives it); nullable when a value is `NULL`. A column whose values have no
common type is `Q3001`, and one where none has a type (all `NULL` or parameters) is `Q8007`. Each constant is then typed as its column (§5.9, as an assignment). Column names are `column1`, `column2`,
…, or those of a `WITH` or `FROM` alias list. An `ORDER BY`/`LIMIT` on it are a `Sort`/`Limit` above it over its
columns (§5.6).

### 5.4 The select list

1. Each item is `(name, expr)` of the `Project`. `t.*` is every column of `t` in order and `*` every column of
   every source in `FROM` order (`USING` columns first, §5.1); they need the columns (`Q8010`) unless rule 6 of
   §5.1 applies.
2. An item's name is its alias; else, for a column reference the column's name, for a function call the function's
   name as written, for a cast the name its operand would have if that is a column, call or cast, for an array
   constructor `array`, for a row constructor `row`, for a field `(x).f` the field's name `f`; and otherwise
   `column<n>`, `n` the item's 1-based position.
3. A derived name (not an alias) that an alias or an earlier item already has is suffixed `_1`, `_2`, … (the first
   free one): `SELECT a.id, b.id` outputs `id` and `id_1`. Two equal aliases are left for validation (`Q2005`).
   *Rationale: [QT] §5 rule 5 requires unique output names, and PostgreSQL's duplicate names cannot be kept; a
   suffix keeps an unaliased query running, while two aliases the user chose are a mistake to report.*
4. A `WITH` or `FROM` column alias list renames the items in order; a list of another length is `Q8012`.

### 5.5 Grouping and aggregates

1. A `SELECT` is **grouped** when it has `GROUP BY` or `HAVING`, or an aggregate call in its select list or `ORDER
   BY`. Its `Aggregate` has binder `group`, keys `k1, k2, …` (the `GROUP BY` expressions, duplicates dropped) and
   aggregates `a1, a2, …` (each distinct call once, in the order first written).
2. A `GROUP BY` entry is an expression over the `FROM` sources; an integer constant `n` is the `n`-th select item
   (`Q8011` out of range); a bare name that is no input column but a select-list alias is that item. An aggregate
   in `GROUP BY` or `WHERE` is `Q3013`.
3. Above the `Aggregate`, an expression equal to a key reads that key, `Col(group, kᵢ)`; an aggregate call reads its
   column `Col(group, aᵢ)`; any other column of the input, at any depth (also from a correlated subquery), is
   `Q8009`.
4. The aggregates are `count(*)` → `count()`, `count(x)`, `sum`, `avg`, `min`, `max`, `bool_and`, `bool_or`,
   `string_agg`, `array_agg`, `xmlagg`, `jsonb_agg`, `jsonb_object_agg`, `json_agg`, `json_object_agg` ([QT] §2.16
   rule 5.6), `var_samp`, `var_pop`, `stddev_samp`, `stddev_pop`, `range_agg` and `range_intersect_agg` ([QT] §2.19
   rule 5), and `variance` → `var_samp` and
   `stddev` → `stddev_samp` (PostgreSQL's aliases), each `AggCall { function, args, distinct, filter, order }` ([QT]
   §6.7): `DISTINCT` sets `distinct`, `FILTER (WHERE e)` `filter`, and `ORDER BY` inside the call `order`. An aggregate inside an aggregate's
   arguments is `Q3013`; `f(*)` for another `f` and an aggregate without arguments are `Q8001`.

### 5.6 ORDER BY

1. A key is `SortKey { expr, desc, nulls_first }`. `ASC` is the default. **`NULLS FIRST` is the default for `DESC`
   and `NULLS LAST` for `ASC`**, so nulls sort as if larger than every value, as in PostgreSQL.
2. Below the select list (§5.1 rule 4), an integer constant `n` is the `n`-th item's expression (`Q8011` out of
   range), a bare name that is an output name is that item's expression, and anything else is an expression over
   the input (or the groups).
3. Above a `DISTINCT`, a `VALUES` list or a set operation, a key MUST name an output column: by position, by name,
   or (for `DISTINCT`) as an expression equal to an item's. Anything else is `Q8011`; a position over output
   columns that are not known is `Q8010`.

### 5.7 LIMIT, OFFSET and FETCH

1. `LIMIT n`, `FETCH FIRST n ROWS ONLY` and `OFFSET m` are `Limit(input, count, offset, ties, arbitrary)`; `count` and
   `offset` are `int64` literals or `int64` parameters ([QT] §6.10 rule 1). `LIMIT ALL` and `LIMIT NULL` are no
   count, and `OFFSET NULL` no offset (with neither, no `Limit`); `FETCH FIRST ROWS` is a count of 1. Any other expression is `Q8005`.
2. **`arbitrary` is set exactly when the query has no `ORDER BY`**: SQL's unordered `LIMIT` takes any rows, which the
   tree requires to be said ([QT] §6.10 rule 2).
3. `WITH TIES` sets `ties` and requires `ORDER BY` (`Q8001`); the `Limit` is then directly above the `Sort`.
4. A query has at most one `ORDER BY`, one `LIMIT`/`FETCH` and one `OFFSET`, counting a parenthesised query's own
   (`Q8001`).

### 5.8 Operators and precedence

From lowest to highest; all binary operators are left-associative except the comparisons, which do not chain
(`a < b < c` is `Q8001`).

| Precedence | Operators | Tree |
|---|---|---|
| 1 | `OR` | `or` |
| 2 | `AND` | `and` |
| 3 | `NOT` | `not` |
| 4 | `IS [NOT] NULL`, `IS [NOT] DISTINCT FROM`, `IS [NOT] [NFC\|NFD\|NFKC\|NFKD] NORMALIZED` | `is_null`, `is_not_null` (rule 12); `not(same)`, `same`; `is_normalized` (rule 3) |
| 5 | `= <> < <= > >=` | `eq ne lt le gt ge` |
| 6 | `[NOT] BETWEEN a AND b`, `[NOT] IN (…)`, `[NOT] LIKE p [ESCAPE e]`, `[NOT] SIMILAR TO p [ESCAPE e]`, `~`, `~*`, `!~`, `!~*` | see below |
| 7 | `\|\|`, `@>`, `<@`, `<<`, `<<=`, `>>`, `>>=`, `&&`, `&`, `\|`, `#`, `&<`, `&>`, `-\|-`, `->`, `->>`, `#>`, `#>>`, `#-`, `?`, `?\|`, `?&` | `concat`, `contained_by`; the others by operand type (rule 10) |
| 8 | `+ -` | `add sub` |
| 9 | `* / %` | `mul div mod` |
| 10 | unary `-`, `+`, `~` | `neg` (a negated number is a constant, §2.6) ; `+` is nothing; `~` is `bitnot` |
| 11 | `::`, `a[i]`, `a[i:j]`, `(x).f`, `COLLATE c` | `Cast`, `element`, `slice` (rule 9), `Field` (rule 11); `COLLATE` is no node: the collation goes to the site that uses it (§4.2) |

1. `x BETWEEN a AND b` is `and(ge(x, a), le(x, b))`; `NOT BETWEEN` is `not` of that.
2. `x IN (a, b, …)` is `or(or(eq(x, a), eq(x, b)), …)` (one item: `eq(x, a)`), which has SQL's three-valued
   result; `NOT IN` is `not` of that. `x IN (query)` and `(x, y) IN (query)` are `In([x…], rel)` ([QT] §7.11);
   `NOT IN` is `not(In(…))`; under a collation `x IN (query)` is `x = ANY (query)` (§4.2 rule 7). A row constructor `(x, y)` anywhere else is a row (rule 11).
3. `x LIKE p` is `like(x, p, '')`; with `ESCAPE e` it is `like(x, p, e)`. **There is no default escape
   character**, as in standard SQL (PostgreSQL's default is `\`). `x SIMILAR TO p [ESCAPE e]` is
   `similar_to(x, p, e)` the same way, `''` without `ESCAPE`; `NOT SIMILAR TO` is `not` of that.
   `SUBSTRING(s SIMILAR p ESCAPE e)` is `substring_similar(s, p, e)`, also `''` without `ESCAPE`, which the
   function refuses (`R0006`): its pattern needs exactly two separators, the escape followed by `"`.
   `x ~ p` is `regexp_like(x, p)`, `x ~* p` is `regexp_like(x, p, 'i')`, and `x !~ p` and `x !~* p` are `not`
   of those; they bind as `LIKE` does, so `x ~ a || b` is `x ~ (a || b)` and `x ~ p = y` is
   `eq(regexp_like(x, p), y)`, and they do not chain (`a ~ b ~ c` is `Q8001`). A prefix `~` stays `bitnot`
   (rule 10). `NORMALIZE(s, NFD)` is `normalize(s, 'NFD')`: the form is a keyword, upper-cased into the text
   the function takes, and `NORMALIZE(s)` is `normalize(s)`, NFC; a string form, `normalize(s, 'nfd')`, is
   the plain call. `x IS [NOT] NFD NORMALIZED` is `is_normalized(x, 'NFD')` (under `not` when negated), and
   `x IS [NOT] NORMALIZED` is `is_normalized(x)`. An unquoted `nfc`, `nfd`, `nfkc` or `nfkd` in those places is
   the form, so a column of that name is quoted there.
4. `CAST(x AS T)` and `x::T` are `Cast(x, T?, strict)`: the target is nullable, because a nullable value casts
   only to a nullable type ([QT] §7.6) and the front end does not know whether `x` is one. A constant is the
   exception, read as a `T` where it can be (§5.9): `'2024-01-01'::date` is `Literal(date, …)`, `NULL::int64` is
   `Null(int64)`, `$1::int64` is `Param(0)`, and a constant that is not read so is `Cast(c, T, strict)`. A cast
   result assigned to a `NOT NULL` column is therefore refused (`Q3005`); `assert_not_null(CAST(x AS T))` is the
   non-null form.
5. `CASE WHEN c THEN v … [ELSE e] END` is `If([(c, v)…], e)`; `CASE x WHEN w THEN v …` compares with `eq(x, w)`.
   `ELSE NULL` is no `else`. A constant result takes the type of another result whose type is known.
6. `EXISTS (q)` is `Exists(rel)`; a parenthesised query as a value is `Scalar(rel)`.
7. **An exact number beside a float widens.** In `+ - * / %` and in each comparison `= <> < <= > >=` (those
   `BETWEEN`, `IN (…)` and a simple `CASE` are made of included), after the constants are typed (§5.9), an operand
   of an integer type (signed or unsigned, any width) or a `decimal` type beside one of a float type (`float32`,
   `float64`) is `Cast(x, float64?, strict)`, or `Cast(x, float64, strict)` when `x` is a constant or a parameter
   declared non-null; a `NULL` of an integer or decimal type becomes `Null(float64)`. The tree refuses the mix
   ([QT] §4.4 rule 4); PostgreSQL converts `int8` and `numeric` to `float8` implicitly, and so does TernDB's SQL.
   A decimal widens to the nearest `float64`, so `1.1 * 1e0` is not exactly `1.1`. An integer beside a decimal
   is not widened: it meets the decimal exactly ([QT] §4.4 rule 2). The cast's target is nullable for
   the reason of rule 4, so a widened value assigned to a `NOT NULL` column is `Q3005` until wrapped in
   `assert_not_null`. An `int64` beyond 2⁵³ is rounded to the nearest `float64`, as in PostgreSQL.
   1. The front end widens only where it knows both operands' types: a constant, a cast, a parameter whose
      type is decided, a column whose type the resolver gives, a grouping key (its expression's type), a core
      aggregate (`count` is `int64`; `sum` is `int128` over integers, `float64` over floats; `avg` is a decimal
      over integers and decimals, `float64` over floats; `var_*` and `stddev_*` are `numeric` over integers and
      decimals, `float64` over floats; `min`/`max` have the argument's type, [QT] §6.7 rule 4),
      and `-`, `coalesce` and arithmetic over such operands. Anything else is left as written, and validation
      decides.
   2. The exact operand is computed in its own type first, so `(2147483647 + 1) * 2.5e0` overflows (`R0001`)
      before it widens, while `2147483647 + 1 * 2.5e0` adds a widened `2147483647` to `2.5`. `avg` of an integer
      is a decimal, so it widens beside a float too.
   3. Nothing else widens: every other mix the tree refuses (`text`, `bool` or a temporal type beside a float)
      stays `Q3002`; `||` is not arithmetic.
   *Rationale: the user chose PostgreSQL's reading on 2026-11-19 (Q73).*
8. **Quantified comparisons.** `x op ANY (a)`, `x op SOME (a)` and `x op ALL (a)`, `op` one of `= <> < <= > >=`,
   compare `x` with every element of the array `a`, or with every row of a one-column query when the parenthesis
   opens one (`ANY (SELECT …)`; more than one column is `Q5009`). `ANY` is true when some comparison is true,
   else null when some is null, else false (so false over no elements); `ALL` is false when some comparison is
   false, else null when some is null, else true (so true over no elements); a null array gives null, as in
   PostgreSQL. Each operand is written once in the tree: with `c` the comparison of `x` with a row's element,
   `rows` the elements (`Unnest(Values(one, [], [[]]), u, Col(s, array))`, element `Row(u)`) or the query's rows,
   the test is `Scalar(Project(Aggregate(Project(rows, q, [c: op(x, elem)]), g, [], [decided: bool_or(q.c)
   (bool_and for ALL), nulls: count() FILTER is_null(q.c)]), p, [any: If([(g.decided, true), (gt(g.nulls, 0),
   null)], false)]))`, the item `all` with `not(g.decided)`, `false` and `true` for `ALL`; an array is first held
   as column `array` of one row: `Scalar(Project(Project(Values(one, [], [[]]), s, [array: a]), p,
   [any: If([(is_null(s.array), null)], test)]))`.
9. **Subscripts.** `a[i]` is `element(a, i)` ([QT] §2.13 rule 6: 1-based, `R0011` outside the bounds, not
   PostgreSQL's null, which `try_element(a, i)` gives); `a[i:j]` is `slice(a, i, j)`, clamped, `i` left out being
   `1::int64` and `j` left out `2147483647::int64`. Subscripts follow a primary, any number of them, as `::` does.
   Of a `jsonb` value `j[k]` is the same `element(j, k)`, which the tree reads as PostgreSQL's `jsonb`
   subscript ([QT] §2.16 rule 5.7: a missing key or index is null); a `NULL` or parameter subscript beside a
   value known to be `jsonb` is `text`, a subscript of one is known to be `jsonb` (rules 7 and 10), and its
   slices are refused (`Q3002`).
10. **An operator token can name several functions; its operands' types pick one**, as PostgreSQL picks an
   operator by its operands' types. After the constants are typed (§5.9 rule 2, so `c >>= '10.1.2.3'` reads the
   string as `c`'s type, and `b << 1` with `b` a bit string reads `1` as `int32`), with each operand's type known
   as in rule 7.1, the first column of the table that applies gives the function:

   | Token | A network operand | Else a range operand | Else a bit string or integer operand | Neither type known | Otherwise |
   |---|---|---|---|---|---|
   | `a << b` | `strictly_contained_by` | `strictly_left` | `shiftleft` | `strictly_contained_by` | `Q3002` |
   | `a >> b` | `strictly_contains` | `strictly_right` | `shiftright` | `strictly_contains` | `Q3002` |
   | `a <<= b` | `contained_by` | `Q3002` | `Q3002` | `contained_by` | `Q3002` |
   | `a >>= b` | `contains` | `Q3002` | `Q3002` | `contains` | `Q3002` |
   | `a @> b` | `contains_all` | `contains` | `contains_all` | `contains_all` | `contains_all` |
   | `a <@ b` | `contained_by` | `contained_by` | `contained_by` | `contained_by` | `contained_by` |
   | `a && b` | `overlaps` | `overlaps` | `overlaps` | `overlaps` | `overlaps` |
   | `a &< b` | `Q3002` | `not_extends_right` | `Q3002` | `not_extends_right` | `Q3002` |
   | `a &> b` | `Q3002` | `not_extends_left` | `Q3002` | `not_extends_left` | `Q3002` |
   | `a -\|- b` | `Q3002` | `adjacent` | `Q3002` | `adjacent` | `Q3002` |
   | `a & b` | `bitand` | `Q3002` | `bitand` | `bitand` | `Q3002` |
   | `a \| b` | `bitor` | `Q3002` | `bitor` | `bitor` | `Q3002` |
   | `a # b` | `Q3002` | `Q3002` | `bitxor` | `bitxor` | `Q3002` |
   | `~a` | `bitnot` | `bitnot` | `bitnot` | `bitnot` | `bitnot` |

   1. A **network operand** is one of type `inet`, `cidr`, `macaddr` or `macaddr8`; the network functions are
      [QT] §2.18's, the bit string ones [QT] §2.18 rule 3's, and the integer ones [QT] §7.12's integer bitwise
      functions. The call is the tree's to check, so `inet << macaddr`, `inet << 1`, `B'1' & 1` and
      `macaddr << 1` are `Q3002`; a `Q3002` in the table is the front end's, at the operator.
   2. `&&` is always `overlaps`: the tree's overlap of addresses, of arrays, and of ranges when they have values.
      `<@` is always `contained_by`; the tree's `contained_by` is the range function when an argument is a range,
      an array function when one is an array, and the network one otherwise, so `inet <@ cidr` is `<<=`. `@>` is
      `contains` beside a range and `contains_all` otherwise. A **range operand** is one of a type `range<T>`
      ([QT] §2.19); a range constructor call (`int4range(…)`, and `range(lo, hi)` with a bound of known type)
      and `+`, `-`, `*` and `range_merge` of ranges of one known type are known to be ranges, as rule 7.1 knows
      other types. Beside a range, a number constant on the other side of `@>` or `<@` is an element of the
      range's subtype (`r @> 3`, `3 <@ r`) and any other constant a range of the range's type (`r @> '[2,3)'`),
      as PostgreSQL reads them. A **multirange operand** (`multirange<T>`) is a range operand for this table:
      a column or cast of a multirange type, a named multirange constructor (`int4multirange(…)`),
      `multirange(r)` of a known range, `+`, `-` and `*` of multiranges of one known type, and `range_agg` and
      `range_intersect_agg` of a known value are known; `range_merge(m)` of a known multirange is a known range;
      a number beside `@>`/`<@` is an element of its subtype and any other constant a multirange of its type
      (Q273, Q274). The constructors' arguments are ranges of their range type, so `int4multirange('[1,3)')`
      reads the string as an `int4range`. `UNNEST(m)` of a multirange yields its ranges in order.
   3. Nothing is widened (rule 7): `bitand`, `bitor` and `bitxor` of two integers of different widths give their
      common type in the tree, as PostgreSQL's implicit casts do (`int16 & int64` is `int64`), and a shift count
      is an `int32` (an `int64` count is `Q3002`, as PostgreSQL's `integer << bigint`).
   4. On ranges `<<` and `>>` are `strictly_left` and `strictly_right` ([QT] §2.19 rule 5), as in PostgreSQL;
      `&<`, `&>` and `-|-` are tokens of their own, which have only the range readings.
   5. **`jsonb` operators** ([QT] §2.16 rule 5). `->`, `->>`, `#>`, `#>>`, `#-`, `?`, `?|`, `?&`, `@?` and `@@` are only
      `jsonb`'s, and `||`, `@>`, `<@` and `-` are `jsonb`'s when their left operand is known to be `jsonb`:

      | Token | Function | Right operand |
      |---|---|---|
      | `a -> k` | `jsonb_field` | a key (`text`) or an index (an integer) |
      | `a ->> k` | `jsonb_field_text` | as `->` |
      | `a #> p` | `jsonb_extract_path` | a path, `text[]` |
      | `a #>> p` | `jsonb_extract_path_text` | a path, `text[]` |
      | `a #- p` | `jsonb_delete_path` | a path, `text[]` |
      | `a ? k` | `jsonb_exists` | a key, `text` |
      | `a ?\| ks`, `a ?& ks` | `jsonb_exists_any`, `jsonb_exists_all` | keys, `text[]` |
      | `a @> b`, `a <@ b` | `jsonb_contains`, `jsonb_contained` | `jsonb` |
      | `a \|\| b` | `jsonb_concat` | `jsonb` |
      | `a - k` | `jsonb_delete` | a key (`text`), an index (an integer) or keys (`text[]`) |
      | `a @? p`, `a @@ p` | `jsonb_path_exists_opr`, `jsonb_path_match_opr` | an SQL/JSON path, `text` ([QT] §2.16 rule 5.8) |

      Each operand is typed by the operator, not by the other operand: a constant on the left is read as
      `jsonb`, and one on the right as the column says (a string beside `->`, `->>`, `?` or `-` is `text`, a
      number its own type, §2.6). `-` binds at level 8 with `+`, as in PostgreSQL; every other one at level 7.
      `#-` is one token, so `a #-1` is `a #- 1` (refused: `1` is no path), not `a # -1`; write `a # -1`, with
      a space, or `a # (-1)` for `bitxor` (Q153). The printer writes each function with two arguments
      as its token, its operands in the same contexts, so every reading prints back as itself. A run-time
      refusal of any of them is `R0006` (Q154).
   The binary tokens are one precedence level with `||` (level 7), left-associative, so `a & b << c` is
   `(a & b) << c` and `a + 1 << c` is `(a + 1) << c`; prefix `~` binds as unary minus (level 10), tighter than
   PostgreSQL's. The printer writes each of these functions with two arguments as its operator (`contained_by`
   as `<<=` beside an operand it knows to be a network value, else `<@`; `contains` as `@>` beside a range and
   `>>=` beside a network value), and `bitnot(x)` as `~x`; `strictly_left` and `strictly_right` are written as
   operators only beside an operand it knows to be a range, and `contains` beside neither a range nor a network
   value, as calls (`strictly_left(a, b)`), so every reading prints back as itself. A row is an operand of a known type that is no
   network, bit string or integer type, so `(a, b) && x` reads `&&` as `overlaps`, which the tree refuses on a record, and
   `(a, b) << x` is refused at the operator (both `Q3002`).
11. **Rows** ([QT] §2.15). `ROW(e, …)`, with any number of items, and `(e₁, e₂, …)`, with two or more, are
    `Record`s with fields `f1`, `f2`, …; `(e)` is `e` parenthesised, so a row of one item is written `ROW(e)`. Where
    a record type is the context — the other operand of a comparison or of `IS [NOT] DISTINCT FROM`, a cast to
    `row(…)` or a catalog record type, an assignment's target — a row of as many items takes that type's field
    names, and each item is typed as its field is (§5.9); two row constructors of one length compare field by field,
    each pair typed as two operands are. Rows of different lengths are refused by validation. `(x).f` is
    `Field(x, f)`, and `(x).f.g` reads on; `t.c` stays a column reference, as in PostgreSQL, and `(x).*` is a select-list or `RETURNING` item's every field, `Q8005` elsewhere (§3.8a rule 7).
12. **`IS [NOT] NULL` on a row** is ISO's: `ROW(a, b) IS NULL` is `and(is_null(a), is_null(b))`, and a value `x` of
    a known record type `{f, g}` is `and(is_null(Field(x, f)), is_null(Field(x, g)))`, a field of a null record
    being null; `IS NOT NULL` is the same with `is_not_null`. So a row of nulls is null, and a row with some nulls
    is neither null nor not null. A row of no fields is `true` for both; an operand whose type the front end does
    not know is `is_null(x)`. `x IS DISTINCT FROM y` is `not(same(x, y))` and `IS NOT DISTINCT FROM` `same(x, y)`
    ([QT] §3.1), so a null row is distinct from a row of nulls.

### 5.9 Constants take their type from context

A **constant** is a number, a negated number, a string, `NULL` or a parameter. Where its context gives a type `T`,
it is written as a value of `T` rather than of its own type (§2.6):

1. **Assignment**: an `INSERT` value, an `UPDATE`/`ON CONFLICT` `SET` value, a `DEFAULT`, a `VALUES` value (its
   column's type), a cast. A number that is not a value of a numeric `T` (out of range, or written with a point or
   an exponent into an integer type, so `2.0` too) is `Q8004`; a decimal with more digits after the point than `T`'s scale is rounded half away from zero, as a
   cast is ([QT] §7.6). A string is read from `T`'s text form, `Q8004` when it is not one. Where `T` is a
   domain, the constant is written as a value of the type the domain is over (through a domain over a domain, of
   the innermost's), so `'sad'` assigned to a domain over an enum is that enum's label; the domain's constraints
   are met where the value is assigned ([QT] §2.20 rule 2). A cast of a constant to a domain `d` stays a `Cast` to `d`, and
   `CAST(NULL AS d)` is `Cast(Null(T), d?)`, so it meets `d`'s `NOT NULL` and checks; a parameter is of type `d`
   itself (§2.7), and meets `d` where it is bound.
2. **Comparison**: a constant compared with, `BETWEEN`, `IN` or `LIKE` beside, `||`-joined to, or combined
   arithmetically with a column reference (or a cast or typed constant) takes that operand's type without
   nullability, when it is exactly a value of it; otherwise it keeps its own type. The same holds among
   `coalesce`'s arguments and `CASE` results.
3. `NULL` is `Null(T)`; without context it is `Q8007`. A string without context is `text`, and so is a string
   whose context is `varchar(n)` or `char(n)`: the store assignment, cast or PAD SPACE comparison it meets
   decides what its length does ([QT] §2.8 rules 2–4), so `INSERT` of `'abcdef'` into a `varchar(3)` is
   `R0009`, never a cut made here. Likewise a string whose context is `bit(n)` or `varbit(n)`, outside a cast, is
   the `varbit` it writes, so `INSERT` of `'10'` into a `bit(3)` is `R0010` and `WHERE b = '10'` compares every
   bit ([QT] §2.18 rule 3), as PostgreSQL's `bit_in` refuses a wrong length.
4. **A boolean context** gives `NULL` the type `bool`: written as the whole condition of `WHERE` (of a `SELECT`,
   `UPDATE`, `DELETE` or `ON CONFLICT … DO UPDATE`), `HAVING`, `JOIN … ON`, a searched `CASE`'s `WHEN`, an
   aggregate's `FILTER (WHERE …)`, or as an operand of `AND`, `OR` or `NOT`, it is `Null(bool)`. A filter keeps no
   row on it, and `NOT NULL` as an expression is `not(Null(bool))`, which is null. `NULL` anywhere else inside a
   condition (`NULL = 1`, `NULL IS NULL`, `NULL + 1 > 0`) still needs a context of rule 2 (`Q8007`).
   *Rationale: PostgreSQL accepts `WHERE NULL`; the user chose its reading on 2026-11-19 (Q75).*

*Rationale: the tree has no untyped constant and coerces implicitly only losslessly ([QT] §4.1), so `INSERT INTO t
(small) VALUES (1)` and `WHERE day = '2024-01-01'` would otherwise be type errors. Typing a constant by the
column beside it is what PostgreSQL's unknown-typed literals do, restricted to where the front end can see the
column.*

### 5.10 Functions

A call `f(args)` is `Call(f, args)` with `f` as written (folded), checked by validation ([QT] §7.12, `Q2007`), except:
the aggregates of §5.5; `now()` and `current_timestamp` (no parentheses), which are `statement_timestamp()`; and
`coalesce`, whose constants are typed by §5.9. The array functions of [QT] §2.13 rule 6 (`cardinality`,
`array_append`, `array_to_string`, …) are plain calls, and `array_agg` is an aggregate of §5.5 taking `DISTINCT`,
`ORDER BY` and `FILTER`; `UNNEST` and the set-returning `jsonb` functions are `FROM` items (§5.1 rule 1), not functions: a call of
`jsonb_each`, `jsonb_each_text`, `jsonb_object_keys`, `jsonb_array_elements` or `jsonb_array_elements_text` in
an expression is `Q8005`. `DISTINCT`, `ORDER BY` and `FILTER` on a function that is not an
aggregate are `Q8001`. A schema-qualified function name, `OVER` (window functions) and `WITHIN GROUP` are `Q8005`.

The datetime keywords of ISO/IEC 9075-2 read the front end's **session time zone** (`UTC` unless the caller sets
one) and pass it as the zone argument ([QT] §2.11 rule 7), so the tree stays free of session state:
`current_date`, `current_time[(p)]`, `localtime[(p)]` and `localtimestamp[(p)]` are `current_date(zone)`,
`current_time(p, zone)`, `localtime(p, zone)`, `localtimestamp(p, zone)`, `p` being 6 when not written;
`current_timestamp(p)` is `current_timestamp(p)`, and `current_timestamp` without `(p)` is
`statement_timestamp()`. `x AT TIME ZONE z` is `at_zone(x, z)` for a `timestamptz` or `timetz` `x` and
`from_zone(x, z)` for a `timestamp`; `x AT LOCAL` uses the session zone. `AT` binds tighter than `*` and looser
than unary minus, left to right; the front end decides by the type it knows `x` to have (§5.8 rule 7), taking a
constant `x` as a `timestamptz` and an `x` of unknown type as `at_zone`'s. `(s1, e1) OVERLAPS (s2, e2)` is
`overlaps(s1, e1, s2, e2)`; anything but two values on either side is `Q8001`. `EXTRACT(f FROM x)` is
`extract('f', x)`, a `numeric`, `f` a field name or a string (anything else `Q8001`). A constant argument of
`extract`, `date_part`, `date_trunc` (the unit and zone) and `make_*` takes the parameter's type: `text`, `int32`,
and `float64` for the seconds. The ISO forms
`POSITION(s IN t)`, `SUBSTRING(s FROM i FOR n)`, `OVERLAY(s PLACING r FROM i FOR n)`, `TRIM([LEADING | TRAILING |
BOTH] [c] FROM s)`, `x IS [NOT] JSON …`,
`TREAT(x AS t)`, `x IS OF (t)` and `NEW t(…)` are the [QT] §2.8–§2.20 functions of
those names; each is `Q8005` until its plan item (`docs/design/sql-types-plan.md`) lands. The multiset forms of
[QT] §2.14 rule 2 (decision Q264): `x [NOT] MEMBER [OF] m` is `member_of(x, m)`, `m [NOT] SUBMULTISET [OF] n`
`submultiset_of(m, n)`, both binding as `LIKE` does, and `m IS [NOT] A SET` `is_a_set(m)` (as `IS NULL`
binds), each under `not` when negated; `m MULTISET UNION [ALL | DISTINCT] n` and `m MULTISET EXCEPT [ALL |
DISTINCT] n` are `multiset_union(m, n)` and `multiset_except(m, n)`, looser than `||` and left to right, and
`m MULTISET INTERSECT [ALL | DISTINCT] n` is `multiset_intersect(m, n)`, binding tighter than `UNION` and
`EXCEPT` (ISO's `<multiset term>`); `DISTINCT` adds the argument `false`, and `ALL` is the default.
`cardinality`, `set`, `element` and `multiset_eq` are plain calls, and `collect`, `fusion` and `intersection`
aggregates of §5.5. `=` and `<>` stay `eq` and `ne`, refused on two multisets (`Q3006`): multiset equality is
written `multiset_eq(m, n)` (decision Q265). `POSITION(s IN t)` is
`position(s, t)`, `SUBSTRING(s FROM i [FOR n])` is `substring(s, i[, n])`, `OVERLAY(s PLACING r FROM i [FOR n])`
is `overlay(s, r, i[, n])`, and `TRIM([side] [c] FROM s)` and `TRIM(s)` are `trim(s, c, side)`, `c` a space
and `side` `'both'` when left out; each is also callable with commas. `left(…)` and `right(…)` are the
functions of those names although `LEFT` and `RIGHT` are join words.

The SQL/JSON path functions over `jsonb` ([QT] §2.16 rule 5.8) are plain calls whose constants are typed
`(jsonb, text, jsonb, bool)`. A `_tz` form takes two to four arguments (else `Q8001`); the front end adds
`vars` `'{}'` and `silent` `false` where they are left out, and then the session zone, so
`jsonb_path_exists_tz(j, p)` is `jsonb_path_exists_tz(j, p, '{}', false, zone)`. The printer writes a `_tz`
call of the session zone with its four arguments, and one of another zone in its tree form.

The ISO/IEC 9075-2 SQL/JSON forms ([QT] §2.16 rule 5.5) are calls of the functions of those names, each
clause an argument in the function's order: a behaviour or option as its lower-case word, a `RETURNING t` as a
null of type `t`, and `PASSING v AS n, …` as a record of fields `n` (folded) holding `v`, the empty record
without it. `v FORMAT JSON` (also `FORMAT JSON ENCODING UTF8`) on a value is `Cast(v, jsonb)` (Q284); after a
context item or a `RETURNING` type it is accepted and changes nothing.
1. `x IS [NOT] JSON [VALUE | ARRAY | OBJECT | SCALAR] [WITH | WITHOUT UNIQUE [KEYS]]` is `is_json(x, kind,
   unique)` (under `not`), `kind` `'value'` and `unique` false when left out. It binds as `IS NULL` does.
2. `JSON_VALUE(ctx, path [PASSING …] [RETURNING t] [b ON EMPTY] [b ON ERROR])` is `json_value(ctx, path,
   passing, t, on_empty, empty_default, on_error, error_default)`; `t` is `text` when left out, each `b` is
   `ERROR`, `NULL` or `DEFAULT expr` (the default cast to `t`, evaluated only for a row that takes it, [QT]
   §2.16 rule 5.5, Q288), and `NULL` when left out. In every form `ON
   EMPTY` comes at most once and before `ON ERROR`, which comes at most once; another order, or a behaviour
   the form does not take, is `Q8001`.
3. `JSON_QUERY(ctx, path [PASSING …] [RETURNING t] [wrapper] [{KEEP | OMIT} QUOTES [ON SCALAR STRING]] [b ON
   EMPTY] [b ON ERROR])`: `wrapper` is `WITHOUT [ARRAY] WRAPPER` (the default, `'without'`), `WITH
   CONDITIONAL [ARRAY] WRAPPER` (`'conditional'`) or `WITH [UNCONDITIONAL] [ARRAY] WRAPPER`
   (`'unconditional'`); `KEEP` is the default, and `OMIT QUOTES` with a wrapper is `Q8001`. `b` adds `EMPTY
   [ARRAY]` and `EMPTY OBJECT` to `JSON_VALUE`'s. Without `RETURNING`, `t` is `jsonb` for a context item the
   front end knows to be `jsonb`, else `json` (Q283).
4. `JSON_EXISTS(ctx, path [PASSING …] [{TRUE | FALSE | UNKNOWN | ERROR} ON ERROR])` is `json_exists(ctx, path,
   passing, on_error)`, `FALSE` when left out.
5. `JSON_OBJECT([[KEY] k {VALUE | :} v, …] [{NULL | ABSENT} ON NULL] [{WITH | WITHOUT} UNIQUE [KEYS]]
   [RETURNING t])` is `json_object(on_null, unique, t, k₁, v₁, …)` (`NULL ON NULL`, `WITHOUT` and `json` when
   left out); `JSON_ARRAY([v, …] [{NULL | ABSENT} ON NULL] [RETURNING t])` is `json_array(on_null, t, v…)`
   (`ABSENT ON NULL` and `json` when left out). `JSON_ARRAY(query)` is `Q8005`.
6. `JSON_SCALAR(v)` is `json_scalar(v)`; `JSON_SERIALIZE(j [RETURNING t])` is `json_serialize(j, t)`, `t`
   `text` when left out.
7. `JSON_ARRAYAGG(v [ORDER BY …] [{NULL | ABSENT} ON NULL] [RETURNING t]) [FILTER (WHERE c)]` and
   `JSON_OBJECTAGG(k {VALUE | :} v [{NULL | ABSENT} ON NULL] [{WITH | WITHOUT} UNIQUE [KEYS]] [RETURNING t])
   [FILTER (WHERE c)]` are the aggregates `json_arrayagg(v, on_null, t)` (`ABSENT ON NULL` when left out, the
   `ORDER BY` the call's order) and `json_objectagg(k, v, on_null, unique, t)` (`NULL ON NULL`); `OVER` is
   `Q8005`.
8. `JSON_TABLE(ctx, path [AS name] [PASSING …] COLUMNS (col, …) [{ERROR | EMPTY [ARRAY]} ON ERROR])` is a
   `FROM` item like `UNNEST` (§5.1 rule 1): an `Unnest` of `json_table(ctx, passing, plan)`, lateral, with an
   optional alias and column names, named `json_table` without an alias. A column is `name FOR ORDINALITY`;
   `name t [FORMAT JSON] [PATH p] [wrapper] [quotes] [b ON EMPTY] [b ON ERROR]`, a `json_query` column when `t`
   is `json` or `jsonb` or `FORMAT JSON` is written and a `json_value` column otherwise; `name t EXISTS [PATH
   p] [b ON ERROR]`; or `NESTED [PATH] p [AS name] COLUMNS (col, …)`. A column's path is `$."name"` when left
   out. A column's `ON ERROR` left out is the table's: `ERROR` when the table says `ERROR ON ERROR`, else
   `NULL` (`FALSE` for `EXISTS`). The table's is `EMPTY` when left out. The `AS name` of a path is read and
   unused; `PLAN (…)` is `Q8005`.

The ISO/IEC 9075-14 forms of the `xml` operators ([QT] §2.17 rule 4): `XMLPARSE(DOCUMENT | CONTENT x
[PRESERVE | STRIP WHITESPACE])` is `xmlparse('document' | 'content', x)` (either whitespace option, since the
value is the text as given); `XMLSERIALIZE(DOCUMENT | CONTENT x AS t [[NO] INDENT])` is `xmlserialize(kind,
x, indent)`, under `Cast(…, t)` unless `t` is `text`; both are also callable with commas. `XMLELEMENT(NAME
n [, XMLATTRIBUTES(v [AS a], …)] [, c, …])` is `xmlelement('n', Record(a: v, …), c, …)`, the record empty
without `XMLATTRIBUTES`; `XMLFOREST(v [AS a], …)` is `xmlforest(Record(a: v, …))`; a `v` without `AS` is
named by its column, and any other `v` without one is `Q8001`, as is `XMLATTRIBUTES` anywhere else.
`XMLPI(NAME t [, d])` is `xmlpi('t'[, d])`. `x IS [NOT] DOCUMENT` is `is_document(x)` (under `not`).
`xmlconcat`, `xmlcomment`, `xmltext` and `xml_is_well_formed` are plain calls and `xmlagg` an aggregate
taking `ORDER BY`. Names are identifiers, folded unless quoted, and reach the tree as written; the operator
maps them to XML names ([QT] §2.17 rule 4, decision Q123), so `NAME "a b"` writes `<a_x0020_b/>`. A
`[NO] INDENT` before `AS t` is `Q8001`.

The query forms ([QT] §2.17 rule 4). `PASSING [BY REF | BY VALUE] v [BY REF | BY VALUE] [AS n], …` names the
context item, the one value without `AS` (none, or two, is `Q8001`), and the variables, which are a record
`Record(n: v, …)`; `BY REF` and `BY VALUE` change nothing, since an `xml` value is its text. The path is typed
`text` and the context item `xml`, so an untyped string constant there is `xml` (decision Q299).
`XMLEXISTS(path PASSING …)` is `xmlexists(path, x, Record(…))`. `XMLQUERY(path PASSING … [RETURNING
CONTENT] [NULL | EMPTY ON EMPTY])` is `xmlquery(path, x, Record(…))`, with a fourth argument `TRUE` for `NULL
ON EMPTY`; `EMPTY ON EMPTY` is the default (decision Q292), and `RETURNING SEQUENCE` is `Q8005` (there is no
`XML(SEQUENCE)`). `xpath(path, x[, namespaces])` and `xpath_exists(…)` are plain calls. `XMLTABLE(
[XMLNAMESPACES(uri AS p, …),] row PASSING … COLUMNS c …, …)` is a `FROM` item (§5.1 rule 1) whose value is
`xmltable(row, x, Record(…), Record(p: uri, …), Record(c: col, …))`: a column `c FOR ORDINALITY` is
`Record()`, and `c t [PATH p] [DEFAULT d] [NOT NULL | NULL]` (the clauses in any order, each once, else
`Q8001`) is `Record(path: p, default: Cast(d, t)[, not_null: TRUE])`, `p` being the column's name as a string
and `d` `NULL` where left out. Two columns of one name are `Q2005`; `XMLNAMESPACES(DEFAULT uri)` is `Q8005`,
since an XPath 1.0 name without a prefix is in no namespace.

### 5.11 Set operations and WITH

1. `UNION`, `INTERSECT` and `EXCEPT` are `SetOp(op, all, select, inputs)` ([QT] §6.12); `INTERSECT` binds tighter.
   A chain of one operator with one `ALL` is flattened from the left into one `SetOp`. Output names are the first
   input's; `ORDER BY`/`LIMIT` follow §5.6 rule 3.
2. `WITH c [(names)] AS (q), … body` is `With(false, [CteDef(c, absent, rel)…], body)` ([QT] §6.13); each CTE is in
   scope in the later ones and the body, where `FROM c` is `CteRef(c, binder)`. A name twice in one `WITH` is
   `Q2004`. `WITH RECURSIVE` and `MATERIALIZED` are `Q8005`.

## 6. Transactions

| SQL | Request ([WIRE] §5) |
|---|---|
| `BEGIN [WORK \| TRANSACTION] [mode {, mode}]`, `START TRANSACTION [mode …]` | `Begin` with `TxnOptions` |
| `COMMIT [WORK \| TRANSACTION]`, `END` | `Commit` |
| `ROLLBACK [WORK \| TRANSACTION]`, `ABORT` | `Rollback` |
| `SAVEPOINT n` | `Savepoint(n)` |
| `RELEASE [SAVEPOINT] n` | `ReleaseSavepoint(n)` |
| `ROLLBACK [WORK \| TRANSACTION] TO [SAVEPOINT] n` | `RollbackToSavepoint(n)` |

1. A mode is `ISOLATION LEVEL l`, `READ ONLY` or `READ WRITE` (`TxnOptions.read_only`). `SERIALIZABLE` →
   `serializable`; `SNAPSHOT` and `REPEATABLE READ` → `snapshot`; `READ COMMITTED` and `READ UNCOMMITTED` →
   `read_committed`. Modes may be separated by commas or spaces; a mode given twice is `Q8001`. Fields not written
   are absent, taking the session's defaults ([WIRE] §5.2 rule 2).
   *Rationale: PostgreSQL's repeatable read is snapshot isolation, which TernDB calls by its name; reading
   uncommitted data is not a level TernDB has, and standard SQL lets a level be stronger than asked.*
2. The front end only names the request. Choosing the transaction handle, sending it, and running the other
   statements of the transaction on it are the client's.
3. `AND CHAIN` and `DEFERRABLE` modes are `Q8005`.

## 7. Errors

The front end's own codes are the `Q8…` group of `errors.md` §2. It also reports, before validation would, the
validation codes `Q2002` (no such table or alias in scope), `Q2003` (a known table has no such column), `Q2004`
(a name twice in one `FROM` or `WITH`), `Q3001` (a `VALUES` column without a common type) and `Q3013` (an aggregate
where none may be), `Q5002` (a statement `EXPLAIN` may not describe, §3.7), `Q6018` (`ADD VALUE … BEFORE` or
`AFTER`, §3.8), `Q6017` (a negative `CACHE`, §3.10 rule 2), and the tree's `Q1006` (nesting past the limit, §1 rule 8). Everything else is found by validation, with [QT] §11's codes.

| Code | When |
|---|---|
| `Q8001` | The parser met a token the grammar does not allow there, or the end of the text too early. |
| `Q8002` | A string, quoted identifier or block comment is not terminated. |
| `Q8003` | A character starts no token; a malformed number, parameter or escape; an empty quoted identifier. |
| `Q8004` | A constant that is not a value of its type: out of range, or a text that does not parse. |
| `Q8005` | A construct of SQL that the dialect does not have (§8). |
| `Q8006` | An unknown or refused type name, or a bad modifier (out of range, too large, or not an integer). |
| `Q8007` | The type of a `NULL`, parameter or `VALUES` column cannot be determined. |
| `Q8008` | An unqualified column belongs to more than one source. |
| `Q8009` | A column of a grouped query's input is read outside an aggregate and is not grouped by. |
| `Q8010` | A construct needs a table's columns (§1 rule 4), an enum's labels (§3.8 rule 2), a sequence's type or start (§3.10 rules 3–4) or a role's definition (§3.11), and they are not known. |
| `Q8011` | An `ORDER BY` or `GROUP BY` position out of range, or an `ORDER BY` that must name an output column and does not. |
| `Q8012` | A column list or `VALUES` row of the wrong length. |
| `Q8013` | An invalid table definition: two primary keys, a column twice, `NULL` and `NOT NULL`, two defaults; a sequence option given twice (§3.10 rule 1). |

## 8. Out of scope for 0.0.1

Each of these is refused with `Q8005` (or `Q8006` for a type), so a script that uses one fails before it runs:

- window functions (`OVER`, `WINDOW`), `WITHIN GROUP`, grouping sets (`ROLLUP`, `CUBE`, `GROUPING SETS`);
- nested-relation syntax: unions, relation-valued columns other than multisets, `Nest`;
- `WITH RECURSIVE`, `MATERIALIZED`, `LATERAL` before anything but a function of §5.1 rule 1, `NATURAL JOIN`,
  aliases on a parenthesised join, column aliases on a table, `ONLY`, table functions other than `UNNEST`,
  `JSON_TABLE`, `XMLTABLE`, `regexp_split_to_table`, `regexp_matches`, `jsonb_path_query` and the set-returning
  `jsonb` functions, set-returning functions outside `FROM`, `TABLE t`;
- `SELECT DISTINCT ON`, `SELECT INTO`, `IS TRUE` and
  kin, `ILIKE`, `BETWEEN SYMMETRIC`, `ORDER BY … USING`, `NULLIF`, the special syntax of
  `POSITION`, `SUBSTRING` and `TRIM`;
- `DEFAULT` as a `VALUES` or `SET` value, row assignments in `SET`, data-modifying CTEs, `RETURNING` with `old`;
- `CREATE TABLE AS`, `LIKE`/`EXCLUDE` in `CREATE TABLE`, identity options, `CREATE INDEX CONCURRENTLY`, index
  `NULLS`, view column lists, named types other than enums, composite types and domains (§3.8–§3.9), `DROP` of
  several objects, `ALTER` of anything but a table, a named type, a domain, a sequence or a role, `IF [NOT] EXISTS`
  on columns;
- `COMMIT AND CHAIN`, `DEFERRABLE` transactions, `SET`, `SHOW`, `COPY` (which the PostgreSQL listener reads
  itself, `pg-wire.md` §11), `PREPARE`, dollar-quoted
  strings, typed parameters other than by a cast or context, and source spans in envelopes (§1 rule 7).

These are features the tree or engine has (or will have) that the dialect does not spell yet; none needs a change
to the tree to add. The forms of roles and privileges that §3.11 rule 9 refuses are not in this list: most of them
would need the tree to grow (credentials, `PUBLIC`, column privileges, revoking a grant option or the grants made
from a privilege).

The types of §4.1, the constants of §2.5 and the ISO forms of §5.10 are specified, and arrive item by item as
`docs/design/sql-types-plan.md` orders them; a type name whose item has not landed is `Q8006`, and an array or row
constructor or one of those ISO forms is `Q8005`, as this list says, until then.
