# The SQL layer

**Status:** describes layout version 1 as it stands after story S9
(2026-10-20): the layout of stories S2 to S6c (the key store, index builds
outside the step, schemas per tenant, records, counters and the outbox, the
language axis, the blind table), made whole at version 1. Nothing is
released, so every earlier shape was replaced in place (AD-34), and version
1 is final: a later layout is a recorded step from it.

This is the contract between `defiant-storage-sql` and the engine backends
that sit on it. The port's meaning is `defiant-storage`'s
(`documentation/model.md`, `documentation/query.md` there); this page says how
it is laid out in tables and statements, and what a dialect and an executor
must do.

## 1. Names

No identifier is built from caller text. Every identifier is one of:

| Form | What |
| --- | --- |
| `dss_schema`, `dss_counter`, `dss_type`, `dss_name`, `dss_entity`, `dss_draft` | six of the ten tenant tables |
| `dss_record`, `dss_seq`, `dss_outbox`, `dss_outbox_id` | the other four: records, counters and the outbox |
| `dss_w` | the savepoint every write sets after its `BEGIN` |
| `dss_type_tno`, `dss_entity_rid` | their unique indexes |
| `tN_e`, `tN_s`, `tN_r`, `tN_n` | type N's entity, state, revision and newest-state tables |
| `tN_gG`, `tN_cG` | type N's item versions and current items of group G |
| `tNp` | unique index on `tN_e (pid)` |
| `tN_iG_C` | index on `tN_cG (vC, lang, ent)` for an indexed field |
| `tN_pA_B` | index on `tN_c0 (vA, vB, lang, ent)` for a declared index over two root fields |
| `tN_jG_C` | index on `tN_gG (vCs)`, the subject of a personal field |
| `tN_b` | type N's blind table (AD-14), for a type with a personal field |
| `tN_bm`, `tN_bs` | indexes on `tN_b (fld, mac)` and `tN_b (subject)` |
| `vC`, `vCs`, `vCf` | column C of a group, its subject column (personal), and its folded copy (current tables, a text that is not personal) |
| fixed column names | `rid pid creator created rev last_item srclang srev seq pub del actor at cseq who why langs stamp ent lang item vfrom vto parent ord id version last_row last_type last_cseq name tno decl grp col role kind type base body fld subject mac kid norm ns rkey last kept stream fmt lease fails parked` |
| `aK` | a table alias in one statement |
| `dsk_schema`, `dsk_counter`, `dsk_key`, `dsk_ledger`, `dsk_sealed`, `dsk_secret`, `dsk_ledger_seq` | the key store's tables and index (section 8), never in a data store |
| `subject secret last_seq` | the key store's column names |

N is the type's number, given out by `dss_counter.last_type` the first time a
type is declared; G and C are the port's stable group and column numbers
(`GDEFSTOR_FieldInfo`). The longest name is 34 bytes, within every engine's
limit (Postgres, 63). `gdefssql_sb_ident()` refuses anything that is not
`[a-z][a-z0-9_]*` within the dialect's limit, so even a defect elsewhere cannot
splice caller bytes in as a name. Each name is quoted with the dialect's quotes
and, for a tenant with a qualifier (a Postgres schema), written after it.

`dss_name (tno, grp, col, role, name, kind)` maps every generated table,
column and index to what it holds: `role` is 1 entity, 2 state, 3 revision,
4 newest state, 5 item versions, 6 current items, 7 value column, 8 subject
column, 9 field index, 10 subject index, 11 the entity lookup `tNp`, 12 one of
the tenant tables' two indexes (`tno` 0; `col` 0 `dss_type_tno`, 1
`dss_entity_rid`), 13 the blind table, 14 its MAC index, 15 its subject index
(the last three at `grp` 0, `col` 0), 16 one of the tenant tables of story S6a
(`tno` 0, `grp` 0; `col` 0 `dss_record`, 1 `dss_seq`, 2 `dss_outbox`, 3
`dss_outbox_id`), 17 an index over two root fields (`grp` 0; `col` is the
first column times 65536 plus the second). `kind` is a value column's logical
type, plus 256 for a personal field, and an index's 0 once it is built, 512
while it is pending (section 3).

## 2. Tables

Per tenant:

| Table | Columns | Key |
| --- | --- | --- |
| `dss_schema` | `id`, `version` (1) | `id` |
| `dss_counter` | `id`, `last_row`, `last_type`, `last_cseq` | `id` |
| `dss_type` | `name` TEXT, `tno`, `decl` BYTES (the port's declaration text) | `name` |
| `dss_name` | as above | `tno, grp, col, role` |
| `dss_entity` | `pid` REFERENCE, `rid`, `tno` (derived) | `pid` |
| `dss_draft` | `pid` REFERENCE, `type` TEXT, `base`, `body` BYTES, `stamp` TEXT | `pid` |
| `dss_record` | `ns` TEXT, `rkey` TEXT, `body` BYTES, `stamp` TEXT: a record (model.h) | `ns, rkey` |
| `dss_seq` | `kind` (1 a counter, 2 an outbox stream), `name` TEXT, `last` (the committed value), `kept` (the counter's floor) | `kind, name` |
| `dss_outbox` | `stream` TEXT, `seq`, `pid` REFERENCE, `fmt` TEXT, `body` BYTES, `lease` (ms, 0 never claimed), `fails`, `parked` BOOLEAN | `stream, seq` |
| `dss_outbox_id` | `pid` REFERENCE, `stream` TEXT, `seq`: each outbox row by public id | `pid` |
| `dss_copywant` | `chain` TEXT: a fallback chain saved language copies are wanted for | `chain` |
| `dss_copylang` | `tno`, `lang` TEXT, `translated`, `source` BOOLEAN: a language a type has been written in | `tno, lang` |
| `dss_copy` | `tno`, `cno`, `chain` TEXT, `cols` TEXT (the field ids held), `cursor` (the last record built), `ready`, `dropped` BOOLEAN | `tno, cno` |

`dss_record`, `dss_seq`, `dss_outbox` and `dss_outbox_id` are truth, all of
them: `rebuild` never touches them. The three `dss_copy...` tables serve the
saved language copies, which are derived: `rebuild` recomputes `dss_copylang`,
makes every copy of `dss_copy` again under a new number and keeps the chains of
`dss_copywant`. None of the seven has a secondary index: a record is read and listed by its key, a counter by its
key, a claim by the stream's prefix of the outbox's key (and its live-lease
check reads the stream's undelivered rows, which delivery deletes), and a
delivery or a failure finds its row through `dss_outbox_id`.

Per type N, truth:

| Table | Columns | Key |
| --- | --- | --- |
| `tN_e` | `rid`, `pid`, `creator` (NULL for the system), `created`, `rev` (highest), `last_item`, `srclang` (the source language, written once with revision 1; empty before it) | `rid` |
| `tN_s` | `rid`, `seq`, `pub`, `del`, `actor`, `at` | `rid, seq` |
| `tN_r` | `rid`, `rev`, `cseq`, `who`, `at`, `why`, `langs` (the languages it changed, `de,fr`), `stamp` TEXT | `rid, rev` |
| `tN_gG` | `ent`, `lang`, `item`, `vfrom`, `vto` (NULL while open), `parent`, `ord`, `srev` (the source revision a translation was made from, else 0), `vC`... | `ent, lang, item, vfrom` |

and derived, written in the same transaction and rebuilt from the truth by
`rebuild`:

| Table | Columns | Key |
| --- | --- | --- |
| `tN_n` | `rid`, `pub`, `del`: the newest state | `rid` |
| `tN_cG` | `ent`, `lang`, `item`, `vfrom`, `parent`, `ord`, `srev`, `vC`..., `vCf`...: the open versions | `ent, lang, item` |

Beside each TEXT value column `vC` of a current table that is not personal is
`vCf`, a TEXT holding the value folded by `gdefstor_text_fold()`: what
`CONTAINS` and `STARTS_WITH` compare (section 5). It costs each such text a
second copy in the current tables, one fold at each write, and a column against
the engine's column limit, which a declaration counts. It is derived, so a
truth table never has it, a snapshot never carries it, and a personal value is
never copied. No record in `dss_name` names it: a value column of kind TEXT
implies it.

**Unicode upgrades.** Unicode's stability policies keep the folding and the
normal forms of assigned characters unchanged, so a folded copy written under
an older version of the Unicode data still matches. Only a text that held
unassigned code points when it was saved can differ, until its type's current
tables are rebuilt (`rebuild`).

and, for a type with a personal field (retired ones included), the blind
table, which is truth while its subject exists and is not rebuilt:

| Table | Columns | Key |
| --- | --- | --- |
| `tN_b` | `ent`, `item`, `vfrom` (the version it indexes), `fld` (the field's id), `subject` REFERENCE, `mac` BYTES (32), `kid`, `norm`, `lang` | `ent, item, vfrom, lang, fld` |

A MAC is in this table and in no other: never a column of `tN_gG`, `tN_cG` or
`tN_r`.

**Schema stamps (story S11).** `stamp` holds the schema stamp of a revision,
a draft or a record (model.h, `<component>/<version>`), exactly as the port
gave it, in every `tN_r`, `dss_draft` and `dss_record` row. It is part of the
version-1 layout (AD-34: a layout changes in place until the first release),
never a step from it.

**Languages (story S6a2).** Every item version, current item and blind row
holds a language in `lang` (TEXT, with the dialect's collation, so tags
compare by bytes): empty for a shared item, which holds the source
language's translatable values; a tag for that language's translation of the
item (its translatable values and list markers, no parent and no order) and
for the items of its own per-language lists. There are no separate
translation tables: a group's rows are either shared or per language, so the
keys and indexes serve both. `srclang` on the entity row says which language
the shared values are in. Every revision row holds the languages
it changed in `langs`. The language is a column, never a table or a column
per language, so nothing here limits how many a tenant uses. The group and
current keys lead with `ent, lang`, so one language's items of an entity are
read by the key without the others'; item ids are the entity's across its
languages, so `item` names one item in every language. A field's index is
`(vC, lang, ent)`: an equality (or `in`) in one language seeks the value and
the language together and reads only that language's entries; a range reads
the entries in the range of every language that has them. The value leads
rather than the language because an index that began with the language
offers the sort's join (`ent = ? AND lang = ?`) a covering search on the
language alone, which SQLite prefers to the key, reading a whole language
for each entity sorted.

**Saved language copies** (model.h). A copied field (translatable, indexed,
not personal, not retired) has a column in `tN_lG`, keyed `cno, ent, item`,
beside its folded column for a text, and the index `tN_kG_C` on
`tN_lG (cno, vC, ent)`. The table and columns are made by the declaration
whether or not a copy is asked for; which copies there are is data
(`dss_copy`), so wanting, building and purging copies runs no DDL. The copy
number, from `dss_counter.last_copy`, is never given out twice. A dialect's
`index_nulls_first` word makes the current field index serve the order that
puts no value first, which a sort over the current tables asks for when a
query's order reaches no copy.

Group 0 is the root group; a multiple scalar field is a one-column group whose
column is 0. A personal field's value column holds the ciphertext (BYTES) and
`vCs` its subject. The draft table is per tenant, not per type, because the
port names a draft by public id alone and a draft can reserve an id that has
no entity yet.

Rows are numbered by `dss_counter.last_row`, the commit sequence by
`last_cseq`: a counter row read and advanced inside the write, the same way on
every engine. No identity column, sequence or last-insert id is used.

## 3. Schema steps

A step is one of three forms, and nothing else:

```
CREATE TABLE IF NOT EXISTS t (c TYPE [NOT NULL], ..., PRIMARY KEY (k, ...))
ALTER TABLE t ADD COLUMN c TYPE
CREATE [UNIQUE] INDEX IF NOT EXISTS i ON t (c, ...)
```

Each is recorded in `dss_name` in the same transaction, and a step whose record
exists is not taken again: declaring the same tree twice runs no DDL, and
adding a field runs one `ADD COLUMN` on its truth table and one on its current
table (and, for a personal field, the same for its subject column; for a text
that is not personal, one more `ADD COLUMN` on the current table, for the
folded copy). Nothing is
dropped, renamed or retyped: a retired field's column stays, an index whose
field is no longer indexed stays, and a column recorded with another kind than
the declaration gives is `GDEFSTOR_ERR_CORRUPT`, never a conversion. A
declaration that would exceed the dialect's column limit is
`GDEFSTOR_ERR_LIMIT` before any DDL runs. The first write of a tenant in a
backend's life creates the thirteen tenant tables (`IF NOT EXISTS`) in a
transaction of its own, then checks `dss_schema.version`: another version is
refused (`GDEFSTOR_ERR_UNSUPPORTED` for a newer one, `GDEFSTOR_ERR_FORMAT`
otherwise). A store that records no version is new: that transaction
records version 1, the tables of records, counters, the outbox and the saved
copies (role 16) and the two tenant indexes, pending. That is the whole of version
1; nothing is added to a store that already records it. The migration corpus
gate (`defiant-storage-sqlite`, `testMigration`) holds every step taken on a
committed version-1 store to keeping every row it holds.

The steps of a declaration run inside the write that declares it, so a dialect
must have transactional DDL (SQLite and Postgres do). A dialect without it is
refused: running and recording each step apart, as MySQL would need, is not
built.

**Indexes are the exception (AD-15): no `CREATE INDEX` of a data store runs
inside a transaction.** An index's step only records it, pending (`kind`
512), in the declaring write. After that write commits, on the same
connection and outside any transaction, every pending index of the tenant is
built:

```
CREATE [UNIQUE] INDEX <index_build>IF NOT EXISTS i ON t (c, ...)
```

with the dialect's `index_build` word (`CONCURRENTLY ` on Postgres; none on
SQLite), and then marked built (`kind` 0) in a short transaction of its own,
once it exists and, where the dialect has `index_valid`, the engine says it is
valid. A concurrent build that fails leaves an invalid index; the next sweep
finds it with `index_valid`, drops it with `index_drop` (`DROP INDEX
CONCURRENTLY IF EXISTS`) and builds it again. That is the only drop this
library writes, and only of an index the engine says is invalid: such an index
holds nothing and serves no query. An index that is valid but still recorded
pending (a backend stopped between the build and the mark) is marked, never
dropped or built again.

A failed build is not the declaring write's failure: the write is committed,
the build's connection is discarded, and the index stays pending. Pending
builds are tried again after the backend's next commit of the tenant and on
the first write of the tenant in every backend's life. The tenant tables' two
indexes and each type's `tNp` are recorded and built the same way. Until an
index is built its field reads `GDEFSTOR_INDEX_INDEXING`
(`gdefstor_type_index_state()`, answered from `dss_name`), and queries on it
answer exactly the same, by reading the table.

The blind table is a step of the first declaration of the type that has a
personal field: the table in the declaring write, recorded (role 13), and its
two indexes recorded pending (roles 14 and 15) and built after it, like every
other. A type that gains its first personal field in a later declaration
gets the table in that declaration's step. The table is an additive step.

The key store (section 8) is a port of its own: its one index,
`dsk_ledger_seq`, is made with its table in the key store's first
transaction, when that table is new and empty.

## 4. Statements

Besides the steps, every statement is one of these forms. Every value is a
parameter; the only other words are the fixed vocabulary.

```
SAVEPOINT dss_w
ROLLBACK TO SAVEPOINT dss_w
INSERT INTO t (c, ...) VALUES (?, ...)
INSERT INTO t (c, ...) VALUES (?, ...) ON CONFLICT (k) DO UPDATE SET c = EXCLUDED.c, ...
INSERT INTO t (c, ...) VALUES (?, ...) ON DUPLICATE KEY UPDATE c = VALUES(c), ...
INSERT INTO t (c, ...) SELECT a0.c, ... FROM g a0 WHERE a0.vto IS NULL
UPDATE t SET c = ?, ... WHERE c = ? [AND c = ?]...
UPDATE dss_counter SET c = c + ? WHERE id = ? RETURNING c
DELETE FROM t [WHERE c = ? [AND c = ?]]
SELECT a0.c, ... FROM t a0 [JOIN t a1 ON ...] [WHERE ...] [ORDER BY ...] [LIMIT ? OFFSET ?]
SELECT COUNT(*) FROM ...
```

| Operation | Statements |
| --- | --- |
| `begin` | `begin_write` (first time per tenant: the tenant tables first, then the index sweep), then `SAVEPOINT dss_w` |
| `abort` | the dialect's `rollback`; when the write took a counter value, instead `ROLLBACK TO SAVEPOINT dss_w`, each counter's `kept` raised to the highest value the write took (select, then update or insert), and `commit` |
| `type_load` | `SELECT decl FROM dss_type WHERE name = ?` |
| `type_store` | the type number, the upserted declaration, the steps (indexes recorded pending) |
| `commit` | the dialect's `commit`; then, when a step recorded an index or one is still pending, the index sweep (section 3) |
| index sweep | in a write transaction: `SELECT tno, grp, col, role FROM dss_name WHERE kind = ?` and `index_valid` per index; outside one: `index_drop` of an invalid index, `CREATE INDEX`; in a write transaction: `index_valid`, `UPDATE dss_name SET kind = ? WHERE tno = ? AND grp = ? AND col = ? AND role = ?` |
| `index_state` | `dss_type` by name, then `dss_name` of the type, in a read |
| `entity_find` | `dss_entity` by `pid`, then `tN_e JOIN tN_n` by `rid` |
| `entity_insert` | the row counter; `tN_e`, `tN_n`, `dss_entity` rows |
| `state_append` | the last `seq`; a `tN_s` row; `tN_n` updated |
| `apply` | the commit sequence (once per write); for each close, the open version is read by `ent, lang, item, vfrom` (it must be open), `vto` set, the current row deleted; each new version inserted into `tN_gG` and `tN_cG`; each blind row into `tN_b`; the `tN_r` row with its languages; `tN_e.rev` and `last_item` |
| `history` | `tN_r` and `tN_s` by `rid` |
| `items` | each `tN_cG` by `ent` (and `lang` for one language), or each `tN_gG` by `ent` (and `lang`) and `vfrom <= ? AND (vto IS NULL OR vto > ?)`; when the port asks, `tN_b` by `ent` (and `lang`) |
| `languages` | `SELECT lang FROM tN_c0 WHERE ent = ?`, or `tN_g0` with the as-of bounds: one root row per translation, and the shared root (empty `lang`), which the port reads as the source's |
| `blind_history` | `SELECT ... FROM tN_b a0 JOIN tN_e a1 ON a1.rid = a0.ent JOIN tN_gG a2 ON a2.ent = a0.ent AND a2.item = a0.item AND a2.vfrom = a0.vfrom WHERE a0.fld = ? AND a0.mac = ?`, by `tN_bm` |
| `subject_lookup` | `dss_name` by role 8 (every subject column), then for each `SELECT ... FROM tN_gG a0 JOIN tN_e a1 ON a1.rid = a0.ent WHERE a0.vCs = ?`, by `tN_jG_C`; never `tN_b` |
| `blind_delete` | `dss_name` by role 13 (every blind table), then for each `DELETE FROM tN_b WHERE subject = ?`, by `tN_bs` |
| `blind_put` | the entity's `tN` from `dss_entity`; `DELETE FROM tN_b WHERE ent = ? AND item = ? AND vfrom = ? AND lang = ? AND fld = ?`, then the row inserted (story S6c: the blind index rebuilt from decryptable values; no index covers `ent`, so a rebuild of a large tenant reads the blind table once per row it puts) |
| drafts | upsert, select, delete on `dss_draft` |
| records | upsert on `dss_record`; select by `ns, rkey`; delete after a select; a list `WHERE ns = ? AND rkey >= ? AND rkey < ? ORDER BY ns, rkey LIMIT ? OFFSET ?` (the upper bound is the prefix with its last byte one higher) |
| `counter_next` | `SELECT last, kept FROM dss_seq WHERE kind = ? AND name = ?`, then the update or insert of `last` |
| `outbox_insert` | `dss_outbox_id` by `pid` (one found is `GDEFSTOR_ERR_INVALID`, with no failed statement); an insert into each table |
| `outbox_claim` | `SELECT COUNT(*) ... WHERE parked = ? AND stream = ? AND lease > ?`; when 0, `SELECT ... WHERE stream = ? AND parked = ? ORDER BY seq LIMIT ? OFFSET ?` and an update of each row's `lease` |
| `outbox_delete`, `outbox_fail` | `dss_outbox_id` by `pid`, the row's `fails` and `parked`, then the deletes from both tables (never of a parked row) or one update |
| `outbox_parked` | `SELECT COUNT(*) FROM dss_outbox WHERE parked = ? [AND stream = ?]` |
| `restore_revision` | as `apply`, with the given commit sequence in the `tN_r` row; `SELECT last_cseq FROM dss_counter WHERE id = 1`, and an update to the given one when it is larger (a snapshot import, story S6a3) |
| `restore_counter` | as `counter_next`'s select, then the update or insert of `last` at the given value; `kept` is left as it is |
| `restore_outbox` | as `outbox_insert`, with the row's `lease`, `fails` and `parked` as given |
| `query` | the compiled total and page, in one read transaction |
| `rebuild` | `dss_entity` and every `tN_n` and `tN_cG` emptied and refilled from the truth, each `tN_cG` by reading every entity's open versions and inserting them with their texts folded; `tN_b` and the tables of story S6a are not touched |
| `dump` | every table read in key order |

A read without the write's transaction opens a read connection and runs
`begin_read`, so everything one call reads is one snapshot.

**Counters and aborts.** A counter value is never handed out twice (model.h):
the value an aborted write took is skipped. `counter_next` writes `last` in
the write; the abort goes back to the write's savepoint, which undoes
everything the write did, raises `kept` to the value taken and commits only
that, on the connection the write held. On an engine with one writer per
store (SQLite) no other writer can come between, so the floor is in place
before anyone reads the counter again. Two limits remain, which are
documented rather than built around:

- On an engine where writers of one tenant run at once (Postgres, from two
  stores or nodes), a writer that was waiting on the counter's row when the
  aborting write rolled back to its savepoint may take the same value before
  the floor is written: rolling back to a savepoint releases the row. The
  values committed are still never repeated (`SERIALIZABLE` makes one of two
  writers that took one value fail), but an aborted writer and a committed one
  can have held the same number. Closing it needs a reservation outside the
  write (what a Postgres sequence is), which the dialect interface does not
  have.
- An abort whose own statements fail (an I/O error, a full allocator) cannot
  keep the floor, and neither can a crash before the abort runs; nothing was
  committed then, but the value may be taken again.

## 5. The query compiler

The form is the port's (query.h, "Over entities"). Each piece and what it
becomes, with entity alias `a0` and its newest state `a1`:

| Port | SQL |
| --- | --- |
| FIELD op VALUES | `a0.rid IN (SELECT c.ent FROM tN_cG c WHERE c.lang = ? AND (c.vC op ? OR ...))`, or `c.vC IN (?, ...)` for equality against several; a `UNION ALL` of such selects for a field that falls back (below) |
| FIELD op META/ENTITY | the same, with the scalar column in place of `?` |
| FIELD op FIELD | `EXISTS (SELECT NULL FROM tN_cG x JOIN tM_cH y ON y.ent = owner.rid WHERE x.ent = owner.rid AND ... AND x.value op y.value)`, each side's rows and value as below |
| META/ENTITY op VALUES | `(col op ? OR ...)`, guarded by `col IS NOT NULL` for the creator |
| VALUES op VALUES | decided by the compiler: `(NULL IS NULL)` or `(NULL IS NOT NULL)` |
| `!=` | `(NOT (... = ...))`: no pair is equal |
| `in` | `=` against the list; an empty list is false |
| `CONTAINS`, `STARTS_WITH` | wherever `op` stands above, `instr(l, r) > 0` or `instr(l, r) = 1` (or `GDEFSSQL_Dialect::text_position`), a field read from its folded column `vCf` and by the same translation rule as its value, a constant folded before it is bound; two constants are folded and decided by the compiler |
| `CONTAINS`, `STARTS_WITH` with an `EMPTY_IF_NONE` field | the plain form, `OR` the haystack has no value while the needle holds the empty text, `OR` the needle has no value and there is a haystack |
| and, or, not | `(... AND ...)`, `(... OR ...)`, `(NOT ...)`; an empty and is true, an empty or false |
| EXISTS T | `EXISTS (SELECT NULL FROM tM_e x JOIN tM_n y ON y.rid = x.rid WHERE ...)`; OUTER operands name `a0`. Its flat columns are read from one row and sought (below) |
| BLIND (personal FIELD, MAC) | `owner.rid IN (SELECT b.ent FROM tN_b b JOIN tN_cG c ON c.ent = b.ent AND c.item = b.item AND c.vfrom = b.vfrom AND c.lang = b.lang WHERE b.lang = ? AND b.fld = ? AND b.mac = ?)`: the join on `vfrom` keeps an older version's MAC from matching |
| sort key | a root field through `LEFT JOIN tN_c0 a2 ON a2.ent = a0.rid AND a2.lang = ?` and one more left join for each language of the order (in the `ON`, so an entity with no tree in one stays), or a fact; `DESC`; `NULLS FIRST`/`LAST` where the engine differs |
| tiebreak | `a0.rid` ascending, last, always |
| page | `LIMIT ? OFFSET ?`; "every match" is `INT64_MAX` |
| total | `SELECT COUNT(*)` of the same predicate, no order, no page |
| `REVISION_WHO` | `(SELECT NULLIF(r.who, ?) FROM tN_r r WHERE r.rid = a0.rid AND r.rev = a0.rev)`, bound `''`: the newest revision's author by the revision table's key, none for the system's; nullable, guarded as the creator is |
| `= ` with an `EMPTY_IF_NONE` field | the plain form, `OR` the field has no value (below, "Whether a field has a value") while the other side holds the empty text: a constant `''`, a scalar equal to `''`, or another field holding `''` or, flagged too, holding nothing |
| `AS_TEXT` | nothing: a reference column is text already; only the type check changes |
| sort key `FIRST` | `(SELECT c.v0 FROM tN_cG c WHERE c.ent = a0.rid AND c.lang = ? AND c.v0 IS NOT NULL ORDER BY c.ord, c.item LIMIT ? OFFSET ?)`, bound 1 and 0 |
| sort key `EMPTY_IF_NONE` | `COALESCE(key, ?)`, bound `''`, so no value ties with the empty text |

A field is read in the query's fallback order (`GDEFSTOR_Query::languages`,
`L1` to `Ln`), each record's source after it, inside an EXISTS too; an operand
with `GDEFSTOR_QUERY_SOURCE` has no languages. `e` is the entity's `tN_e` row
and `tk` the translation of an item in `Lk`, joined only where the source has
not stopped the order: `AND e.srclang NOT IN (L1, .., Lk)`.

- **shared:** the shared rows (`lang = ''`), whatever the order;
- **translatable:** `COALESCE(t1.vC, .., tn.vC, a.vC)` over the shared item
  `a` with each `tk` left-joined; with no languages, `a.vC`. A predicate is a
  `UNION ALL` of one select for each language and one for the shared rows,
  each testing its own column so that each can use the field's index, and
  each requiring by `NOT EXISTS` that no earlier language of the order has a
  value for the item.
- **per-language:** the rows of one language for each item that holds the
  list (the outermost per-language field's parent): the first `Lk`, not
  stopped by the source, whose translation of that item marks the list, else
  `e.srclang`. A predicate has one select per candidate language, each
  testing that its language marks the list and no earlier one does. A field
  of a group nested in the list climbs to the list's item first.

A blind match takes the same selects, so it finds only the value that is
shown. Everything is resolved inside the one statement.

### Whether a field has a value

The tests an `EMPTY_IF_NONE` field adds, that it has no value and that it
holds the empty text, are asked of one record: one correlated `EXISTS` for
each of the selects above, each with `c.ent = owner.rid` in its `WHERE` and
closed with `GDEFSSQL_Dialect::exists_fence`, and

```
no value:    (NOT (EXISTS (... AND c.vC IS NOT NULL) OR EXISTS ...))
empty text:  (EXISTS (... AND c.vC = ?) OR EXISTS ...)
```

`owner.rid IN (SELECT c.ent FROM tN_cG c WHERE P)` holds where some row with
`P` has that `ent`, which is `EXISTS (... WHERE c.ent = owner.rid AND P)`;
`ent` and `rid` are never NULL, so both forms are two-valued and `NOT` of one
is `NOT` of the other. The difference is cost. These tests stand under `OR`
and `NOT`, where no engine turns a subquery into a join: an `IN` there is a
set built in the engine's working memory, and Postgres, once the set is past
`work_mem`, reads it again for every record. The correlated form is one seek
of the current table's key for each record, whatever the settings.

Every comparison is TRUE or FALSE, never UNKNOWN, which is what makes SQL's
`NOT` the port's `not`: an `IN` whose left side is a key and whose subquery
selects keys cannot be UNKNOWN, nor can `EXISTS`, and the one nullable fact
(the creator) is guarded. A field value that is NULL makes no pair, as an
absent value adds nothing to the port's set.

Refused with `GDEFSSQL_ERR_UNSUPPORTED` (through the backend,
`GDEFSTOR_ERR_UNSUPPORTED`): a CONST operand outside BLIND, more than four
sort keys, a sort on anything but a single
field of the root group (or, with `FIRST`, a multiple scalar one), a fact or
the public id, a personal (outside BLIND),
retired or group field, an EXISTS inside an EXISTS, an OUTER operand outside one, an unknown
node, operand, fact or flag, and two sides of different types or decimal
scales. A statement with more parameters than the dialect allows is
`GDEFSSQL_ERR_LIMIT`.

### A relation row inside EXISTS

The root fields of the other type that hold one value in every language (the
relation's columns) are read from one row of its root table, joined once,
instead of one `IN` subquery each. Where a conjunct ties such a column to an
operand of the outer record by equality, the `EXISTS` is written from that
operand: one arm seeks the column by each of the outer values, and, where
either side has `EMPTY_IF_NONE`, a second arm asks for the empty text (or no
value in the column) when the record's side holds it. A list of the record is
driven from its item rows; a scalar is read once, guarded by `IS NOT NULL`.
The dialect says how a subquery is kept as written
(`GDEFSSQL_Dialect::exists_fence`), so that an engine which would flatten it
and scan the relation does not.

Where an arm seeks by a constant alone, no tie driving it and no index over
two columns applying, and two constants or more are written, the second is
taken: core writes the relation's name first, which every row of the relation
has, so it narrows nothing.

One column is sought, unless the row's type declares an index over two fields
(`GDEFSTOR_TypeSpec::indexes`) and the conjuncts equate both. Then both are
left as plain comparisons, so that the index serves them, in this order of
preference: an outer tie and a non-empty constant; two outer ties; two
non-empty constants. Each form asks what the single seek asks:

- **A constant** `p`, not empty, as the second: `S` meets `{p}` only where
  `r.v = p`, a NULL `r.v` included (it reads as `''`, which is not `p`), so
  the plain comparison is the whole leaf. Where the outer value drives the
  join, it is written in the join's condition beside the tie, since a filter
  outside a fenced subquery is not sought.
- **Two outer ties** `A` and `B`: each is `A1 OR (gA AND A2)`, the value arm
  and the guarded empty-value arm above, so the `EXISTS` of `A AND B AND
  rest` is its distribution over both `OR`s: four arms, `(A1,B1)`,
  `(gA, A2,B1)`, `(gB, A1,B2)`, `(gA, gB, A2,B2)`, one left out where its tie
  has neither flag. Where both ties are fields of the record, both lists
  drive the join.

  Where two columns are sought and `A2`'s column is NULL-reading, its test is
  not written `(r.v = '' OR r.v IS NULL)`: an `OR` on the column leaves the
  index serving the other column alone, which reads every row of that value
  for each record that has none. The `EXISTS` is written once for `r.v = ''`
  and once for `r.v IS NULL`, `EXISTS (A AND (x OR y))` being
  `EXISTS (A AND x) OR EXISTS (A AND y)`, each a seek of both columns.

A tie along a path pairs with a constant only. Every other conjunct stays
fenced, the relation's name among them.

### The nested statement

`nested_query` is one statement, the same text on every engine but for the
dialect's members, and the same whatever the page size, offset or data:

```
WITH "page" AS MATERIALIZED (the base records: present, sorted, paged, counted),
     "lN" AS MATERIALIZED (the items of list N) ...   -- lists with lists under
SELECT ... FROM "page" ...                          -- base rows
UNION ALL SELECT ... FROM (the members of a list)   -- one per listed list
UNION ALL SELECT ... WHERE NOT EXISTS (SELECT NULL FROM "page")
ORDER BY "pos", "n1", "i1", ... LIMIT ?
```

A list's items are numbered and counted within their parent row, before the
cap. A value is a correlated subquery on the current table, so a language
adds no table to a join, and a field hidden by a condition reads as no value
wherever it is read. `where`, `link_where`, tests and conditions are compiled
as an entity query's predicates are. The last branch carries the total of a
page past the end. A row budget is a `LIMIT` of one more than it: a row past
it is `GDEFSTOR_ERR_BUDGET`.

The value columns are shared. A row holds only the columns of its own list, so
columns read in different lists whose SQL types are one take one result column
(values, languages and subjects alike), and the backend, which knows each
row's list, reads from it only that list's columns. A column is never shared
between two SQL types, and none is converted.

More parameters, joined tables or result columns (`max_columns`) than the
dialect allows, or a text longer than its `max_statement`, is
`GDEFSSQL_ERR_LIMIT` before anything is prepared.
`gdefssql_nested_compile()` gives the text.

`nested_check` compiles the statement as a run does, without saved copies, and
prepares it inside the write, in a savepoint of its own (`dss_c`), so a limit
the engine finds at prepare is the answer a run would give and leaves the
write usable. It runs no data statement.

### Saved language copies

The backend chooses, for each type a query names, one of three readings, in
the statement's own snapshot. With no copy kept for the type (or no chain
wanted) each value is resolved over the languages as above. When the query's
order reduces to no language the type has
(`gdefstor_model_copy_chain()` is empty), a copied field is its source value,
read from the current table with no join per language. When a ready copy has
exactly the reduced chain, it is read:

- a comparison of a copied field with constants reads `tN_lG` by `cno`;
- a sort key on a copied field of the record sorted joins `tN_lG` for that
  record;
- in a nested query, a top-level conjunct of the base node's `require` that
  compares the base's own copied field (equality, `in` and the four orderings;
  no index answers a text predicate or `!=`) is also written as a condition on
  the copy's index, beside the conjunct itself, and a page with no total whose
  first sort key is such a field is read in the copy's index order where
  nothing else narrows the base.

Where one record's row of a copy is read, the root item is named too, so that
the row is sought by its whole key.

Columns, comparisons of two fields, tests for no value, source operands,
access rules, field conditions, test columns and trims read the current
tables. A statement that a copy would put over an engine limit is compiled
without it, so no query is refused for having one.

## 6. Values

| Logical type | Column kind | Parameter |
| --- | --- | --- |
| text | TEXT, with the dialect's collation | UTF-8 bytes |
| integer, boolean, date, datetime | INTEGER, BOOLEAN, DATE, DATETIME | int64 |
| decimal | DECIMAL: the unscaled int64 at the field's scale | int64 |
| float | FLOAT | double, exactly; -0.0 is stored as 0.0 |
| reference | REFERENCE, with the collation | UTF-8 bytes |
| personal (any type) | BYTES, and a REFERENCE subject column | bytes |

A NULL column is no value. A value read back has the field's logical type; a
row written before a column existed reads that column as no value, and
trailing no-values are dropped.

## 7. For the engine backends

What S3 (SQLite) and S4 (Postgres) supply, and what they must know:

- **The dialect.** SQLite: `"` quotes, `?`, `INTEGER`/`REAL`/`TEXT`/`BLOB`,
  no collation (BINARY compares bytes), `nulls_low` 1, ON CONFLICT (3.24+),
  `RETURNING` from 3.35, `BEGIN IMMEDIATE` for writes. Postgres: `"` quotes,
  `$` numbered, `BIGINT`/`DOUBLE PRECISION`/`TEXT`/`BYTEA` (and `SMALLINT` or
  `BIGINT` for BOOLEAN, which is bound as an int64), `COLLATE "C"`,
  `text_position` `strpos` (SQLite's NULL means `instr`),
  `nulls_low` 0, ON CONFLICT, `RETURNING`, a serializable `begin_write` and a
  repeatable-read read-only `begin_read`; and the S4 members: `index_build`
  `CONCURRENTLY `, `index_valid` (a catalog query on `pg_index.indisvalid`),
  `index_drop`, `qualifier_create` `CREATE SCHEMA IF NOT EXISTS `, and
  `store_exists` (a catalog query: whether the schema exists, has the
  version table, and how many tables it holds).
  SQLite leaves all five NULL, and `text_position` too.
- **The executor.** One connection per call is what the library asks for;
  pooling, statement caching by text (texts repeat exactly per tenant and
  shape) and discarding a connection closed with `discard` are the
  executor's. A tenant is selected by the connection (a SQLite file) or by
  the qualifier `open` returns (a Postgres schema, written in front of every
  table), never by session state (AD-14). A read `open` of a tenant with no
  store returns no connection.
- **One statement at a time.** Each statement is finalized before the next
  is prepared or exec'd on the same connection; the test engine refuses a
  second one, so the whole suite holds the library to it.
- **Statement counts.** An operation looks up its type number (`dss_type` or
  `dss_entity`) and catalog (`dss_name`) on every call; nothing is cached
  across calls, so nothing goes stale when another process declares a type.
  S3's rows-scanned assertions should count these.
- **Indexes.** A field filter is written as `a0.rid IN (SELECT c.ent ...
  WHERE c.lang = ? AND ...)` so that an engine can drive it from
  `tN_iG_C (vC, lang, ent)`, an equality reading only the entries of the
  language it names; `tN_pA_B (vA, vB, lang, ent)` answers two equalities of
  one row;
  a sort on a root field uses `tN_c0` by its key `(ent, lang, ...)`; nothing
  relies on a partial index.
- **Refusing a store it must not serve.** The backends check
  `dss_schema.version` on the first write of a tenant, never on a read. An
  executor that can see from the engine's catalog that the version table
  exists calls `gdefssql_store_version()` on each new connection, before
  `open` returns it, and refuses another version; the call is one `SELECT`
  through the executor itself. A store this library did not make (SQLite: a
  file with tables and no `dss_schema`) is the executor's to recognise from
  the catalog and refuse, before anything here can create a table in it. An executor whose missing store is a schema, not
  a file, calls `gdefssql_store_exists()` in `open` (the dialect's
  `store_exists`, one `SELECT`) to answer a read of a tenant with no store
  with no connection, as executor.h asks; a schema that holds tables but not
  the version table is `GDEFSTOR_ERR_FORMAT`, never written in.
- **Index builds run on the write connection after its commit**, outside any
  transaction, and may wait (a concurrent build waits for older
  transactions): the executor's session settings (Postgres: `lock_timeout`)
  bound that wait, and a build that gives up only leaves its index pending.
- **Not here:** content-hash values (AD-14, later).

## 8. The key store

`gdefssql_keystore_backend()` (keystore.h) serves the key store port
(`defiant-storage`'s keystore.h) from a dialect and an executor that reach a
database of its own, never a tenant's data store (AD-13, AD-19). Per tenant:

| Table | Columns | Key |
| --- | --- | --- |
| `dsk_schema` | `id`, `version` (1) | `id` |
| `dsk_counter` | `id`, `last_seq` | `id` |
| `dsk_key` | `subject` REFERENCE, `secret` BYTES | `subject` |
| `dsk_ledger` | `subject` REFERENCE, `seq`, `at` DATETIME; unique index `dsk_ledger_seq (seq)` | `subject` |
| `dsk_sealed` | `subject` REFERENCE, `secret` BYTES: material a caller sealed (`gdefstor_keystore_subject_put()`) | `subject` |
| `dsk_secret` | `name` REFERENCE, `secret` BYTES: a tenant secret, written once | `name` |

| Operation | Statements |
| --- | --- |
| first write per tenant | the six tables and the index, `IF NOT EXISTS`, and their rows, in a transaction of their own; another `dsk_schema.version` refused |
| create | in the write: the ledger row, the key row and the sealed row by `subject` (any makes it `GDEFSTOR_ERR_INVALID`), then `INSERT` of the key the cipher's randomness made |
| subject put | in the write: the same three reads, then `INSERT` into `dsk_sealed` |
| subject sealed | in a read: the ledger row (erased), else the sealed row; a key the store made is never read back |
| secret put, get | the row by `name`; a put of the same bytes writes nothing, of other bytes is `GDEFSTOR_ERR_INVALID` |
| wrap, unwrap | in a read: the ledger row (erased), else the key row; the cipher seals or opens outside the database |
| erase, ledger append | in the write: the ledger row (present: nothing to do), `DELETE` of the key row and of the sealed row, the counter, `INSERT` of the ledger row; after the commit, when a ledger row was written and the dialect has `key_vacuum`, that statement on `dsk_key` and `dsk_sealed`, outside any transaction |
| ledger | `SELECT subject, at ... ORDER BY seq` |
| key set (dump) | in one read: `dsk_secret` by name, `dsk_key` and `dsk_sealed` by subject, `dsk_ledger` by `seq` |
| key set (restore) | in one write: each ledger row as an erasure, then each secret, key and sealed row (dropped for an erased subject, kept when equal, `GDEFSTOR_ERR_INVALID` and a rollback when the tenant holds other bytes), then the vacuum as for an erasure |

A key read for a wrap is copied out, used and wiped; a key never reaches a
log, a statement's text or a data store. What the engine keeps of a deleted
key row (free pages, a write-ahead log, dead tuples) is the engine backend's
to clear: SQLite's executor sets `secure_delete` and truncates the log after
each commit; Postgres's dialect sets `key_vacuum` to `VACUUM (FULL) `, which
writes the table anew. Neither reaches a write-ahead log already archived:
expiring those archives is the operator's.

