#!/bin/sh
#
# SPDX-License-Identifier: LGPL-3.0-only
#
# Show that each defect planted in the SQL layer turns a named test red: the
# defects a shared schema generator and query compiler can commit, which the
# tests exist to catch. Each plant edits a scratch copy of the real source
# (defiant-storage's plant-lib.sh), so nothing in src/ selects a defect.
#
# Usage: check-sql.sh <make> <build-dir> [make args]

set -u

MAKE="${1:?usage: check-sql.sh <make> <build-dir> [make args]}"
BUILD_DIR="${2:?usage: check-sql.sh <make> <build-dir> [make args]}"
shift 2

# The helpers are defiant-storage's, installed with its conformance suites;
# the Makefile names the file.
PLANT_LIB="${GHOTI_PLANT_LIB:-}"
if [ ! -r "$PLANT_LIB" ]; then
  printf '%s: defiant-storage installs the plant helpers (plant-lib.sh) with its conformance suites and none was found at "%s": install defiant-storage first, then run this through make (GHOTI_PLANT_LIB names the file)\n' \
    "$(basename "$0")" "$PLANT_LIB" >&2
  exit 1
fi
. "$PLANT_LIB"
plant_setup "$MAKE" "$BUILD_DIR" "$@"
plant_control testSchema 'Schema.*'
plant_control testQuery 'Compile.*'
plant_control testAgreement 'Agreement.*'
plant_control testConformance 'ModelHistory.*:ModelDerived.*'
plant_control testKeystore 'KeyStore.*'
plant_control testConformance 'ModelBlind.*'
plant_control testConformance 'ModelBlindPut.*'
plant_control testBlind 'BlindSql.*'
plant_control testConformance 'ModelRecords.*:ModelCounters.*:ModelOutbox.*:ModelSystem.*'
plant_control testConformance 'ModelLanguage*'
plant_control testConformance 'ModelCopies*'

# An identifier made from the caller's field name, with the one gate on
# identifiers (gdefssql_sb_ident's check) gone: caller text in SQL.
plantm unvalidated-identifier testSchema 'Schema.HostileNamesNeverReachSqlText' \
  src/sql.c \
  '  if (!gdefssql_name_ok(name, b->d->max_identifier)) {
    b->rc = GDEFSTOR_ERR_INTERNAL;
    return;
  }
  gdefssql_sb_kw(b, b->d->quote_open);' \
  '  gdefssql_sb_kw(b, b->d->quote_open);' \
  src/compile.c \
  '    field_source(q, s, at, &f,' \
  '    out->column = o->field;
    field_source(q, s, at, &f,' \
  src/compile.c \
  '  char col[GDEFSSQL_NAME_CAP];
  gdefssql_name_column(col, f->col, 0);
  gdefssql_sb_col(q->sb, alias, col);' \
  '  char col[GDEFSSQL_NAME_CAP];
  gdefssql_name_column(col, f->col, 0);
  gdefssql_sb_col(q->sb, alias, f->column != NULL ? f->column : col);'

# An integer constant written into the text instead of bound.
plantm value-concatenated testQuery 'Compile.EveryConstantIsABind' \
  src/compile.c \
  '#include <string.h>' \
  '#include <stdio.h>
#include <string.h>' \
  src/compile.c \
  '  GDEFSSQL_Datum d;
  gdefssql_value_datum(v, &d);
  gdefssql_sb_param(q->sb, &d);' \
  '  GDEFSSQL_Datum d;
  gdefssql_value_datum(v, &d);
  if (d.kind == GDEFSSQL_DATUM_INT) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", (long long)d.integer);
    gdefssql_sb_kw(q->sb, tmp);
    return;
  }
  gdefssql_sb_param(q->sb, &d);'

# The last clause of every AND dropped from the WHERE.
plant dropped-where-clause src/compile.c testAgreement \
  'Agreement.RandomQueriesMatchTheReferenceScan' \
  '      size_t count = n->child_count;' \
  '      size_t count =
          n->op == GDEFSTOR_QUERY_AND && n->child_count > 1 &&
                  n->children[n->child_count - 1]->op != GDEFSTOR_QUERY_EXISTS
              ? n->child_count - 1
              : n->child_count;'

# A field that stops being indexed has its index dropped: a schema step
# that is not additive.
plant non-additive-step src/schema.c testSchema \
  'Schema.EveryStepIsAdditive Schema.AddingAFieldIsOneAddColumnStep' \
  '    if (w->indexed && have(&cat, w->grp, w->col, GDEFSSQL_ROLE_INDEX) == NULL) {
      rc = add_index(c, tno, w, GDEFSSQL_ROLE_INDEX);
    }' \
  '    if (w->indexed && have(&cat, w->grp, w->col, GDEFSSQL_ROLE_INDEX) == NULL) {
      rc = add_index(c, tno, w, GDEFSSQL_ROLE_INDEX);
    } else if (!w->indexed &&
               have(&cat, w->grp, w->col, GDEFSSQL_ROLE_INDEX) != NULL) {
      GDEFSSQL_Sb sb;
      char index[GDEFSSQL_NAME_CAP];
      gdefssql_name_index(index, tno, GDEFSSQL_ROLE_INDEX, w->grp, w->col);
      gdefssql_sb_init(&sb, c->b->alloc, &c->b->d, c->qual);
      gdefssql_sb_kw(&sb, "DROP INDEX ");
      gdefssql_sb_ident(&sb, index);
      rc = gdefssql_cx_exec(c, &sb);
      gdefssql_sb_free(&sb);
    }'

# A field's index built in its step, inside the declaring write's
# transaction, instead of recorded and built after the commit (AD-15).
plant index-in-step src/schema.c testSchema \
  'Index.NoIndexIsBuiltInsideAStepTransaction' \
  '  gdefssql_name_index(index, tno, role, w->grp, w->col);
  return record(c, tno, w->grp, w->col, role, index, GDEFSSQL_KIND_PENDING);' \
  '  IndexDef def;
  GDEFSTOR_Result rc;
  gdefssql_name_index(index, tno, role, w->grp, w->col);
  index_of(tno, w->grp, w->col, role, &def);
  rc = create_index(c, def.unique, def.index, def.table, def.cols, def.ncols);
  return rc != GDEFSTOR_OK ? rc
                           : record(c, tno, w->grp, w->col, role, index, 0);'

# A drop of an index that is valid: every pending index dropped and built
# again, the one drop allowed widened from an invalid index to any.
plant drop-of-a-valid-index src/schema.c testSchema \
  'Index.AnIndexAlreadyBuiltIsMarkedAndNotDroppedOrRebuilt' \
  '    if (v[i].held == IX_VALID) {
      /* Built before, by a sweep that stopped before it marked it. */
      v[i].built = 1;
      built += 1;
      continue;
    }
    if (v[i].held == IX_INVALID) {
      rc = drop_invalid(c, def.index);
    }' \
  '    if (d->index_drop != NULL) {
      rc = drop_invalid(c, def.index);
    }'

# The total counted after the page: the page's length.
plant count-after-limit src/backend.c testAgreement \
  'Agreement.RandomQueriesMatchTheReferenceScan' \
  '    gdefssql_st_close(&s);
  }
  gdefssql_sb_free(&total);' \
  '    gdefssql_st_close(&s);
    out->total = out->count;
  }
  gdefssql_sb_free(&total);'

# The final tiebreak dropped from a sorted page.
plant tiebreak-removed src/compile.c testAgreement \
  'Agreement.RandomQueriesMatchTheReferenceScan' \
  '  /* The final tiebreak, ascending under any sort: the row. */
  gdefssql_sb_col(q->sb, main->e, "rid");' \
  '  if (query->sort_count == 0) {
    gdefssql_sb_col(q->sb, main->e, "rid");
  } else {
    q->sb->len -= 2;
    q->sb->text[q->sb->len] = '"'"'\0'"'"';
  }'

# No value sorted last ascending and first descending.
plant null-order-flipped src/compile.c testAgreement \
  'Agreement.RandomQueriesMatchTheReferenceScan Agreement.RandomQueriesMatchTheReferenceScanInAnotherDialect' \
  '      int want_first = !s->descending;' \
  '      int want_first = s->descending;'

# Closing a version closes every version of the item: valid_to written again.
plant valid-to-twice src/backend.c testConformance \
  'ModelHistory.ValidToIsWrittenOnce' \
  '    bare_eq(&sb, " AND ", "vfrom", &from_rev);
    rc = gdefssql_cx_run(c, &sb);' \
  '    rc = gdefssql_cx_run(c, &sb);'

# A removed nested item stays in its current table.
plant current-diverges src/backend.c testConformance \
  'ModelDerived.RebuildGivesTheSameCurrentState' \
  '  if (rc == GDEFSTOR_OK) {
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_CURRENT, cl->group);' \
  '  if (rc == GDEFSTOR_OK && cl->group == 0) {
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_CURRENT, cl->group);'

# Erasure that destroys the key and writes no ledger row: the subject reads
# as having no key instead of as erased, and nothing records the erasure for
# a restore to replay.
plant erasure-without-ledger src/keystore.c testKeystore \
  'KeyStore.ErasureIsFinalAndLedgered KeyStore.ErasureDeletesTheKeyRowAndWritesTheLedgerRow' \
  '    rc = insert(c, "dsk_ledger", kv, 3);' \
  '    (void)kv;'

# Erasure that writes the ledger row and keeps the key row: the API reads the
# subject as erased, so only the table shows the key is still stored.
plant erasure-keeps-the-key src/keystore.c testKeystore \
  'KeyStore.ErasureDeletesTheKeyRowAndWritesTheLedgerRow' \
  '    rc = gdefssql_cx_run(c, &sb);
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_OK) {
    rc = delete_subject(c, "dsk_sealed", subject);' \
  '    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_OK) {
    rc = delete_subject(c, "dsk_sealed", subject);'

# The blind index (story S5a). A MAC written into a revision row: the first
# blind row's MAC as the revision's reason.
plant mac-in-revision-row src/backend.c testBlind \
  'BlindSql.NoMacIsInAnyTableButTheBlindTable' \
  '    kv[5].v = dbytes(GDEFSSQL_DATUM_TEXT, r->why, r->why_len);' \
  '    kv[5].v = a->blind_count > 0
                  ? dbytes(GDEFSSQL_DATUM_TEXT, a->blinds[0].mac,
                        GDEFSTOR_BLIND_MAC_BYTES)
                  : dbytes(GDEFSSQL_DATUM_TEXT, r->why, r->why_len);'

# The same defect, seen through the port by the conformance suite's dumps.
plant mac-in-revision-row-dump src/backend.c testConformance \
  'ModelBlind.NoMacIsInARevisionGroupOrCurrentRow' \
  '    kv[5].v = dbytes(GDEFSSQL_DATUM_TEXT, r->why, r->why_len);' \
  '    kv[5].v = a->blind_count > 0
                  ? dbytes(GDEFSSQL_DATUM_TEXT, a->blinds[0].mac,
                        GDEFSTOR_BLIND_MAC_BYTES)
                  : dbytes(GDEFSSQL_DATUM_TEXT, r->why, r->why_len);'

# Blind equality matching an older version: the blind row joined to the
# item's current row by item alone, not by the version it indexes.
plant blind-equality-older-version src/compile.c testConformance \
  'ModelBlind.EqualityMatchesOnlyTheCurrentVersion' \
  '  gdefssql_sb_kw(q->sb, " AND ");
  same_col(q, it.a, a, "vfrom");' \
  ''

# Blind deletion that misses one type: the last type with a blind table.
plant blind-deletion-misses-a-type src/backend.c testConformance \
  'ModelBlind.DeletionRemovesASubjectsBlindRowsInEveryType' \
  '  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    char t[GDEFSSQL_NAME_CAP];
    GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, subject, subject_len);' \
  '  for (i = 0; rc == GDEFSTOR_OK && i + 1 < n; i++) {
    char t[GDEFSSQL_NAME_CAP];
    GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, subject, subject_len);'

# A blind row put back beside the one the version already has: the delete
# that makes room for it is never run, so a rebuild run twice leaves two rows
# per version (story S6c).
plant blind-put-keeps-the-old-row src/backend.c testConformance \
  'ModelBlindPut.PuttingTheRowsBackRebuildsTheBlindIndex' \
  '    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_OK) {
    rc = insert_blind(&x->cx, t, row, bl, bl->valid_from);' \
  '    rc = GDEFSTOR_OK;
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_OK) {
    rc = insert_blind(&x->cx, t, row, bl, bl->valid_from);'

# The blind table cleared by a rebuild, as if it were derived.
plant rebuild-clears-blind src/backend.c testConformance \
  'ModelBlind.RebuildLeavesTheBlindTableAlone' \
  '      rc = rebuild_group(c, tno, &cat, &cat.groups[i], &col);
    }' \
  '      rc = rebuild_group(c, tno, &cat, &cat.groups[i], &col);
    }
    if (rc == GDEFSTOR_OK && cat_blind(&cat)) {
      gdefssql_name_table(t, tno, GDEFSSQL_ROLE_BLIND, 0);
      rc = delete_all(c, t);
    }'

# Records, counters and the outbox (story S6a) --------------------------------

# The write's savepoint taken lazily, at its first counter: what the write did
# before it is outside what an abort undoes, so a record written then is kept
# by the abort that keeps the counter.
plant record-outside-transaction src/backend.c testConformance \
  'ModelRecords.AnAbortedWriteLeavesNoRecord' \
  '      rc = txn_sql(&c, b->sp_set);' \
  '      rc = GDEFSTOR_OK;' \
  '  rc = seq_write(&x->cx, kind, name, name_len, found, "last", base + 1);' \
  '  if (x->ntaken == 0 && kind == GDEFSTOR_MODEL_COUNTER) {
    rc = txn_sql(&x->cx, x->b->sp_set);
  }
  if (rc == GDEFSTOR_OK) {
    rc = seq_write(&x->cx, kind, name, name_len, found, "last", base + 1);
  }'

# An abort that rolls everything back, the counters too: the value an aborted
# write took is handed out again.
plant counter-reuses-aborted-value src/backend.c testConformance \
  'ModelCounters.AnAbortedWritesValueIsSkippedNotReused' \
  '  if (x->ntaken == 0) {
    return txn_sql(&x->cx, b->d.rollback);
  }' \
  '  if (x->ntaken == 0 || 1) {
    return txn_sql(&x->cx, b->d.rollback);
  }'

# A claim that takes the stream's newest rows first.
plant claim-out-of-order src/backend.c testConformance \
  'ModelOutbox.ThreeAppendsAreClaimedInSequence' \
  '    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "seq");
    gdefssql_sb_kw(&sb, " LIMIT ");' \
  '    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "seq");
    gdefssql_sb_kw(&sb, " DESC LIMIT ");'

# The live-lease count read and then not looked at.
plant double-claim-under-live-lease src/backend.c testConformance \
  'ModelOutbox.ASecondClaimerDuringALiveLeaseGetsNothing' \
  '  if (rc != GDEFSTOR_OK || live > 0) {' \
  '  if (rc != GDEFSTOR_OK) {'

# A row that reaches the threshold deleted instead of parked.
plant parked-row-deleted src/backend.c testConformance \
  'ModelOutbox.AFailingRowIsParkedCountedNeverClaimedAndKept' \
  '    parked = fails + 1 >= (int64_t)park_at;' \
  '    parked = fails + 1 >= (int64_t)park_at;
    if (parked) {
      int gone = 0;
      gcu_allocator_free(x->b->alloc, stream);
      *out_found = 1;
      *out_parked = 1;
      return m_outbox_delete(ctx, txn, public_id, public_id_len, &gone);
    }'

# Records treated as derived: a rebuild deletes them.
plant rebuild-clears-records src/backend.c testConformance \
  'ModelSystem.RebuildLeavesRecordsCountersAndTheOutboxAlone' \
  '    rc = delete_all(&x->cx, "dss_entity");' \
  '    rc = delete_all(&x->cx, "dss_entity");
    if (rc == GDEFSTOR_OK) {
      rc = delete_all(&x->cx, "dss_record");
    }'

# The language axis (story S6a2) -------------------------------------------

# A predicate reading another language: the arm that takes a shared row, or
# the source's value, loses its language condition, so it reads every
# language's items.
plant language-other-read src/compile.c testConformance \
  'ModelLanguage.AQueryReadsItsOrderAndThenTheSource ModelSharedSweep.SeededHistoriesAgreeWithAModel' \
  '  empty_param(q);
  if (f->trans && f->nlang > 0) {' \
  '  gdefssql_sb_col(q->sb, it->a, "lang");
  if (f->trans && f->nlang > 0) {'

# A sort reading another language: the sort's join to the root row loses its
# language, so an entity sorts by (and is listed once per) any one.
plant language-other-sort src/compile.c testConformance \
  'ModelLanguage.AQueryReadsItsOrderAndThenTheSource' \
  '    gdefssql_sb_kw(q->sb, " AND ");
    gdefssql_sb_col(q->sb, "a2", "lang");
    gdefssql_sb_kw(q->sb, " = ");
    empty_param(q);' \
  ''

# The source does not stop the order: a language after it is consulted.
plant source-does-not-stop-the-order src/compile.c testConformance \
  'ModelFallback.EachValueFallsBackOnItsOwnAndTheSourceStopsTheOrder' \
  '    gdefssql_sb_kw(q->sb, i == 0 ? "" : ", ");
    lang_param(q, i);' \
  '    gdefssql_sb_kw(q->sb, i == 0 ? "" : ", ");
    empty_param(q);'

# A blind match on a value that is not the one shown: the branch takes a blind
# row whichever place the value shown comes from.
plant hidden-value-blind-matched src/compile.c testConformance \
  'ModelLanguageBlind.BlindRowsAndSubjectsNameTheirLanguage' \
  '  gdefssql_sb_kw(q->sb, " WHERE ");
  arm(q, f, &it, x, k);
  if (only != NULL) {
    gdefssql_sb_kw(q->sb, " AND ");
    same_col(q, it.a, only, "item");
  }
  gdefssql_sb_kw(q->sb, " AND ");
  col_is(q, a, "fld");' \
  '  (void)k;
  (void)only;
  gdefssql_sb_kw(q->sb, " WHERE ");
  col_is(q, a, "fld");'

plant_control testConformance 'ModelQuery.*'

# An operand flagged to read the source read in the query's order instead: a
# relation kept in one language, or a grant beside a list in another.
plant source-flag-ignored src/compile.c testConformance \
  'ModelQuery.AnOperandFlaggedSourceReadsTheSourceWhateverTheOrder' \
  '        (o->flags & GDEFSTOR_QUERY_SOURCE) != 0
            ? 0
            : q->plan->query->language_count,' \
  '        q->plan->query->language_count,'

# A field flagged EMPTY_IF_NONE compared as if unflagged: no value is no
# value, never the empty text.
plant empty-if-none-dropped src/compile.c testConformance \
  'ModelQuery.EmptyIfNoneReadsNoValueAsTheEmptyText' \
  '  if (op == GDEFSTOR_QUERY_EQ &&
      ((l->kind == SRC_FIELD && l->empty) || (r->kind == SRC_FIELD && r->empty))) {' \
  '  if (0) {'

# A root multiple's first item taken by item id, not by order key, so moving
# an item does not change which is first.
plant first-by-item-id src/compile.c testConformance \
  'ModelQuery.FirstSortsAMultipleByItsFirstItem' \
  '  gdefssql_sb_kw(q->sb, " IS NOT NULL ORDER BY ");
  gdefssql_sb_col(q->sb, it.a, "ord");
  gdefssql_sb_kw(q->sb, ", ");
  gdefssql_sb_col(q->sb, it.a, "item");' \
  '  gdefssql_sb_kw(q->sb, " IS NOT NULL ORDER BY ");
  gdefssql_sb_col(q->sb, it.a, "item");'

# The newest revision's author read from the entity's creator.
plant revision-who-is-the-creator src/compile.c testConformance \
  'ModelQuery.RevisionWhoIsTheNewestRevisionsAuthor' \
  '    case GDEFSTOR_META_REVISION_WHO:
      out->who = s;
      out->type = GDEFSTOR_FIELD_REFERENCE;' \
  '    case GDEFSTOR_META_REVISION_WHO:
      out->alias = s->e;
      out->column = "creator";
      out->type = GDEFSTOR_FIELD_REFERENCE;'

# The membership predicate (ModelMembership) ---------------------------------

plant_control testConformance 'ModelMembership.*'

# The second arm of a tie dropped: a row whose column is empty or has no
# value grants nothing.
plant membership-empty-arm-dropped src/compile.c testConformance \
  'ModelMembership.AColumnAgainstEveryKindOfOperandOfTheRecord' \
  '        possible = possible && t != NULL && (t->inner_empty || t->outer_empty);' \
  '        possible = t == NULL && t != NULL;'

# The second arm without its guard: an empty row grants every record.
plant membership-empty-arm-unguarded src/compile.c testConformance \
  'ModelMembership.AColumnAgainstEveryKindOfOperandOfTheRecord' \
  '        empty_guard(q, seek.tie[k], &inner, here);' \
  '        truth(q, 1);'

# The case of a column with no value dropped from the second arm.
plant membership-null-row-dropped src/compile.c testConformance \
  'ModelMembership.AColumnAgainstEveryKindOfOperandOfTheRecord' \
  '  if (tie->inner_empty) {
    gdefssql_sb_kw(q->sb, " OR ");' \
  '  if (0) {
    gdefssql_sb_kw(q->sb, " OR ");'

# Two ties paired by an index, one arm of the four written: the other tie's
# empty-value case is lost.
plant membership-pair-arms-dropped src/compile.c testConformance \
  'ModelMembership.TwoTiesIndexedTogether' \
  '  for (empty = 1; empty < 4; empty++) {' \
  '  for (empty = 1; empty < 2; empty++) {'

# Of two sought columns, the arm for the one that has no value left out: a
# NULL column no longer reads as the empty text there.
plant membership-pair-null-arm-dropped src/compile.c testConformance \
  'ModelMembership.TwoTiesIndexedTogether' \
  '    for (nulls = 1; nulls <= can_null; nulls++) {' \
  '    for (nulls = 1; nulls <= 0 * can_null; nulls++) {'

# The constant paired with a tie left out of the join that the outer field's
# items drive: every row of the value is taken.
plant membership-pair-partner-dropped src/compile.c testConformance \
  'ModelMembership.ColumnsIndexedWithThePrincipal' \
  '  if (a->seek->with != NULL) {
    constant_plain(q, a->seek->with, inner, outer);' \
  '  if (0) {
    constant_plain(q, a->seek->with, inner, outer);'

# The no-value test without its correlation: "no entity has a value".
plant membership-no-value-uncorrelated src/compile.c testConformance \
  'ModelMembership.AColumnAgainstEveryKindOfOperandOfTheRecord' \
  '    col_is(q, it.a, "ent");
    gdefssql_sb_col(q->sb, f->owner->e, "rid");
    gdefssql_sb_kw(q->sb, " AND ");
    arm(q, f, &it, f->owner->e, k);' \
  '    arm(q, f, &it, f->owner->e, k);'

# A multi-valued outer field sought by a scalar subquery: its first value.
plant membership-scalar-subquery src/compile.c testConformance \
  'ModelMembership.AColumnAgainstEveryKindOfOperandOfTheRecord' \
  '        value_of(q, &values[k], &items[k]);' \
  '      {
        (void)items;
        char items_table[GDEFSSQL_NAME_CAP];
        char one[GDEFSSQL_NAME_CAP];
        next_alias(q, one);
        gdefssql_name_table(items_table, values[k].owner->tno,
            GDEFSSQL_ROLE_CURRENT, values[k].grp);
        gdefssql_sb_kw(q->sb, "(SELECT ");
        field_col(q, one, &values[k]);
        gdefssql_sb_kw(q->sb, " FROM ");
        gdefssql_sb_table(q->sb, items_table);
        gdefssql_sb_kw(q->sb, " ");
        gdefssql_sb_ident(q->sb, one);
        gdefssql_sb_kw(q->sb, " WHERE ");
        col_is(q, one, "ent");
        gdefssql_sb_col(q->sb, values[k].owner->e, "rid");
        gdefssql_sb_kw(q->sb, " AND ");
        col_is(q, one, "lang");
        empty_param(q);
        gdefssql_sb_kw(q->sb, ")");
      }'

# A scalar's guard without IS NOT NULL: UNKNOWN for a record with no
# creator, so that `not` hides it.
plant membership-scalar-guard-unknown src/compile.c testConformance \
  'ModelMembership.AColumnAgainstTheCreatorTheIdAndANumber' \
  '  if (o.nullable) {
    scalar(q, &o);
    gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
  }' \
  ''

# The guard of the where form in a path predicate: "no instance has a value"
# where "some instance has none" is meant, which grants a record with no item
# and hides one with a valueless item beside a value. The statement's text is
# what this library's tests can see; an engine backend's suite runs it
# (ModelNested.MembershipAlongAPathReadsEveryInstance).
plantm path-guard-where-form testQuery \
  'Compile.ANestedStatementIsOneTextWhateverThePage' \
  src/compile.c \
  '    Src at;
    at_instance(&o, &at);
    gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL FROM ");' \
  '    Src at;
    Src any = o;
    Src has = o;
    Src some;
    any.empty = 0;
    has.empty = 0;
    at_instance(&any, &some);
    at_instance(&has, &at);
    gdefssql_sb_kw(q->sb, "(");
    if (tie->outer_empty) {
      gdefssql_sb_kw(q->sb, "NOT EXISTS (SELECT NULL FROM ");
      q->path->from(q, &some);
      gdefssql_sb_kw(q->sb, " WHERE ");
      scalar(q, &some);
      gdefssql_sb_kw(q->sb, " IS NOT NULL");
      exists_close(q);
      gdefssql_sb_kw(q->sb, " OR ");
    }
    gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL FROM ");' \
  src/compile.c \
  '    empty_param(q);
    exists_close(q);
    return;
  }
  if (o.kind == SRC_FIELD) {' \
  '    empty_param(q);
    exists_close(q);
    gdefssql_sb_kw(q->sb, ")");
    return;
  }
  if (o.kind == SRC_FIELD) {'

# A REVERSE that does not ask its target's condition on the field it is
# reached by, on either way in.
plantm reverse-ignores-condition testQuery \
  'Compile.ANestedStatementIsOneTextWhateverThePage' \
  src/nested.c \
  '    and_visible(c, &in->s[k], &c->nq->nodes[node].targets[k], at);' \
  '    (void)at;' \
  src/nested.c \
  '      and_visible(c, &in->s[k], &n->targets[k], at);
      join_close' \
  '      (void)at;
      join_close'

# A copy still being built is read.
plant pending-copy-read src/backend.c testConformance \
  'ModelCopiesQuery.EveryCopyStateAnswersAlike' \
  '    if (h->ready && !h->dropped && chain_is(' \
  '    if (!h->dropped && chain_is('

# A copy is taken whose chain only starts with the query's.
plant longer-chain-copy-read src/backend.c testConformance \
  'ModelCopiesQuery.EveryCopyStateAnswersAlike' \
  '    at += order[i].len;
  }
  return at == len;' \
  '    at += order[i].len;
  }
  return 1;'

# A comparison under OR narrows the base as one every row must meet.
plant seek-under-or src/nested.c testConformance \
  'ModelCopiesQuery.EveryCopyStateAnswersAlike' \
  '  if (n->op == GDEFSTOR_QUERY_AND) {
    for (i = 0; n->children != NULL && i < n->child_count; i++) {
      found += seeks(' \
  '  if (n->op == GDEFSTOR_QUERY_AND || n->op == GDEFSTOR_QUERY_OR) {
    for (i = 0; n->children != NULL && i < n->child_count; i++) {
      found += seeks('

# A test column is answered from a copy.
plant test-column-reads-copy src/nested.c testQuery \
  'Compile.ATestColumnAndAFieldConditionReadNoCopy' \
  '    predicate(c, column->tests[k], &in->s[k], NULL, 0);' \
  '    predicate(c, column->tests[k], &in->s[k], NULL, 1);'

# A field condition is answered from a copy.
plant field-condition-reads-copy src/nested.c testQuery \
  'Compile.ATestColumnAndAFieldConditionReadNoCopy' \
  '    predicate(c, t->conditions[i].when, s, NULL, 0);' \
  '    predicate(c, t->conditions[i].when, s, NULL, 1);'

# The stale-object plant. A plant's copy starts from the finished build, so the
# edit has to be compiled into it; this one is made not to be (the object that
# depends on the edit is left looking up to date), and the gate has to refuse it
# as a STALE OBJECT. If it ever passes instead, a warm copy could pass with the
# defect never built in.
plant_stale stale-object src/compile.c testAgreement \
  'Agreement.RandomQueriesMatchTheReferenceScan' \
  '      int want_first = !s->descending;' \
  '      int want_first = s->descending;'

plant_finish
