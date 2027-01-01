# TernDB error codes

**Status:** normative, draft. This document is the one registry of every error code TernDB reports. The specs
cited below define *when* a code is raised; this file defines the code, its name and its flags. A spec that adds a
code adds its row here in the same commit.

The key words MUST, MUST NOT, SHOULD, SHOULD NOT and MAY are used as in RFC 2119.

*Rationale for a separate file: the codes come from five areas owned by four specs, and the wire carries all of
them unchanged. Putting the registry in `wire-protocol.md` would make the wire the owner of query, transaction and
storage codes it does not define; one neutral file is also what client libraries generate their error constants
from.*

## 1. Form

1. A **code** is one letter naming the area, then four decimal digits: `Q` query tree (validation, `query-tree.md`;
   the `Q6…` group is DDL validation, `ddl.md`; the `Q8…` group is the SQL front end, `sql.md`, raised in the
   client before a tree exists),
   `R` runtime (evaluation, `query-tree.md`), `T` transactions and isolation (`isolation.md`), `W` wire
   (`wire-protocol.md`), `D` storage (`on-disk-format.md`; the `D4…` group is opening a database, `c-api.md` §4),
   `C` the C ABI (`c-api.md`), `S` replication, backup and failover (`replication.md`). The first digit groups
   related codes within an area.
2. Every code has a **name**, unique across the registry, in `snake_case`. The name is an alias: specs, client
   libraries and server messages MAY use either, and they mean the same thing.
3. On the wire and across the C ABI, `ErrorEntry.code` carries the **code**, never the name (`wire-protocol.md`
   §8.1). Clients and tests match on the code.
4. Codes and names are never reused. A withdrawn code stays reserved, with its row kept and marked *withdrawn*.
5. **Retryable** (column R): the request, and for a `T` code the transaction, had no effect and MAY be re-run from
   its beginning (`isolation.md` §5.3). **Fatal** (column F): the connection is closed after the error
   (`wire-protocol.md` §8.1 rule 8). A code with neither mark is neither.
6. **SQLSTATE.** A code whose meaning has a standard SQLSTATE (ISO/IEC 9075-2's table of SQLSTATE values, or
   PostgreSQL's where ISO has none) names it at the end of its meaning. The PostgreSQL listener reports the
   SQLSTATE that `pg-wire.md` §9.2 gives every live code, which agrees with the one named here.

## 2. Query tree: validation (`Q`)

Raised by validation, in the phases of `query-tree.md` §11.2. None is retryable; none is fatal except `Q1005`
during the handshake.

| Code | Name | Meaning |
|---|---|---|
| `Q1001` | `malformed_encoding` | Truncated input, bad varint, payload length mismatch, trailing bytes. |
| `Q1002` | `unknown_kind` | Unknown or reserved node, type or enum ordinal for the negotiated version. |
| `Q1003` | `non_canonical_encoding` | Non-canonical encoding (`query-tree.md` §12.1). |
| `Q1004` | `invalid_utf8` | Invalid UTF-8 in a name or text value. |
| `Q1005` | `unsupported_tree_version` | Envelope version not supported or above the negotiated one; no common tree major. |
| `Q1006` | `nesting_too_deep` | Nesting deeper than the server's limit (at least 256). |
| `Q1007` | `invalid_json` | A `json` literal or parameter value is not a JSON text in canonical form (`query-tree.md` §3.5). |
| `Q2001` | `unknown_table` | Unknown table or view. |
| `Q2002` | `unknown_binder` | Unknown binder. |
| `Q2003` | `unknown_column` | Unknown column of a binder. |
| `Q2004` | `duplicate_binder` | Duplicate binder or duplicate CTE name. |
| `Q2005` | `duplicate_output_name` | Duplicate output name where unique names are required. |
| `Q2006` | `binder_not_visible` | Binder exists but is not visible here. |
| `Q2007` | `unknown_function` | Unknown function. |
| `Q2008` | `unknown_cte` | Unknown CTE. |
| `Q2010` | `unknown_tag` | Unknown union tag. |
| `Q2011` | `unknown_field` | Unknown record field. |
| `Q3001` | `type_mismatch` | Type mismatch (`expected`, `actual`). |
| `Q3002` | `no_matching_overload` | No overload matches. |
| `Q3003` | `ambiguous_overload` | Ambiguous overload. |
| `Q3004` | `condition_not_boolean` | Condition is not boolean. |
| `Q3005` | `unexpected_nullable` | Nullable value where a non-null one is required. |
| `Q3006` | `relation_equality` | `eq`/`ne` on a relation type; use `same`. |
| `Q3007` | `unorderable_type` | Ordering comparison on an unorderable type. |
| `Q3008` | `order_required` | Order required but the relation is a bag (`Limit`, `ties`, `ordinality`). |
| `Q3009` | `match_not_exhaustive` | Non-exhaustive or duplicated `Match` arm. |
| `Q3010` | `setop_incompatible` | `SetOp` inputs incompatible. |
| `Q3011` | `decimal_out_of_range` | Decimal precision or scale out of range, or a decimal literal with more than `p` digits (`query-tree.md` §7.3). |
| `Q3012` | `cast_not_permitted` | Cast not permitted. |
| `Q3013` | `misplaced_aggregate` | Aggregate or window function outside `Aggregate`/`Window`. |
| `Q3014` | `invalid_member_type` | Union payload not a record, or relation element not a record, union, scalar, array or relation (`query-tree.md` §2.5 rule 2); a range subtype that is not an orderable scalar (§2.19). |
| `Q3015` | `duplicate_member_name` | Duplicate or empty field or tag name in a type (`query-tree.md` §2.3, §2.4). |
| `Q3016` | `union_too_wide` | A union with no variants or more than 65,536 (`query-tree.md` §2.4: `1 ≤ k ≤ 65,536`). |
| `Q3017` | `invalid_literal` | A `Literal` whose type is not a non-null scalar (`query-tree.md` §7.3). |
| `Q3018` | `incomparable_type` | `eq`, `ne` or an ordering, grouping, an aggregate's `distinct`, a window partition, `Distinct` or set-operation comparison on `xml`, or on a structured type without an ordering, at any depth of the type (`query-tree.md` §3.2 rule 5, §2.17, §2.20). SQLSTATE 42883. |
| `Q3019` | `invalid_type_parameter` | A type parameter out of its range: a string or bit length, a datetime or `decfloat` precision, an interval qualifier or precision, an array bound (`query-tree.md` §2.7 rule 1). |
| `Q3020` | `literal_out_of_domain` | A `Literal` value that is not a value of its type (`query-tree.md` §2.7 rule 2). |
| `Q3021` | `unknown_collation` | A collation name that names no collation (`query-tree.md` §2.21). SQLSTATE 42704. |
| `Q4001` | `param_index_out_of_range` | Parameter index out of range. |
| `Q4002` | `param_unused` | Declared parameter never referenced. |
| `Q4003` | `param_type_mismatch` | Bound value's type differs from the declaration. |
| `Q4004` | `param_count_mismatch` | Wrong number of bound values. |
| `Q4005` | `null_param` | Null bound to a non-nullable parameter. |
| `Q4006` | `param_value_out_of_domain` | A bound value that is not a value of its parameter's type: too long for its length, not of a `char(n)`'s or `bit(n)`'s length, a non-canonical range (`query-tree.md` §2.7 rule 2). |
| `Q5001` | `invalid_recursion` | Invalid recursive CTE (non-linear, unstratified, mutual, missing column types). |
| `Q5002` | `node_not_allowed` | Node not allowed here (DML not at root, `Action` outside `returning`, an `Explain` or DDL statement as an `Explain`'s statement). |
| `Q5003` | `invalid_dml_target` | DML target is not a table, or column not writable. |
| `Q5004` | `no_conflict_target` | Conflict target matches no unique constraint or index. |
| `Q5005` | `duplicate_assignment` | Column assigned or listed twice. |
| `Q5006` | `correlated_join` | `Join` right input references the left input; use `Apply`. |
| `Q5008` | `invalid_window_frame` | Invalid window frame. |
| `Q5009` | `arity_violation` | Arity or required-field violation (empty items, missing `mark`, row width, `Scalar` width, `array_from` width). |
| `Q6001` | `ddl_parameters` | A DDL envelope declares parameters, or binds other than one empty tuple (`ddl.md` §3.1). |
| `Q6002` | `object_exists` | The name is already used in its namespace, or by another role or namespace. |
| `Q6003` | `unknown_object` | Unknown namespace, index, constraint, sequence, view, role or job. |
| `Q6004` | `unknown_type` | A named type reference names no catalog type (`query-tree.md` §12.3 kind 32). |
| `Q6005` | `invalid_stored_type` | A type that cannot be used where it is: a key component that is not orderable or encodable, a nullable primary-key column, a named type that is not a record or union, a recursive named type. |
| `Q6006` | `invalid_definition_expression` | A default, check, generated, index or fill expression that breaks `ddl.md` §2.12 or §3.3 (volatile where deterministic is required, a subquery, a parameter, more than one of default, generated and identity). |
| `Q6007` | `dependent_objects` | A drop or change would break dependent objects and `cascade` is not set, or cannot be cascaded. |
| `Q6008` | `retype_not_permitted` | No permitted conversion from the column's type to the new one, and no `using`. |
| `Q6009` | `missing_primary_key` | A table without a primary key. |
| `Q6010` | `not_in_transaction` | A statement that may not run inside an explicit transaction (`AwaitJobs`). |
| `Q6011` | `table_too_wide` | More than 65,535 columns or record fields, or a fixed area plus key beyond the on-disk limit. |
| `Q6012` | `schema_versions_exhausted` | The table's next schema version would exceed 65,535; rewrite the table. |
| `Q6013` | `foreign_key_mismatch` | Foreign-key columns do not match a unique key of the referenced table, or `set_null` on a non-null column, or a `retype_column` of a column a foreign key pairs with another to a type the other does not have (`ddl.md` §8.5 rule 8). |
| `Q6014` | `reserved_namespace` | DDL on an object in `sys`, `catalog` or `pg_catalog`, or dropping, renaming or giving `login` to the predefined role `terndb_replication` (`ddl.md` §2.10 rule 7). |
| `Q6015` | `insufficient_privilege` | The role lacks a privilege the statement needs, or does not own the object (`ddl.md` §2.10). Raised for every statement kind. |
| `Q6016` | `conflicting_alter_actions` | Two actions of one `AlterTable` change the same column. |
| `Q6017` | `invalid_sequence_options` | Sequence options that are inconsistent (zero increment, `min > max`, start outside the range). |
| `Q6018` | `type_change_not_permitted` | An `AlterType` change the type's kind does not take (`ddl.md` §2.13 rule 7), or an enum value placed `BEFORE` or `AFTER` another. |
| `Q6019` | `invalid_name` | A name that is empty, longer than 255 octets or not UTF-8. |
| `Q6020` | `circular_membership` | A role membership that would make a role a member of itself, directly or through others (`ddl.md` §2.10 rule 9). |
| `Q6021` | `privilege_not_applicable` | A `Grant` or `Revoke` of a privilege that does not apply to the object's kind (`ddl.md` §2.10 rules 3, 9). |
| `Q6022` | `row_cannot_fit` | A table whose smallest row (header, key, null bitmap, fixed-width columns, one offset per variable-width column) exceeds the 4,000-octet inline limit, so no row of it could ever be stored; raised by `CreateTable` and by `AlterTable` adding columns (`ddl.md` §2.2 rule 4, §2.13 rule 10). |
| `Q6023` | `column_retyping` | A `retype_column` of a column whose earlier retype is still `converting`: the conversion must finish first (`ddl.md` §2.13 rule 9, §8.5 rule 4). |
| `Q6024` | `column_filling` | A `retype_column` of a column that is still `filling`: its `fill_column` job must finish first (`ddl.md` §2.13 rule 11, §8.5 rule 5). |
| `Q6025` | `reserved_role_name` | A `CreateRole` or `AlterRole` renaming to `public`, `current_user`, `current_role` or `session_user`, the names a privilege's grantee gives meaning to (`ddl.md` §2.10 rule 10). |
| `Q7001` | `substrait_relation_unsupported` | Substrait relation not supported. |
| `Q7002` | `substrait_type_unsupported` | Substrait type not supported. |
| `Q7003` | `substrait_function_unmapped` | Substrait function not in the mapping. |
| `Q7004` | `substrait_version_unsupported` | Substrait plan version is not the one this release pins. |
| `Q8001` | `sql_syntax_error` | SQL text has a token the grammar does not allow there, or ends too early (`sql.md` §3–§6), or an `UPDATE` assigns one column more than once other than through subscripts (`sql.md` §3.3 rule 4). |
| `Q8002` | `sql_unterminated` | A string constant, quoted identifier or block comment is not terminated (`sql.md` §2). |
| `Q8003` | `sql_invalid_token` | A character that starts no token, a malformed number, parameter or escape, or an empty quoted identifier (`sql.md` §2). |
| `Q8004` | `sql_invalid_constant` | A constant that is not a value of its type: out of range, or a text that does not parse (`sql.md` §2.5, §2.6, §5.9). |
| `Q8005` | `sql_unsupported` | A construct of SQL that TernDB's dialect does not have (`sql.md` §8). |
| `Q8006` | `sql_invalid_type_name` | An unknown or refused type name, or a bad type modifier (`sql.md` §4). |
| `Q8007` | `sql_undetermined_type` | The type of a `NULL`, a parameter or a `VALUES` column cannot be determined, or a parameter is given two types (`sql.md` §2.7, §5.3, §5.9). |
| `Q8008` | `sql_ambiguous_column` | An unqualified column belongs to more than one source (`sql.md` §5.2). |
| `Q8009` | `sql_ungrouped_column` | A grouped query reads a column of its input outside an aggregate and does not group by it (`sql.md` §5.5). |
| `Q8010` | `sql_columns_unknown` | A construct needs a table's column list, an enum's labels, a sequence's type or start, or a role's definition, and the front end does not have it (`sql.md` §1 rule 4, §3.8, §3.10 rules 3–4, §3.11). |
| `Q8011` | `sql_order_not_in_select` | An `ORDER BY` or `GROUP BY` position out of range, or an `ORDER BY` that must name an output column and does not (`sql.md` §5.5, §5.6). |
| `Q8012` | `sql_column_count_mismatch` | A column list or `VALUES` row of the wrong length (`sql.md` §3.2, §5.3, §5.4). |
| `Q8013` | `sql_invalid_table_definition` | Two primary keys, a column given twice, `NULL` with `NOT NULL`, two defaults or two `COLLATE` clauses, of a table or a domain; a sequence option given twice (`sql.md` §3.4, §3.9, §3.10, §4.2). |
| `Q8014` | `sql_collation_conflict` | A collation conflict (`sql.md` §4.2): two different explicit `COLLATE`s in one expression, or a comparison, `LIKE`, `ORDER BY` or `GROUP BY` key, `DISTINCT`, set operation, `USING` or `IN` whose operands have different implicit collations and no `COLLATE` decides. SQLSTATE 42P21 (42P22 for an indeterminate collation). |
| `Q8015` | `sql_no_statement` | The SQL text of an `ExecuteSql` or `PrepareSql` holds no statement: it is empty, or only white space, comments and `;` (`wire-protocol.md` §4.7 rule 2). SQLSTATE 42601. |
| `Q8016` | `sql_multiple_statements` | The SQL text of an `ExecuteSql` or `PrepareSql` holds more than one statement (`wire-protocol.md` §4.7 rule 2). SQLSTATE 42601. |
| `Q8017` | `sql_transaction_control` | The SQL text of an `ExecuteSql` or `PrepareSql` is a transaction-control statement (`BEGIN`, `COMMIT`, `ROLLBACK`, a savepoint statement), which is a request of its own (`wire-protocol.md` §4.7 rule 3). SQLSTATE 25000. |

## 3. Query tree: runtime (`R`)

Raised during evaluation. None is retryable or fatal.

| Code | Name | Meaning |
|---|---|---|
| `R0001` | `arithmetic_overflow` | Arithmetic overflow, or a result outside its type's range (a string function's result past 2³¹ − 1 octets or code points, `query-tree.md` §2.8 rule 6). |
| `R0002` | `division_by_zero` | Division by zero. |
| `R0003` | `more_than_one_row` | More than one row for a scalar subquery or `single` join, or more than one element for `element` of a multiset (`query-tree.md` §2.14 rule 2). |
| `R0004` | `null_asserted` | `assert_not_null` on null, or an `xmltable` column declared `NOT NULL` left with no value and no default (`query-tree.md` §2.17 rule 4). |
| `R0005` | `recursion_limit` | Recursion bound exceeded. |
| `R0006` | `invalid_value` | A value does not convert (cast failure), or is out of a node's domain (negative limit, a null or negative window frame offset, a negative `lag`/`lead` offset, a negative `substring` length, an `overlay` start below 1, a `split_part` field 0, a `trim` side other than `both`, `leading` or `trailing`, a `chr` code that is no Unicode scalar value, a `get_byte`/`set_byte`/`get_bit`/`set_bit` index outside the binary string or a `set_bit` bit other than 0 or 1, an unknown `encode`/`decode` format or malformed `decode` input (`query-tree.md` §2.9 rule 5), an unknown regular-expression flag or `g` where the function does not take it (`flag` detail), a `regexp_*` `start`, `N`, `endoption` or `subexpr` out of its domain (`parameter` detail), an unknown normalization form (`form` detail), a `similar_to` or `substring_similar` escape of more than one character or ending its pattern, a `substring_similar` pattern without exactly two separators ("invalid use of escape character"), a `set_masklen` length outside its family's, network operands of two families for `bitand`, `bitor`, `sub` or `inet_merge`, a null range among the ranges of a multirange constructor (`query-tree.md` §2.19 rule 5), an `xpath` namespace mapping that is not two non-null texts, a null `xmltable` row path, namespace URI or column path), or names no time zone (`at_zone`, `from_zone`, `query-tree.md` §7.6). |
| `R0007` | `row_affected_twice` | A target row affected twice by one statement. |
| `R0008` | `sequence_exhausted` | `next_value` or an identity column would pass a non-cycling sequence's bound, or draws from one already exhausted (`ddl.md` §2.7 rules 4 and 6). |
| `R0009` | `string_data_right_truncation` | A value stored into a `varchar(n)`, `char(n)`, `varbinary(n)`, `binary(n)` or `varbit(n)` is longer than `n` beyond trailing spaces (or X'00') (`query-tree.md` §2.8 rule 2, §2.9, §2.18). SQLSTATE 22001. |
| `R0010` | `string_data_length_mismatch` | A `bit(n)` value stored of another length, or bitwise operands of different lengths (`query-tree.md` §2.18 rule 3). SQLSTATE 22026. |
| `R0011` | `array_element_error` | An array subscript outside the array's bounds; in a subscripted assignment, a null subscript, one below 1, or a null element where the element type is not nullable (`query-tree.md` §2.13 rule 6). SQLSTATE 2202E. |
| `R0012` | `array_data_right_truncation` | An array stored into, or cast to, an array type of smaller maximum cardinality (`query-tree.md` §2.13 rule 3). SQLSTATE 2202F. |
| `R0013` | `invalid_xml_document` | A text parsed as an XML document is not one (`query-tree.md` §2.17 rule 3). SQLSTATE 2200M. |
| `R0014` | `invalid_xml_content` | A text parsed as XML content is not well-formed (`query-tree.md` §2.17 rule 3). SQLSTATE 2200N. |
| `R0015` | `invalid_range_bounds` | A range whose lower bound is above its upper bound (`query-tree.md` §2.19 rule 1). SQLSTATE 22000. |
| `R0016` | `range_not_contiguous` | A range union or difference whose result is not one range (`query-tree.md` §2.19 rule 5). SQLSTATE 22000. |
| `R0017` | `invalid_regular_expression` | A `regexp_*` pattern, or the regular expression a `similar_to` or `substring_similar` pattern translates to, is not a valid one, uses a back reference or lookaround constraint, or would compile past the size limit; the `reason` detail names which (`query-tree.md` §2.8 rule 6). SQLSTATE 2201B. |
| `R0018` | `not_an_xml_document` | `xmlserialize(document …)` of a value that is not a document (`query-tree.md` §2.17 rule 4). SQLSTATE 2200L. |
| `R0019` | `invalid_json_path` | A text read as an SQL/JSON path (`query-tree.md` §2.16 rule 5) is not one: it does not lex or parse, uses `@` outside a filter or `last` outside an array subscript, names an unknown `like_regex` flag, or nests past the depth limit; the `offset` detail is the byte offset of the fault and the `reason` detail names it. A `like_regex` pattern that is not a valid regular expression is `R0017`. SQLSTATE 42601 (PostgreSQL's). |
| `R0020` | `sql_json_path_error` | Running an SQL/JSON path over a `jsonb` value raised an error (`query-tree.md` §2.16 rule 5.8): in strict mode a missing key, an accessor applied to the wrong kind of item or a subscript out of bounds; a non-numeric operand, a bad item method argument or cast, a datetime that does not read or a conversion that needs the time zone outside a `_tz` function; a `jsonb_path_match` result that is not one boolean; a variable `vars` does not hold, or `vars` not an object. The `reason` detail is PostgreSQL's condition name, which names its SQLSTATE: `sql_json_member_not_found` 2203A, `sql_json_array_not_found` 22039, `sql_json_object_not_found` 2203C, `sql_json_number_not_found` 2203B, `invalid_sql_json_subscript` 22033, `non_numeric_sql_json_item` 22036, `singleton_sql_json_item_required` 22038, `invalid_argument_for_sql_json_datetime_function` 22031, `invalid_datetime_format` 22007, `datetime_field_overflow` 22008, `invalid_time_zone_displacement_value` 22009, `invalid_parameter_value` 22023, `undefined_object` 42704, `feature_not_supported` 0A000. A division by zero in a path is `R0002` and a number past `numeric`'s range `R0001`, each with the same detail (Q242). The SQL/JSON query functions (`json_value`, `json_query`, `json_exists`, `json_table`; rule 5.5) raise the same code for a path that fails while it runs, as a soft error their `ON ERROR` handles, except for a variable `PASSING` does not give, which is always raised. |
| `R0024` | `more_than_one_sql_json_item` | `json_value`'s path, or `json_query`'s without a wrapper, yields more than one item (`query-tree.md` §2.16 rule 5.5); a soft error, which the call's `ON ERROR` handles. SQLSTATE 22034. |
| `R0025` | `no_sql_json_item` | `json_value`'s or `json_query`'s path yields no item under `ERROR ON EMPTY` (`query-tree.md` §2.16 rule 5.5). SQLSTATE 22035. |
| `R0026` | `sql_json_scalar_required` | `json_value`'s path yields an array or an object (`query-tree.md` §2.16 rule 5.5); a soft error. SQLSTATE 2203F. |
| `R0027` | `duplicate_json_object_key_value` | `json_object` or `json_objectagg` names a key twice `WITH UNIQUE KEYS`, or for a `json` result, which holds a name once (`query-tree.md` §2.16 rule 5.5). SQLSTATE 22030. |
| `R0029` | `invalid_xpath` | A text read as an XPath 1.0 expression by `xpath`, `xpath_exists`, `xmlexists`, `xmlquery` or `xmltable` (`query-tree.md` §2.17 rule 4) does not compile, uses a prefix its namespaces do not bind, or fails as it runs (an unbound variable, or a value that is not a node-set where one is needed, such as `xmltable`'s row path); the `offset` detail is the byte offset of the fault in the path and the `reason` detail names it. SQLSTATE 10000 (ISO's XQuery error class). |
| `R0030` | `more_than_one_xml_item` | An `xmltable` column of a type other than `xml` whose path gives more than one node for a row (`query-tree.md` §2.17 rule 4). SQLSTATE 21000 (PostgreSQL's). |
| `R0031` | `sequence_value_undefined` | `current_value` of a sequence the session has taken no value from, or `last_drawn_value` in a session that has drawn from no sequence or whose last one no longer exists (`query-tree.md` §7.12). The messages are PostgreSQL's: `currval of sequence "s" is not yet defined in this session`, `lastval is not yet defined in this session`. SQLSTATE 55000. |
| `R0032` | `sequence_value_out_of_bounds` | `set_value` of a value outside the sequence's `min` to `max` (`query-tree.md` §7.12); the message is PostgreSQL's, `setval: value v is out of bounds for sequence "s" (min..max)`. SQLSTATE 22003. |
| `R0033` | `invalid_datetime_format` | A PostgreSQL-wire text parameter of a `date`, `timestamp`, `timestamptz` or interval type is neither one of PostgreSQL's input forms nor TernDB's canonical form (`pg-wire.md` §8.5). SQLSTATE 22007. |
| `R0034` | `datetime_field_overflow` | A PostgreSQL-wire text parameter of a `date`, `timestamp`, `timestamptz` or interval type is well-formed but a field or the value is out of range: year 0, a month or day that does not exist, an hour past 24, a date before 4714-11-24 BC, an interval whose months or days pass `int32` or whose microseconds pass `int64` (`pg-wire.md` §8.5). SQLSTATE 22008. |
| `R0035` | `interval_field_overflow` | A PostgreSQL-wire text parameter of an interval type has a number whose whole part passes `int32`, or a qualified interval's value passes its leading field's precision (`pg-wire.md` §8.5). SQLSTATE 22015. |

## 4. Transactions and isolation (`T`)

Raised under the rules of `isolation.md` §5. Levels: SER serializable, SI snapshot, RC read committed.

| Code | Name | Raised when | Levels | R |
|---|---|---|---|---|
| `T1001` | `serialization_failure` | first-updater-wins conflict (`isolation.md` §4.2 rule 2 or 4, including a unique or referenced value found only through a commit after the snapshot, `ddl.md` §2.6 rules 3 and 5); validation failure (§4.3) | SI, SER | yes |
| `T1002` | `deadlock_detected` | the wait-for graph of row locks has a cycle; the victim aborts | all | yes |
| `T1003` | `lock_timeout` | a row-lock wait exceeded `lock_timeout`; a deferred foreign-key check found its referenced row locked by another live transaction at commit, which does not wait (`ddl.md` §2.6 rule 3), as did reconciliation with a unique key added during the transaction (`ddl.md` §6.4 rule 1) | all | yes |
| `T1004` | `schema_changed` | a DDL committed during its lifetime changed a part of a definition this transaction read (§5.6, `ddl.md` §6.3), a DDL statement of the transaction no longer applies to the newest committed catalog at its commit (`ddl.md` §9 rule 8), or a write would re-encode a row in an older schema version (`ddl.md` §5.4) | all | yes |
| `T1005` | `replica_lag_timeout` | `after` or `max_lag` not satisfied within `replica_wait_timeout` (§3.6) | replica | yes |
| `T1006` | `replica_conflict` | WAL replay needed to remove a structure or undo this replica transaction uses (§5.6) | replica | yes |
| `T1007` | `cancelled` | the client, an administrator or a shutdown cancelled it before commit | all | yes |
| `T1008` | `resource_exhausted` | memory (including every buffer-pool frame fixed, `details.frames`), undo space or disk full, or a snapshot past `max_snapshot_age` or `undo_retention_limit` (§5.5); the transaction is aborted | all | yes, after back-off |
| `T2001` | `commit_unknown` | the server cannot say whether the commit happened (e.g. it lost the WAL device mid-commit) | all | **no**: resolve first (§5.4) |
| `T2002` | `commit_not_confirmed` | a commit at `remote` or `remote_apply` waited `synchronous_commit_timeout` for its quorum; the transaction **is committed** on the primary (`replication.md` §6.4) | all | no |
| `T2003` | `token_not_in_history` | `after` names a commit this server's history does not contain, because a failover lost it (§3.6 R3, `replication.md` §8.3) | all | no |
| `T3001` | `unique_violation` | a unique constraint fails on data visible to the transaction | all | no |
| `T3002` | `check_violation` | a check constraint fails | all | no |
| `T3003` | `foreign_key_violation` | a foreign-key constraint fails | all | no |
| `T3004` | `not_null_violation` | a null is written to a `NOT NULL` column | all | no |
| `T4001` | `read_only_transaction` | a write in a read-only transaction or on a replica | all | no |

## 5. Wire (`W`)

Raised under the rules of `wire-protocol.md`, and by the PostgreSQL listener under those of `pg-wire.md` (which
names the code each of its failures takes). Section references below are to `wire-protocol.md`.

| Code | Name | Meaning | F | R |
|---|---|---|---|---|
| `W1001` | `malformed_message` | Malformed frame or message: bad reserved field or flag, unknown or wrong-direction type, payload length mismatch, non-canonical primitive | yes | |
| `W1003` | `message_too_large` | Frame larger than `max_frame_size`, or message larger than `max_message_size` | yes | |
| `W1004` | `out_of_order` | Message out of order for the handshake state | yes | |
| `W1005` | `no_common_wire_version` | No common wire protocol major version | yes | |
| `W1006` | `bad_request_id` | Request id zero, or not greater than every earlier one | yes | |
| `W1007` | `fragmentation_error` | Empty `MORE` frame, type change within a message | yes | |
| `W1008` | `bad_batch` | (client-side) The server sent a batch or a result type inconsistent with §6, including a truncated or non-canonical batch | yes | |
| `W2001` | `unknown_transaction` | Unknown transaction handle | | |
| `W2002` | `transaction_already_open` | Transaction handle already open | | |
| `W2003` | `transaction_aborted` | Transaction is aborted; only `Rollback`, `RollbackToSavepoint`, `Commit` accepted; also a `RollbackToSavepoint` after a retryable error, which rolled the transaction back past every savepoint (§5.5 rule 6) | | |
| `W2004` | `unknown_plan` | Shape digest not in the role's plan cache; resend the tree | | yes |
| `W2005` | `unknown_prepared` | Unknown prepared handle | | |
| `W2006` | `prepared_already_registered` | Prepared handle already registered | | |
| `W2007` | `result_type_changed` | Prepared statement's result type changed after a catalog change; handle released | | |
| `W2008` | `too_many_in_flight` | Too many in-flight requests on the connection | | yes |
| `W2010` | `status_horizon_passed` | `txid` older than `status_horizon` (`isolation.md` §5.4) | | |
| `W2011` | `invalid_option` | Invalid or misplaced option (out-of-range value, `implicit` with `txn ≠ 0`) | handshake only | |
| `W2012` | `unknown_savepoint` | Unknown savepoint | | |
| `W2014` | `row_not_encodable` | A single row exceeds an encoding limit (§6.3.8) or `max_message_size` | | |
| `W2016` | `too_many_transactions` | Too many open transactions on the connection | | |
| `W2018` | `unsupported_request` | A request this server does not support; like any error in a transaction it aborts it (§5.3). Every server implements savepoints (§5.5); a server at wire 1.1 or later that serves no replication answers the replication requests (`replication.md` §2.3) with it (§2.2 rule 6) | | |
| `W2019` | `portal_cannot_be_run` | (PostgreSQL listener only, `pg-wire.md` §7 rule 4) A portal that has run and returns no rows — a transaction-control, `SET`, `RESET` or DDL statement, or DML without `RETURNING` — executed again. SQLSTATE 55000 | | |
| `W2020` | `unknown_portal` | (PostgreSQL listener only, `pg-wire.md` §7) A portal that does not exist, or that ended with its transaction, named by `Describe` or `Execute`. SQLSTATE 34000 | | |
| `W2021` | `invalid_binary_parameter` | (PostgreSQL listener only, `pg-wire.md` §8.5) A binary `Bind` parameter whose octets are no value in its type's binary form: octets left over, a bad `numeric` sign, scale or digit, a malformed array header or element. SQLSTATE 22P03, or PostgreSQL's own for the case (`pg-wire.md` §8.5) | | |
| `W2022` | `copy_not_served` | (PostgreSQL listener only, `pg-wire.md` §11) A COPY the listener does not serve: `FORMAT binary`, or a file or program in place of `STDIN`/`STDOUT`. SQLSTATE 0A000 | | |
| `W2023` | `bad_copy_data` | (PostgreSQL listener only, `pg-wire.md` §11 rule 4) COPY data that cannot be read: a row wider or narrower than the columns, an unterminated CSV quoted field, a backslash ending a line, a zero byte, or invalid UTF-8. SQLSTATE 22P04 | | |
| `W2024` | `copy_failed_by_client` | (PostgreSQL listener only, `pg-wire.md` §11 rule 3) The client ended `COPY … FROM STDIN` with `CopyFail`. SQLSTATE 57014 | | |
| `W2025` | `copy_syntax` | (PostgreSQL listener only, `pg-wire.md` §11 rule 1) A COPY statement that does not parse, names an unknown option, or whose `TO STDOUT` query is not one statement returning rows. SQLSTATE 42601 | | |
| `W2026` | `bad_copy_option` | (PostgreSQL listener only, `pg-wire.md` §11 rule 2) A COPY option with a value it cannot take: an unknown format, a delimiter, quote or escape that is not one one-byte character, or a combination PostgreSQL refuses. SQLSTATE 22023 | | |
| `W2017` | `union_not_encodable` | *Withdrawn*: a union wider than 65,536 variants is now refused by validation (`Q3016`) | | |
| `W3001` | `authentication_failed` | Authentication failed | yes | |
| `W3002` | `no_auth_method` | No acceptable authentication method | yes | |
| `W3003` | `tls_required` | Plaintext connection on TCP | yes | |
| `W3004` | `unknown_database` | Unknown database | yes | |
| `W4001` | `shutting_down` | Server shutting down (in `Goodbye`, and for a request after it); retryable on another connection | | yes |
| `W4002` | `idle_timeout` | Idle connection closed (in `Goodbye`) | | |

## 6. Storage (`D`)

Raised under the rules of `on-disk-format.md`. None is retryable.

| Code | Name | Meaning |
|---|---|---|
| `D1001` | `data_corrupted` | A checksum or structural check failed; the server stops serving the object (`isolation.md` §8, `on-disk-format.md` §3.1). |
| `D2001` | `key_too_long` | An encoded key longer than 1,024 bytes (`on-disk-format.md` §3.6). |
| `D2002` | `entry_too_large` | An entry cannot be brought within 4,000 bytes by moving columns out of line (§4.7), or the new overflow chains of one row write would hold more than 60 MiB (§4.8 rule 5). |
| `D2003` | `wal_record_unwritable` | A WAL record or mini-transaction the format cannot express: a field past its width, a flag its kind cannot carry, or more bytes than one segment holds (§6.2 rule 2, §6.3, §6.4). |
| `D3001` | `format_unsupported` | The database's format is newer than this release, or a feature flag it does not know is set (§7.2, §3.10); the open is refused. |
| `D3002` | `format_read_only` | A write to a database opened read-only because its format is older than this release can write (§7.2). |
| `D3003` | `clone_unsupported` | An on-disk clone on a filesystem without reflink (§8.4). |
| `D4001` | `database_locked` | Another process, or another open in this one, holds the database's `CONTROL` lock (§2 rule 4; `c-api.md` §4.2). |
| `D4002` | `database_not_found` | Open with `create = never` of a directory that holds no database (`c-api.md` §4.2). |
| `D4003` | `database_exists` | Open with `create = always`, or a snapshot or clone into a directory, that already holds a `CONTROL` (`c-api.md` §4.2, §4.4). |
| `D4004` | `io_error` | A file of the database could not be read, created or synced (`details.errno`, `details.file`). |

## 7. C ABI (`C`)

Raised by `libterndb` itself under the rules of `c-api.md`, never sent on the wire. None is retryable or fatal.

| Code | Name | Meaning |
|---|---|---|
| `C1001` | `invalid_handle` | A freed handle, or a handle of the wrong kind (checked in debug builds, `c-api.md` §2.4). |
| `C1002` | `invalid_argument` | A NULL where one is required, an out-of-range index or value, an unknown or inapplicable configuration key. |
| `C1003` | `wrong_thread` | A blocking call from an engine thread: the log sink or an allocator function (`c-api.md` §2.3). |
| `C1004` | `concurrent_use` | A connection, or a transaction or statement of it, used by two threads at once. |
| `C1005` | `invalid_state` | A call that the handle's state does not allow yet (result counts before the end, an operation's error while pending, a second `terndb_init` with other arguments). |
| `C1006` | `closed` | A call on a handle whose connection or database has been closed. |
| `C1007` | `not_supported` | An operation the database's mode does not support (snapshot or promotion of a disk-mode database), or one this release of the library lacks (clone, promotion, network mode and the others of `c-api.md` §4.2 rule 10, `details.reason` naming it). |
| `C1008` | `not_initialized` | A call before `terndb_init`. |
| `C1009` | `abi_mismatch` | The caller's header is of another ABI major, or a newer minor, than the library. |
| `C2001` | `out_of_memory` | The allocator returned NULL outside any transaction, or an open was asked to keep in memory mode a database on disk that does not fit in the machine's memory (`details.needed`, `details.memory` in octets; `on-disk-format.md` §8.3). |

## 8. Replication (`S`)

Raised under the rules of `replication.md`, on replication connections (§2.1 there) and by the administrative
promotion of a replica. A request that fails with one of them ends its stream; none is fatal to the connection.
Section references below are to `replication.md`.

| Code | Name | Meaning | R |
|---|---|---|---|
| `S1001` | `not_primary` | The node is not the primary of its term, or is a fenced old primary; on a fenced primary every new transaction gets it (§5.1, §10.4) | yes, on another node |
| `S1002` | `database_mismatch` | The peer's `db_uuid` is not this database's (§3, §5.1) | |
| `S1003` | `history_diverged` | The replica's history does not agree with the primary's at `start_lsn`, or a requested history file is unknown; rewind or re-seed (§1.2, §5.1, §10.6) | |
| `S1004` | `wal_unavailable` | The WAL at `start_lsn` is in neither `wal/` nor `archive/` (§5.1, §5.7) | |
| `S1005` | `wal_format_unsupported` | The primary's WAL format is above what the replica can apply (§5.1, §11) | |
| `S1006` | `replication_not_permitted` | The role is neither a superuser nor a member of `terndb_replication` (§2.2) | |
| `S1007` | `too_many_replicas` | `max_replicas` streams are already open (§5.1) | yes |
| `S1008` | `stale_term` | A `Fence` whose term does not exceed the node's fence term (§10.2); `details.fence_term` | |
| `S1009` | `connection_in_replication_mode` | A non-replication request on a replication connection, a replication request on another connection, or a second replication stream (§2.1) | |
| `S2001` | `unknown_slot` | The named slot does not exist and `create_slot` is false (§5.1) | |
| `S2002` | `slot_in_use` | The slot, or the synchronous replica name, is held by another stream (§4.2, §5.1, §6.2) | |
| `S2003` | `slot_invalidated` | The slot fell more than `max_slot_wal_keep` behind and no longer retains WAL (§5.8) | |
| `S3001` | `fence_quorum_unreached` | Promotion could not fence `n − k + 1` members of the synchronous set within `promotion_timeout`, or `fence_command` failed (§10.2) | |
| `S3002` | `not_most_advanced` | A fenced member has flushed more WAL than the candidate; `details.member` names it (§10.2) | |
| `S3003` | `term_exhausted` | A new term would exceed 65,535 (§1.2) | |
| `S3004` | `not_a_replica` | Promotion asked of a node that is not a replica (§10.2) | |
