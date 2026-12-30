/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2026 Corey Pennycuff
 *
 * This file is part of Ghoti.io Defiant Storage SQL.
 *
 * Ghoti.io Defiant Storage SQL is free software: you can redistribute it
 * and/or modify it under the terms of the GNU Lesser General Public License
 * version 3 as published by the Free Software Foundation.
 *
 * Ghoti.io Defiant Storage SQL is distributed in the hope that it will be
 * useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * @file
 *
 * The query compiler (compile.h): the port's query form over entities,
 * written as SQL that means exactly what gdefstor_model_scan() answers.
 *
 * Two properties carry the whole correctness argument, and each comparison
 * form below keeps both:
 *
 * - **Some pair.** A comparison holds when some value of the left set and
 *   some value of the right stand in the relation. A FIELD's set is the
 *   values of its column over the entity's current items; an empty set (no
 *   item, or every item without a value) makes every comparison false.
 * - **Two-valued.** Every comparison is TRUE or FALSE, never SQL's UNKNOWN,
 *   so `NOT` is the port's `not`. An `IN (subquery)` whose left side is a
 *   key and whose subquery selects keys cannot be UNKNOWN; neither can
 *   `EXISTS`; a nullable column is guarded with `IS NOT NULL`.
 *
 * And one rule of values: **one fallback order.** A row of a shared group
 * with the empty language is the item itself; one with a tag is that
 * language's translation; a row of a per-language list carries its list's
 * language (model.h). The query names languages L1..Ln, the entity's source
 * follows them, and the source stops the order: Lk is consulted only where
 * the source is none of L1..Lk. So a shared field reads the '' rows; a
 * translatable value is the translation of the first consulted Lk that has
 * one, else the '' row's; and a per-language list is the rows of the first
 * consulted Lk that marks a list on the list's holder, else of the source.
 * An operand flagged SOURCE is read with no L at all. A predicate is a UNION
 * ALL of one select per L and one for the source, each testing its own column
 * and refusing the rows an earlier language hides; a value (a sort key, a
 * field compared with a field) is a COALESCE over one left join per L.
 *
 * Inside an EXISTS the inner entity's **flat** fields (single, in the root
 * group, not per-language, not personal, and not translatable or read with
 * SOURCE) are columns of one row r, read from there: a comparison is a
 * two-valued expression on r.vK, and r's columns can be sought. An EXISTS
 * that ties such a column to the outer entity by equality is driven from the
 * outer value, and the empty-value cases EMPTY_IF_NONE adds are a second
 * EXISTS; see exists() for the argument.
 */

#include <ghoti.io/defiant-storage-sql/macros.h>
#include "compile_internal.h"

#include <ghoti.io/cutil/allocator.h>
#include <stdio.h>
#include <string.h>

static void refuse(Qc * q, GDEFSTOR_Result rc) {
  if (q->rc == GDEFSTOR_OK) {
    q->rc = rc;
  }
}

static int failed(const Qc * q) {
  return q->rc != GDEFSTOR_OK || q->sb->rc != GDEFSTOR_OK;
}

static void next_alias(Qc * q, char out[GDEFSSQL_NAME_CAP]) {
  gdefssql_name_alias(out, q->alias);
  q->alias += 1;
}

static void scope_tables(Qc * q, const Scope * s) {
  char t[GDEFSSQL_NAME_CAP];
  gdefssql_name_table(t, s->tno, GDEFSSQL_ROLE_ENTITY, 0);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, s->e);
  gdefssql_sb_kw(q->sb, " JOIN ");
  gdefssql_name_table(t, s->tno, GDEFSSQL_ROLE_NOW, 0);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, s->n);
  gdefssql_sb_kw(q->sb, " ON ");
  gdefssql_sb_col(q->sb, s->n, "rid");
  gdefssql_sb_kw(q->sb, " = ");
  gdefssql_sb_col(q->sb, s->e, "rid");
}

/* ---- operands ------------------------------------------------------------- */

static int resolve_field(const GDEFSTOR_Type * t, const char * path,
    size_t path_len, GDEFSTOR_FieldInfo * out) {
  size_t at = 0;
  if (path == NULL || path_len == 0 ||
      gdefstor_type_find(t, path, path_len, &at) != GDEFSTOR_OK) {
    return 0;
  }
  memset(out, 0, sizeof *out);
  out->size = sizeof *out;
  if (gdefstor_type_field(t, at, out) != GDEFSTOR_OK) {
    return 0;
  }
  /* A group holds no value, a retired field cannot be asked, and a personal
   * value is ciphertext only a blind index could match. */
  return out->type != GDEFSTOR_FIELD_GROUP && !out->retired &&
         (out->flags & GDEFSTOR_FIELD_PERSONAL) == 0;
}

static void resolve_kind(Qc * q, const GDEFSTOR_QueryOperand * o,
    const Scope * s, int is_outer, Src * out);

static int field_info(const GDEFSTOR_Type * t, size_t at,
    GDEFSTOR_FieldInfo * out) {
  memset(out, 0, sizeof *out);
  out->size = sizeof *out;
  return gdefstor_type_field(t, at, out) == GDEFSTOR_OK;
}

/* Where field @p f (number @p at) of @p owner is read, by @p nlang languages:
 * its group and column, whether its value is layered or its rows are a
 * language's list, and for those the outermost per-language field over them. */
static void field_source(Qc * q, const Scope * owner, size_t at,
    const GDEFSTOR_FieldInfo * f, size_t nlang, Src * out) {
  GDEFSTOR_FieldInfo up = *f;
  size_t i = at;
  int multiple = (f->flags & GDEFSTOR_FIELD_MULTIPLE) != 0;
  out->kind = SRC_FIELD;
  out->owner = owner;
  out->type = f->type;
  out->scale = f->scale;
  out->multiple = multiple;
  out->grp = multiple ? f->group : f->in_group;
  out->col = multiple ? 0 : f->column;
  out->nlang = nlang;
  out->items_of = multiple ? at : f->parent;
  out->localized = 0;
  for (;;) {
    if ((up.flags & GDEFSTOR_FIELD_PER_LANGUAGE) != 0) {
      out->localized = 1;
      out->list = i;
    }
    if (up.parent == GDEFSTOR_TYPE_ROOT) {
      break;
    }
    i = up.parent;
    if (!field_info(owner->type, i, &up)) {
      refuse(q, GDEFSTOR_ERR_INVALID);
      return;
    }
  }
  out->trans =
      !out->localized && (f->flags & GDEFSTOR_FIELD_TRANSLATABLE) != 0;
  out->fid = f->id;
  out->copied =
      out->trans && (f->flags & (GDEFSTOR_FIELD_INDEXED |
                                    GDEFSTOR_FIELD_PERSONAL)) ==
                        GDEFSTOR_FIELD_INDEXED;
  /* No language of the order has a translation: what a filter or a sort reads
   * is the shared row, as with no order at all. */
  if (q->reads_copies && out->copied && owner->use != NULL &&
      owner->use->read == GDEFSSQL_COPY_SHARED) {
    out->nlang = 0;
  }
}

/* Whether @p u's copy holds field @p id. */
static int copy_holds(const GDEFSSQL_CopyUse * u, uint32_t id) {
  size_t i = 0;
  while (i < u->fields_len) {
    uint64_t v = 0;
    while (i < u->fields_len && u->fields[i] >= '0' && u->fields[i] <= '9' &&
           v <= UINT32_MAX) {
      v = v * 10 + (uint64_t)(u->fields[i] - '0');
      i += 1;
    }
    if (v == id) {
      return 1;
    }
    while (i < u->fields_len && u->fields[i] != ',') {
      i += 1;
    }
    i += 1;
  }
  return 0;
}

const GDEFSSQL_CopyUse * gdefssql_c_saved_copy(const Qc * q, const Src * f) {
  const GDEFSSQL_CopyUse * u;
  if (!q->reads_copies || f->kind != SRC_FIELD || !f->copied ||
      f->nlang == 0) {
    return NULL;
  }
  u = f->owner->use;
  return u != NULL && u->read == GDEFSSQL_COPY_SAVED && copy_holds(u, f->fid)
             ? u
             : NULL;
}

void gdefssql_c_copy_table(const Src * f, char out[GDEFSSQL_NAME_CAP]) {
  gdefssql_name_table(out, f->owner->tno, GDEFSSQL_ROLE_COPY, f->grp);
}

static void resolve(Qc * q, const GDEFSTOR_QueryOperand * o,
    const Scope * here, const Scope * outer, Src * out) {
  int is_outer = (o->flags & GDEFSTOR_QUERY_OUTER) != 0;
  const Scope * s = is_outer ? outer : here;
  memset(out, 0, sizeof *out);
  /* A path predicate's operands name instances, and so does an OUTER one
   * in an EXISTS of it. */
  if (q->path != NULL && o->kind != GDEFSTOR_QUERY_VALUES &&
      (here == NULL || is_outer)) {
    q->path->resolve(q, o, out);
    return;
  }
  if ((o->flags & ~(GDEFSTOR_QUERY_OUTER | GDEFSTOR_QUERY_EMPTY_IF_NONE |
           GDEFSTOR_QUERY_AS_TEXT | GDEFSTOR_QUERY_SOURCE)) != 0 ||
      (is_outer && outer == NULL) ||
      ((o->flags & GDEFSTOR_QUERY_SOURCE) != 0 &&
          o->kind != GDEFSTOR_QUERY_FIELD)) {
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
  resolve_kind(q, o, s, is_outer, out);
  if (failed(q)) {
    return;
  }
  if ((o->flags & GDEFSTOR_QUERY_EMPTY_IF_NONE) != 0) {
    /* A text or reference field with no value is the empty text. */
    if (out->kind != SRC_FIELD || (out->type != GDEFSTOR_FIELD_TEXT &&
                                      out->type != GDEFSTOR_FIELD_REFERENCE)) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    out->empty = 1;
  }
  if ((o->flags & GDEFSTOR_QUERY_AS_TEXT) != 0) {
    /* A reference compared by its bytes: the columns are text already. */
    if (out->kind == SRC_VALUES || out->type != GDEFSTOR_FIELD_REFERENCE) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    out->type = GDEFSTOR_FIELD_TEXT;
  }
}

static void resolve_kind(Qc * q, const GDEFSTOR_QueryOperand * o,
    const Scope * s, int is_outer, Src * out) {
  switch (o->kind) {
  case GDEFSTOR_QUERY_FIELD: {
    GDEFSTOR_FieldInfo f;
    size_t at = 0;
    if (!resolve_field(s->type, o->field, o->field_len, &f) ||
        gdefstor_type_find(s->type, o->field, o->field_len, &at) !=
            GDEFSTOR_OK) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    field_source(q, s, at, &f,
        (o->flags & GDEFSTOR_QUERY_SOURCE) != 0
            ? 0
            : q->plan->query->language_count,
        out);
    return;
  }
  case GDEFSTOR_QUERY_VALUES: {
    size_t i;
    if (is_outer || (o->values == NULL && o->value_count != 0) ||
        o->value_count > GDEFSTOR_QUERY_MAX_TEXTS) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    out->kind = SRC_VALUES;
    out->values = o->values;
    out->nvalues = o->value_count;
    out->scale = -1;
    for (i = 0; i < o->value_count; i++) {
      const GDEFSTOR_Value * v = &o->values[i];
      if (v->type < GDEFSTOR_FIELD_TEXT || v->type >= GDEFSTOR_FIELD_GROUP ||
          (out->type != 0 && v->type != out->type) || v->subject_len != 0 ||
          (v->bytes == NULL && v->len != 0)) {
        refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
        return;
      }
      out->type = v->type;
    }
    return;
  }
  case GDEFSTOR_QUERY_META:
    out->kind = SRC_SCALAR;
    switch (o->meta) {
    case GDEFSTOR_META_PUBLISHED:
      out->alias = s->n;
      out->column = "pub";
      out->type = GDEFSTOR_FIELD_BOOLEAN;
      return;
    case GDEFSTOR_META_DELETED:
      out->alias = s->n;
      out->column = "del";
      out->type = GDEFSTOR_FIELD_BOOLEAN;
      return;
    case GDEFSTOR_META_CREATOR:
      /* The system created it: no value. */
      out->alias = s->e;
      out->column = "creator";
      out->type = GDEFSTOR_FIELD_REFERENCE;
      out->nullable = 1;
      return;
    case GDEFSTOR_META_CREATED:
      out->alias = s->e;
      out->column = "created";
      out->type = GDEFSTOR_FIELD_DATETIME;
      return;
    case GDEFSTOR_META_REVISION:
      out->alias = s->e;
      out->column = "rev";
      out->type = GDEFSTOR_FIELD_INTEGER;
      return;
    case GDEFSTOR_META_REVISION_WHO:
      out->who = s;
      out->type = GDEFSTOR_FIELD_REFERENCE;
      out->nullable = 1;
      return;
    default:
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
  case GDEFSTOR_QUERY_ENTITY:
    out->kind = SRC_SCALAR;
    out->alias = s->e;
    out->column = "pid";
    out->type = GDEFSTOR_FIELD_REFERENCE;
    return;
  default:
    /* A CONST is a blind MAC's alone (blind_node()); any other kind is not
     * an operand of this form. */
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
}

static int ordered(int type) {
  return type == 0 || type == GDEFSTOR_FIELD_INTEGER ||
         type == GDEFSTOR_FIELD_DECIMAL || type == GDEFSTOR_FIELD_FLOAT ||
         type == GDEFSTOR_FIELD_DATE || type == GDEFSTOR_FIELD_DATETIME;
}

static int same_class(const Src * a, const Src * b) {
  if (a->type == 0 || b->type == 0) {
    return 1;
  }
  if (a->type != b->type) {
    return 0;
  }
  return a->type != GDEFSTOR_FIELD_DECIMAL || a->scale < 0 || b->scale < 0 ||
         a->scale == b->scale;
}

/* ---- comparisons ---------------------------------------------------------- */

static const char * sql_op(int op) {
  switch (op) {
  case GDEFSTOR_QUERY_LT:
    return " < ";
  case GDEFSTOR_QUERY_LE:
    return " <= ";
  case GDEFSTOR_QUERY_GT:
    return " > ";
  case GDEFSTOR_QUERY_GE:
    return " >= ";
  default:
    return " = ";
  }
}

static int holds(int op, int c) {
  switch (op) {
  case GDEFSTOR_QUERY_LT:
    return c < 0;
  case GDEFSTOR_QUERY_LE:
    return c <= 0;
  case GDEFSTOR_QUERY_GT:
    return c > 0;
  case GDEFSTOR_QUERY_GE:
    return c >= 0;
  default:
    return c == 0;
  }
}

static void truth(Qc * q, int value) {
  /* No literal: a constant truth is written without a constant. */
  gdefssql_sb_kw(q->sb, value ? "(NULL IS NULL)" : "(NULL IS NOT NULL)");
}

static void value_param(Qc * q, const GDEFSTOR_Value * v) {
  GDEFSSQL_Datum d;
  gdefssql_value_datum(v, &d);
  gdefssql_sb_param(q->sb, &d);
}

/* Language @p k of the query's order, bound. */
static void lang_param(Qc * q, size_t k) {
  GDEFSSQL_Datum d;
  memset(&d, 0, sizeof d);
  d.kind = GDEFSSQL_DATUM_TEXT;
  d.bytes = (const uint8_t *)q->plan->query->languages[k].tag;
  d.len = q->plan->query->languages[k].len;
  gdefssql_sb_param(q->sb, &d);
}

/* The empty text, bound. */
static void empty_param(Qc * q) {
  GDEFSSQL_Datum d;
  memset(&d, 0, sizeof d);
  d.kind = GDEFSSQL_DATUM_TEXT;
  d.bytes = (const uint8_t *)"";
  d.len = 0;
  gdefssql_sb_param(q->sb, &d);
}

/* The column of a FIELD source, under alias @p alias. */
static void field_col(Qc * q, const char * alias, const Src * f) {
  if (f->folded) {
    char folded[GDEFSSQL_NAME_CAP];
    gdefssql_name_column(folded, f->col, GDEFSSQL_COLUMN_FOLDED);
    gdefssql_sb_col(q->sb, alias, folded);
    return;
  }
  char col[GDEFSSQL_NAME_CAP];
  gdefssql_name_column(col, f->col, 0);
  gdefssql_sb_col(q->sb, alias, col);
}

/* ---- the rows the order shows --------------------------------------------- */

static void col_is(Qc * q, const char * alias, const char * col) {
  gdefssql_sb_col(q->sb, alias, col);
  gdefssql_sb_kw(q->sb, " = ");
}

static void same_col(Qc * q, const char * a, const char * b,
    const char * col) {
  col_is(q, a, col);
  gdefssql_sb_col(q->sb, b, col);
}

/* `alias.lang = ?` or `alias.lang IN (?, ...)` of languages @p from to
 * @p to, exclusive. */
static void lang_among(Qc * q, const char * alias, size_t from, size_t to) {
  size_t k;
  gdefssql_sb_col(q->sb, alias, "lang");
  if (to - from == 1) {
    gdefssql_sb_kw(q->sb, " = ");
    lang_param(q, from);
    return;
  }
  gdefssql_sb_kw(q->sb, " IN (");
  for (k = from; k < to; k++) {
    gdefssql_sb_kw(q->sb, k == from ? "" : ", ");
    lang_param(q, k);
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* The source is none of L1..L(k+1), so L(k+1) is consulted. */
static void reaches(Qc * q, const char * ent, size_t k) {
  size_t i;
  gdefssql_sb_kw(q->sb, "NOT ");
  gdefssql_sb_col(q->sb, ent, "srclang");
  gdefssql_sb_kw(q->sb, " IN (");
  for (i = 0; i <= k; i++) {
    gdefssql_sb_kw(q->sb, i == 0 ? "" : ", ");
    lang_param(q, i);
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* Row @p m is of one of the first @p n languages, and one consulted. */
static void consulted(Qc * q, const char * m, const char * ent, size_t n) {
  size_t k;
  lang_among(q, m, 0, n);
  gdefssql_sb_kw(q->sb, " AND (");
  for (k = 0; k < n; k++) {
    gdefssql_sb_kw(q->sb, k == 0 ? "" : " OR ");
    if (n > 1) {
      col_is(q, m, "lang");
      lang_param(q, k);
      gdefssql_sb_kw(q->sb, " AND ");
    }
    reaches(q, ent, k);
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* The entity @p ent's row id, and its join as @p x. */
static void join_entity(Qc * q, const Src * f, const char * x,
    const char * a) {
  char t[GDEFSSQL_NAME_CAP];
  gdefssql_sb_kw(q->sb, " JOIN ");
  gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_ENTITY, 0);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, x);
  gdefssql_sb_kw(q->sb, " ON ");
  col_is(q, x, "rid");
  gdefssql_sb_col(q->sb, a, "ent");
}

/* A localized item climbs, a join a level, to the item of the outermost
 * per-language list over it; @p it->top is that row's alias. */
static void climb(Qc * q, const Src * f, Item * it) {
  GDEFSTOR_FieldInfo at;
  size_t i = f->items_of;
  strcpy(it->top, it->a);
  while (!failed(q) && i != f->list) {
    char c[GDEFSSQL_NAME_CAP];
    char t[GDEFSSQL_NAME_CAP];
    if (!field_info(f->owner->type, i, &at) ||
        at.parent == GDEFSTOR_TYPE_ROOT ||
        !field_info(f->owner->type, at.parent, &at)) {
      refuse(q, GDEFSTOR_ERR_INVALID);
      return;
    }
    next_alias(q, c);
    gdefssql_sb_kw(q->sb, " JOIN ");
    gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_CURRENT, at.group);
    gdefssql_sb_table(q->sb, t);
    gdefssql_sb_kw(q->sb, " ");
    gdefssql_sb_ident(q->sb, c);
    gdefssql_sb_kw(q->sb, " ON ");
    same_col(q, c, it->a, "ent");
    gdefssql_sb_kw(q->sb, " AND ");
    same_col(q, c, it->a, "lang");
    gdefssql_sb_kw(q->sb, " AND ");
    col_is(q, c, "item");
    gdefssql_sb_col(q->sb, it->top, "parent");
    strcpy(it->top, c);
    i = field_info(f->owner->type, i, &at) ? at.parent : f->list;
  }
}

/* The end of a correlated EXISTS, with the dialect's fence against its
 * being turned into a join. */
static void exists_close(Qc * q) {
  if (q->d->exists_fence != NULL) {
    gdefssql_sb_kw(q->sb, q->d->exists_fence);
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* EXISTS a row of the list's holder, in the languages @p from to @p to (or,
 * when @p from is @p to, in any consulted of the first @p to), that marks a
 * list. */
static void marks(Qc * q, const Src * f, const Item * it, const char * ent,
    size_t from, size_t to) {
  GDEFSTOR_FieldInfo list;
  char m[GDEFSSQL_NAME_CAP];
  char t[GDEFSSQL_NAME_CAP];
  char col[GDEFSSQL_NAME_CAP];
  if (!field_info(f->owner->type, f->list, &list)) {
    refuse(q, GDEFSTOR_ERR_INVALID);
    return;
  }
  next_alias(q, m);
  gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL FROM ");
  gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_CURRENT, list.in_group);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, m);
  gdefssql_sb_kw(q->sb, " WHERE ");
  same_col(q, m, it->a, "ent");
  gdefssql_sb_kw(q->sb, " AND ");
  if (from == to) {
    consulted(q, m, ent, to);
  } else {
    lang_among(q, m, from, to);
  }
  gdefssql_sb_kw(q->sb, " AND ");
  col_is(q, m, "item");
  gdefssql_sb_col(q->sb, it->top, "parent");
  gdefssql_sb_kw(q->sb, " AND ");
  gdefssql_name_column(col, list.marker, 0);
  gdefssql_sb_col(q->sb, m, col);
  gdefssql_sb_kw(q->sb, " IS NOT NULL");
  exists_close(q);
}

/* NOT EXISTS a translation of item @p it with a value, in the languages
 * @p from to @p to as marks() takes them: what would hide this row. */
static void unhidden(Qc * q, const Src * f, const Item * it,
    const char * ent, size_t from, size_t to) {
  char p[GDEFSSQL_NAME_CAP];
  char t[GDEFSSQL_NAME_CAP];
  next_alias(q, p);
  gdefssql_sb_kw(q->sb, " AND NOT EXISTS (SELECT NULL FROM ");
  gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_CURRENT, f->grp);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, p);
  gdefssql_sb_kw(q->sb, " WHERE ");
  same_col(q, p, it->a, "ent");
  gdefssql_sb_kw(q->sb, " AND ");
  if (from == to) {
    consulted(q, p, ent, to);
  } else {
    lang_among(q, p, from, to);
  }
  gdefssql_sb_kw(q->sb, " AND ");
  same_col(q, p, it->a, "item");
  gdefssql_sb_kw(q->sb, " AND ");
  field_col(q, p, f);
  gdefssql_sb_kw(q->sb, " IS NOT NULL");
  exists_close(q);
}

/* How many places a field's rows can come from: each language, then the
 * source. */
static size_t arms(const Src * f) {
  return f->trans || f->localized ? f->nlang + 1 : 1;
}

static int needs_entity(const Src * f) {
  return f->localized || (f->trans && f->nlang > 0);
}

/* Row @p it->a is the one shown, taken from place @p k of arms(). */
static void arm(Qc * q, const Src * f, const Item * it, const char * ent,
    size_t k) {
  int source = k + 1 == arms(f);
  if (f->localized) {
    if (!source) {
      col_is(q, it->a, "lang");
      lang_param(q, k);
      gdefssql_sb_kw(q->sb, " AND ");
      reaches(q, ent, k);
      gdefssql_sb_kw(q->sb, " AND ");
      marks(q, f, it, ent, k, k + 1);
      if (k > 0) {
        gdefssql_sb_kw(q->sb, " AND NOT ");
        marks(q, f, it, ent, 0, k);
      }
      return;
    }
    col_is(q, it->a, "lang");
    gdefssql_sb_col(q->sb, ent, "srclang");
    if (f->nlang > 0) {
      gdefssql_sb_kw(q->sb, " AND NOT ");
      marks(q, f, it, ent, f->nlang, f->nlang);
    }
    return;
  }
  col_is(q, it->a, "lang");
  if (!source) {
    lang_param(q, k);
    gdefssql_sb_kw(q->sb, " AND ");
    reaches(q, ent, k);
    if (k > 0) {
      unhidden(q, f, it, ent, 0, k);
    }
    return;
  }
  empty_param(q);
  if (f->trans && f->nlang > 0) {
    unhidden(q, f, it, ent, f->nlang, f->nlang);
  }
}

/* A fresh item of @p f, its row in the FROM list already: the translation
 * joins of a translatable value, the climb of a localized one. */
static void item_joins(Qc * q, const Src * f, Item * it) {
  size_t k;
  if (f->trans) {
    for (k = 0; k < f->nlang; k++) {
      char t[GDEFSSQL_NAME_CAP];
      next_alias(q, it->tr[k]);
      gdefssql_sb_kw(q->sb, " LEFT JOIN ");
      gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_CURRENT, f->grp);
      gdefssql_sb_table(q->sb, t);
      gdefssql_sb_kw(q->sb, " ");
      gdefssql_sb_ident(q->sb, it->tr[k]);
      gdefssql_sb_kw(q->sb, " ON ");
      same_col(q, it->tr[k], it->a, "ent");
      gdefssql_sb_kw(q->sb, " AND ");
      col_is(q, it->tr[k], "lang");
      lang_param(q, k);
      gdefssql_sb_kw(q->sb, " AND ");
      same_col(q, it->tr[k], it->a, "item");
      gdefssql_sb_kw(q->sb, " AND ");
      reaches(q, f->owner->e, k);
    }
  }
  if (f->localized) {
    climb(q, f, it);
  }
}

/* The rows of @p f's group that hold the items shown: the '' rows of a shared
 * group, the shown list's of a per-language one. */
static void in_rows(Qc * q, const Src * f, const Item * it) {
  size_t k;
  if (!f->localized) {
    col_is(q, it->a, "lang");
    empty_param(q);
    return;
  }
  gdefssql_sb_kw(q->sb, "(");
  for (k = 0; k < arms(f); k++) {
    gdefssql_sb_kw(q->sb, k == 0 ? "(" : " OR (");
    arm(q, f, it, f->owner->e, k);
    gdefssql_sb_kw(q->sb, ")");
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* The value shown of item @p it: its column, or, translatable, the first
 * translation that has one over it. */
static void value_of(Qc * q, const Src * f, const Item * it) {
  size_t k;
  if (!f->trans || f->nlang == 0) {
    field_col(q, it->a, f);
    return;
  }
  gdefssql_sb_kw(q->sb, "COALESCE(");
  for (k = 0; k < f->nlang; k++) {
    field_col(q, it->tr[k], f);
    gdefssql_sb_kw(q->sb, ", ");
  }
  field_col(q, it->a, f);
  gdefssql_sb_kw(q->sb, ")");
}

static void scalar(Qc * q, const Src * s) {
  if (s->at != NULL) {
    q->path->value(q, s);
    return;
  }
  if (s->who != NULL) {
    /* (SELECT NULLIF(r.who, '') FROM tN_r r WHERE r.rid = e.rid AND r.rev =
     * e.rev): the newest revision's author, none for the system's or for no
     * revision, by the revision table's key. */
    char a[GDEFSSQL_NAME_CAP];
    char t[GDEFSSQL_NAME_CAP];
    next_alias(q, a);
    gdefssql_sb_kw(q->sb, "(SELECT NULLIF(");
    gdefssql_sb_col(q->sb, a, "who");
    gdefssql_sb_kw(q->sb, ", ");
    empty_param(q);
    gdefssql_sb_kw(q->sb, ") FROM ");
    gdefssql_name_table(t, s->who->tno, GDEFSSQL_ROLE_REVISION, 0);
    gdefssql_sb_table(q->sb, t);
    gdefssql_sb_kw(q->sb, " ");
    gdefssql_sb_ident(q->sb, a);
    gdefssql_sb_kw(q->sb, " WHERE ");
    gdefssql_sb_col(q->sb, a, "rid");
    gdefssql_sb_kw(q->sb, " = ");
    gdefssql_sb_col(q->sb, s->who->e, "rid");
    gdefssql_sb_kw(q->sb, " AND ");
    gdefssql_sb_col(q->sb, a, "rev");
    gdefssql_sb_kw(q->sb, " = ");
    gdefssql_sb_col(q->sb, s->who->e, "rev");
    gdefssql_sb_kw(q->sb, ")");
    return;
  }
  gdefssql_sb_col(q->sb, s->alias, s->column);
}

/* One side of a comparison, as an expression: the field's column under
 * @p alias, a scalar, or (VALUES) value @p k. */
static void side(Qc * q, const Src * s, const char * alias, size_t k) {
  if (s->kind == SRC_FIELD && s->coalesced) {
    gdefssql_sb_kw(q->sb, "COALESCE(");
    field_col(q, alias, s);
    gdefssql_sb_kw(q->sb, ", ");
    empty_param(q);
    gdefssql_sb_kw(q->sb, ")");
  } else if (s->kind == SRC_FIELD) {
    field_col(q, alias, s);
  } else if (s->kind == SRC_SCALAR) {
    scalar(q, s);
  } else if (s->folded) {
    gdefssql_sb_folded(q->sb, s->values[k].bytes, s->values[k].len);
  } else {
    value_param(q, &s->values[k]);
  }
}

static int text_op(int op) {
  return op == GDEFSTOR_QUERY_CONTAINS || op == GDEFSTOR_QUERY_STARTS_WITH;
}

/* A text predicate's call, up to its first argument. */
static void position_open(Qc * q) {
  gdefssql_sb_kw(q->sb,
      q->d->text_position != NULL ? q->d->text_position : "instr");
  gdefssql_sb_kw(q->sb, "(");
}

/* After the haystack and the needle: the position is 1 for a prefix, and
 * above 0 wherever the needle is. */
static void position_close(Qc * q, int op) {
  gdefssql_sb_kw(q->sb, ")");
  gdefssql_sb_kw(q->sb, op == GDEFSTOR_QUERY_STARTS_WITH ? " = " : " > ");
  gdefssql_sb_int(q->sb, op == GDEFSTOR_QUERY_STARTS_WITH ? 1 : 0);
}

/* `l op r` of one value of each side. */
static void relate(Qc * q, int op, const Src * l, const Src * r,
    const char * alias, size_t k) {
  if (text_op(op)) {
    position_open(q);
    side(q, l, alias, k);
    gdefssql_sb_kw(q->sb, ", ");
    side(q, r, alias, k);
    position_close(q, op);
    return;
  }
  side(q, l, alias, k);
  gdefssql_sb_kw(q->sb, sql_op(op));
  side(q, r, alias, k);
}

/* `l op r` of values @p from to @p to of the VALUES side, joined by OR in a
 * balanced tree: an engine bounds an expression's depth. */
static void relate_any(Qc * q, int op, const Src * l, const Src * r,
    const char * alias, size_t from, size_t to) {
  size_t mid = from + (to - from + 1) / 2;
  if (to - from == 1) {
    relate(q, op, l, r, alias, from);
    return;
  }
  gdefssql_sb_kw(q->sb, "(");
  relate_any(q, op, l, r, alias, from, mid);
  gdefssql_sb_kw(q->sb, " OR ");
  relate_any(q, op, l, r, alias, mid, to);
  gdefssql_sb_kw(q->sb, ")");
}

/* `l op r` for every value of the one VALUES side, joined by OR; `x IN (?,
 * ...)` for equality against several. @p alias is the FIELD side's alias. */
static void against_values(Qc * q, int op, const Src * l, const Src * r,
    const char * alias) {
  const Src * vals = l->kind == SRC_VALUES ? l : r;
  const Src * other = l->kind == SRC_VALUES ? r : l;
  size_t i;
  if (op == GDEFSTOR_QUERY_EQ && vals->nvalues > 1) {
    side(q, other, alias, 0);
    gdefssql_sb_kw(q->sb, " IN (");
    for (i = 0; i < vals->nvalues; i++) {
      gdefssql_sb_kw(q->sb, i == 0 ? "" : ", ");
      value_param(q, &vals->values[i]);
    }
    gdefssql_sb_kw(q->sb, ")");
    return;
  }
  if (vals->nvalues == 1) {
    gdefssql_sb_kw(q->sb, "(");
    relate(q, op, l, r, alias, 0);
    gdefssql_sb_kw(q->sb, ")");
    return;
  }
  relate_any(q, op, l, r, alias, 0, vals->nvalues);
}

/* What one item of a field must satisfy: @p op between @p l and @p r, or
 * (op 0) that it has a value. */
typedef struct Cond {
  int op;
  const Src * l;
  const Src * r;
} Cond;

static void condition(Qc * q, const Src * f, const Cond * c,
    const char * a) {
  if (c->op == 0) {
    field_col(q, a, f);
    gdefssql_sb_kw(q->sb, " IS NOT NULL");
  } else if (c->l->kind == SRC_VALUES || c->r->kind == SRC_VALUES) {
    against_values(q, c->op, c->l, c->r, a);
  } else {
    /* A scalar is one value: a NULL one compares UNKNOWN, which selects
     * no item, so the IN is false, as an empty set is. */
    relate(q, c->op, c->l, c->r, a, 0);
  }
}

/* SELECT a.ent FROM tN_cG a [its entity, its climb] WHERE <shown from place
 * @p k> AND <cond>. */
static void branch(Qc * q, const Src * f, const Cond * c, size_t k) {
  Item it;
  char x[GDEFSSQL_NAME_CAP];
  char t[GDEFSSQL_NAME_CAP];
  next_alias(q, it.a);
  gdefssql_sb_kw(q->sb, "SELECT ");
  gdefssql_sb_col(q->sb, it.a, "ent");
  gdefssql_sb_kw(q->sb, " FROM ");
  gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_CURRENT, f->grp);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, it.a);
  x[0] = '\0';
  if (needs_entity(f)) {
    next_alias(q, x);
    join_entity(q, f, x, it.a);
  }
  if (f->localized) {
    climb(q, f, &it);
  }
  gdefssql_sb_kw(q->sb, " WHERE ");
  arm(q, f, &it, x, k);
  gdefssql_sb_kw(q->sb, " AND ");
  condition(q, f, c, it.a);
}

/* Whether @p c compares @p f with constants: what a saved copy answers. */
static int against_constants(const Src * f, const Cond * c) {
  return c->op != 0 && (c->l == f ? c->r : c->l)->kind == SRC_VALUES;
}

/* `FROM tN_lG a WHERE a.cno = ?` of the copy @p u, naming @p a. */
static void copy_rows(Qc * q, const Src * f, const GDEFSSQL_CopyUse * u,
    char a[GDEFSSQL_NAME_CAP]) {
  char t[GDEFSSQL_NAME_CAP];
  gdefssql_c_copy_table(f, t);
  gdefssql_sb_kw(q->sb, " FROM ");
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, a);
  gdefssql_sb_kw(q->sb, " WHERE ");
  col_is(q, a, "cno");
  gdefssql_sb_int(q->sb, (int64_t)u->number);
}

/* owner.rid IN (SELECT ...): some item shown of the field's group satisfies
 * the condition. A select for each place the value shown can be, each able to
 * use the column's index, or the one select of a saved copy. */
static void member(Qc * q, const Src * f, const Cond * c) {
  const GDEFSSQL_CopyUse * u = gdefssql_c_saved_copy(q, f);
  size_t k;
  gdefssql_sb_col(q->sb, f->owner->e, "rid");
  gdefssql_sb_kw(q->sb, " IN (");
  if (u != NULL && against_constants(f, c)) {
    char a[GDEFSSQL_NAME_CAP];
    next_alias(q, a);
    gdefssql_sb_kw(q->sb, "SELECT ");
    gdefssql_sb_col(q->sb, a, "ent");
    copy_rows(q, f, u, a);
    gdefssql_sb_kw(q->sb, " AND ");
    condition(q, f, c, a);
    gdefssql_sb_kw(q->sb, ")");
    return;
  }
  for (k = 0; k < arms(f); k++) {
    gdefssql_sb_kw(q->sb, k == 0 ? "" : " UNION ALL ");
    branch(q, f, c, k);
  }
  gdefssql_sb_kw(q->sb, ")");
}

static void field_in(Qc * q, int op, const Src * l, const Src * r) {
  Cond c;
  c.op = op;
  c.l = l;
  c.r = r;
  gdefssql_sb_kw(q->sb, "(");
  member(q, l->kind == SRC_FIELD ? l : r, &c);
  gdefssql_sb_kw(q->sb, ")");
}

/* Two fields: some item of each, a pair in the relation. */
static void field_field(Qc * q, int op, const Src * l, const Src * r) {
  Item a;
  Item b;
  char t[GDEFSSQL_NAME_CAP];
  next_alias(q, a.a);
  next_alias(q, b.a);
  gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL FROM ");
  gdefssql_name_table(t, l->owner->tno, GDEFSSQL_ROLE_CURRENT, l->grp);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, a.a);
  item_joins(q, l, &a);
  gdefssql_sb_kw(q->sb, " JOIN ");
  gdefssql_name_table(t, r->owner->tno, GDEFSSQL_ROLE_CURRENT, r->grp);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, b.a);
  gdefssql_sb_kw(q->sb, " ON ");
  col_is(q, b.a, "ent");
  gdefssql_sb_col(q->sb, r->owner->e, "rid");
  item_joins(q, r, &b);
  gdefssql_sb_kw(q->sb, " WHERE ");
  col_is(q, a.a, "ent");
  gdefssql_sb_col(q->sb, l->owner->e, "rid");
  gdefssql_sb_kw(q->sb, " AND ");
  in_rows(q, l, &a);
  gdefssql_sb_kw(q->sb, " AND ");
  in_rows(q, r, &b);
  gdefssql_sb_kw(q->sb, " AND ");
  if (text_op(op)) {
    position_open(q);
    value_of(q, l, &a);
    gdefssql_sb_kw(q->sb, ", ");
    value_of(q, r, &b);
    position_close(q, op);
  } else {
    value_of(q, l, &a);
    gdefssql_sb_kw(q->sb, sql_op(op));
    value_of(q, r, &b);
  }
  exists_close(q);
}

/* Scalars and constants: a guarded expression. */
static void scalar_cmp(Qc * q, int op, const Src * l, const Src * r) {
  gdefssql_sb_kw(q->sb, "(");
  if (l->kind == SRC_SCALAR && l->nullable) {
    scalar(q, l);
    gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
  }
  if (r->kind == SRC_SCALAR && r->nullable) {
    scalar(q, r);
    gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
  }
  if (l->kind == SRC_VALUES || r->kind == SRC_VALUES) {
    against_values(q, op, l, r, NULL);
  } else {
    scalar(q, l);
    gdefssql_sb_kw(q->sb, sql_op(op));
    scalar(q, r);
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* member() asked of this record alone: an EXISTS a place the value shown can
 * be, each sought by the record's row id and each closed with the dialect's
 * fence. It reads the same rows as `owner.rid IN (...)` and costs one probe a
 * record. The IN form under an OR or a NOT is a set an engine builds in its
 * working memory, and reads again for every record once it does not fit. */
static void member_of(Qc * q, const Src * f, const Cond * c) {
  const GDEFSSQL_CopyUse * u = gdefssql_c_saved_copy(q, f);
  size_t k;
  gdefssql_sb_kw(q->sb, "(");
  if (u != NULL && against_constants(f, c)) {
    char a[GDEFSSQL_NAME_CAP];
    next_alias(q, a);
    gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL");
    copy_rows(q, f, u, a);
    gdefssql_sb_kw(q->sb, " AND ");
    col_is(q, a, "ent");
    gdefssql_sb_col(q->sb, f->owner->e, "rid");
    if (f->grp == 0 && !f->multiple) {
      /* One row a record: seek it by its whole key. */
      gdefssql_sb_kw(q->sb, " AND ");
      col_is(q, a, "item");
      gdefssql_sb_int(q->sb, 1);
    }
    gdefssql_sb_kw(q->sb, " AND ");
    condition(q, f, c, a);
    exists_close(q);
    gdefssql_sb_kw(q->sb, ")");
    return;
  }
  for (k = 0; k < arms(f); k++) {
    Item it;
    char t[GDEFSSQL_NAME_CAP];
    next_alias(q, it.a);
    gdefssql_sb_kw(q->sb, k == 0 ? "EXISTS (SELECT NULL FROM "
                                  : " OR EXISTS (SELECT NULL FROM ");
    gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_CURRENT, f->grp);
    gdefssql_sb_table(q->sb, t);
    gdefssql_sb_kw(q->sb, " ");
    gdefssql_sb_ident(q->sb, it.a);
    if (f->localized) {
      climb(q, f, &it);
    }
    gdefssql_sb_kw(q->sb, " WHERE ");
    col_is(q, it.a, "ent");
    gdefssql_sb_col(q->sb, f->owner->e, "rid");
    gdefssql_sb_kw(q->sb, " AND ");
    arm(q, f, &it, f->owner->e, k);
    gdefssql_sb_kw(q->sb, " AND ");
    condition(q, f, c, it.a);
    exists_close(q);
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* `(NOT (EXISTS ...))` of the items with a value: the field has no value in
 * its scope's language. Two-valued. */
static void field_none(Qc * q, const Src * f) {
  Cond c;
  c.op = 0;
  c.l = NULL;
  c.r = NULL;
  gdefssql_sb_kw(q->sb, "(NOT ");
  member_of(q, f, &c);
  gdefssql_sb_kw(q->sb, ")");
}

/* The field has the empty text as a value of its own. */
static void field_has_empty(Qc * q, const Src * f) {
  Src e;
  GDEFSTOR_Value v;
  memset(&e, 0, sizeof e);
  memset(&v, 0, sizeof v);
  v.type = f->type;
  v.bytes = (const uint8_t *)"";
  e.kind = SRC_VALUES;
  e.type = f->type;
  e.values = &v;
  e.nvalues = 1;
  {
    Cond c;
    c.op = GDEFSTOR_QUERY_EQ;
    c.l = f;
    c.r = &e;
    member_of(q, f, &c);
  }
}

static int is_empty_text(const GDEFSTOR_Value * v) {
  return (v->type == GDEFSTOR_FIELD_TEXT ||
             v->type == GDEFSTOR_FIELD_REFERENCE) &&
         v->len == 0;
}

static void compare_plain(Qc * q, int op, const Src * l, const Src * r);

/* ---- comparisons over the flat row ---------------------------------------- */

/* Whether @p s is a flat field of the entity of @p scope: one column of its
 * one root row. */
static int is_flat(const Src * s, const Scope * scope) {
  return scope != NULL && s->kind == SRC_FIELD && s->owner == scope &&
         !s->multiple && s->grp == 0 && !s->localized &&
         (!s->trans || s->nlang == 0);
}

/* Whether a comparison of @p l and @p r is written on the flat row: one side
 * is flat, and the other is not a field of the same entity kept elsewhere. */
static int flat_pair(const Src * l, const Src * r, const Scope * scope) {
  int fl = is_flat(l, scope);
  int fr = is_flat(r, scope);
  const Src * other = fl ? r : l;
  return (fl || fr) && ((fl && fr) || other->kind != SRC_FIELD ||
                           other->owner != scope);
}

/* `s.col IS NOT NULL AND `, or a nullable scalar's: what makes the
 * comparison that follows two-valued. */
static void valid(Qc * q, const Src * s) {
  if (s->kind == SRC_FIELD && !s->coalesced) {
    field_col(q, q->row, s);
    gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
  } else if (s->kind == SRC_SCALAR && s->nullable) {
    scalar(q, s);
    gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
  }
}

/* A flat column against a field of the outer entity: some pair of the
 * column's value and a value the outer field shows, or, where the outer
 * field is flagged and shows none, the empty text. */
static void flat_items(Qc * q, int op, const Src * f, const Src * o,
    int f_left) {
  Item it;
  char t[GDEFSSQL_NAME_CAP];
  gdefssql_sb_kw(q->sb, "(");
  valid(q, f);
  gdefssql_sb_kw(q->sb, "(EXISTS (SELECT NULL FROM ");
  next_alias(q, it.a);
  gdefssql_name_table(t, o->owner->tno, GDEFSSQL_ROLE_CURRENT, o->grp);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, it.a);
  item_joins(q, o, &it);
  gdefssql_sb_kw(q->sb, " WHERE ");
  col_is(q, it.a, "ent");
  gdefssql_sb_col(q->sb, o->owner->e, "rid");
  gdefssql_sb_kw(q->sb, " AND ");
  in_rows(q, o, &it);
  gdefssql_sb_kw(q->sb, " AND ");
  if (text_op(op)) {
    position_open(q);
  }
  if (f_left) {
    side(q, f, q->row, 0);
  } else {
    value_of(q, o, &it);
  }
  gdefssql_sb_kw(q->sb, text_op(op) ? ", " : sql_op(op));
  if (f_left) {
    value_of(q, o, &it);
  } else {
    side(q, f, q->row, 0);
  }
  if (text_op(op)) {
    position_close(q, op);
  }
  exists_close(q);
  if (o->empty) {
    Src e;
    GDEFSTOR_Value v;
    memset(&e, 0, sizeof e);
    memset(&v, 0, sizeof v);
    v.type = o->type;
    v.bytes = (const uint8_t *)"";
    e.kind = SRC_VALUES;
    e.type = o->type;
    e.values = &v;
    e.nvalues = 1;
    e.folded = o->folded;
    gdefssql_sb_kw(q->sb, " OR (");
    field_none(q, o);
    gdefssql_sb_kw(q->sb, " AND ");
    relate(q, op, f_left ? f : &e, f_left ? &e : f, q->row, 0);
    gdefssql_sb_kw(q->sb, ")");
  }
  gdefssql_sb_kw(q->sb, "))");
}

/* A comparison written on the flat row, if it is one: some pair of the two
 * sides' sets, a flat side's set being its value, or the empty text when it
 * has none and is flagged, or nothing. Returns 0 if neither side is read
 * from the row. */
static int flat_compare(Qc * q, int op, const Src * l, const Src * r) {
  Src a;
  Src b;
  if (!flat_pair(l, r, q->row_of)) {
    return 0;
  }
  if ((l->kind == SRC_VALUES && l->nvalues == 0) ||
      (r->kind == SRC_VALUES && r->nvalues == 0)) {
    truth(q, 0);
    return 1;
  }
  a = *l;
  b = *r;
  a.coalesced = is_flat(l, q->row_of) && l->empty;
  b.coalesced = is_flat(r, q->row_of) && r->empty;
  if (a.kind == SRC_FIELD && !is_flat(&a, q->row_of)) {
    flat_items(q, op, &b, &a, 0);
    return 1;
  }
  if (b.kind == SRC_FIELD && !is_flat(&b, q->row_of)) {
    flat_items(q, op, &a, &b, 1);
    return 1;
  }
  gdefssql_sb_kw(q->sb, "(");
  valid(q, &a);
  valid(q, &b);
  if (a.kind == SRC_VALUES || b.kind == SRC_VALUES) {
    against_values(q, op, &a, &b, q->row);
  } else {
    relate(q, op, &a, &b, q->row, 0);
  }
  gdefssql_sb_kw(q->sb, ")");
  return 1;
}

/*
 * Equality where a side is a field flagged EMPTY_IF_NONE: that field's set is
 * its values, or the single empty text when it has none. So some pair is
 * equal when the plain sets have one, or when a flagged side has no value
 * and the other side holds the empty text (has it as a value, or is a
 * flagged field with none itself).
 */
static void compare_empty(Qc * q, const Src * l, const Src * r) {
  const Src * sides[2];
  const Src * others[2];
  int k;
  sides[0] = l;
  others[0] = r;
  sides[1] = r;
  others[1] = l;
  gdefssql_sb_kw(q->sb, "(");
  compare_plain(q, GDEFSTOR_QUERY_EQ, l, r);
  for (k = 0; k < 2; k++) {
    const Src * f = sides[k];
    const Src * o = others[k];
    if (f->kind != SRC_FIELD || !f->empty) {
      continue;
    }
    if (o->kind == SRC_VALUES) {
      size_t i;
      int has = 0;
      for (i = 0; i < o->nvalues; i++) {
        has |= is_empty_text(&o->values[i]);
      }
      if (!has) {
        continue;
      }
      gdefssql_sb_kw(q->sb, " OR ");
      field_none(q, f);
    } else if (o->kind == SRC_SCALAR) {
      gdefssql_sb_kw(q->sb, " OR (");
      scalar(q, o);
      gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
      scalar(q, o);
      gdefssql_sb_kw(q->sb, " = ");
      empty_param(q);
      gdefssql_sb_kw(q->sb, " AND ");
      field_none(q, f);
      gdefssql_sb_kw(q->sb, ")");
    } else {
      /* Another field: it holds the empty text, or (flagged too) has no
       * value, which the first side reads as the empty text as well; that
       * case is written once, from the first side. */
      gdefssql_sb_kw(q->sb, " OR (");
      field_none(q, f);
      gdefssql_sb_kw(q->sb, " AND (");
      field_has_empty(q, o);
      if (o->empty && k == 0) {
        gdefssql_sb_kw(q->sb, " OR ");
        field_none(q, o);
      }
      gdefssql_sb_kw(q->sb, "))");
    }
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* An operand of instances as the one value at one of them. */
static void at_instance(const Src * p, Src * out) {
  *out = *p;
  out->kind = SRC_SCALAR;
  out->nullable = !p->empty;
}

static void compare_text(Qc * q, int op, const Src * l, const Src * r);
static void compare(Qc * q, int op, const Src * l, const Src * r);

/* A comparison with a side that reads instances: some instance's value
 * stands in the relation. Returns 0 if neither side does. */
static int through_path(Qc * q, int op, const Src * l, const Src * r) {
  const Src * p =
      l->kind == SRC_PATH ? l : (r->kind == SRC_PATH ? r : NULL);
  Src at;
  if (p == NULL) {
    return 0;
  }
  at_instance(p, &at);
  gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL FROM ");
  q->path->from(q, &at);
  gdefssql_sb_kw(q->sb, " WHERE ");
  if (text_op(op)) {
    compare_text(q, op, p == l ? &at : l, p == l ? r : &at);
  } else {
    compare(q, op, p == l ? &at : l, p == l ? r : &at);
  }
  exists_close(q);
  return 1;
}

static void compare(Qc * q, int op, const Src * l, const Src * r) {
  if (through_path(q, op, l, r)) {
    return;
  }
  if (flat_compare(q, op, l, r)) {
    return;
  }
  if (op == GDEFSTOR_QUERY_EQ &&
      ((l->kind == SRC_FIELD && l->empty) || (r->kind == SRC_FIELD && r->empty))) {
    compare_empty(q, l, r);
    return;
  }
  compare_plain(q, op, l, r);
}

/* Whether two constants stand in a text predicate, both folded here. */
static int constants_hold(Qc * q, int op, const GDEFSTOR_Value * l,
    const GDEFSTOR_Value * r) {
  uint8_t * hay = NULL;
  uint8_t * needle = NULL;
  size_t hay_len = 0;
  size_t needle_len = 0;
  int found = 0;
  GDEFSTOR_Result rc =
      gdefstor_text_fold(q->sb->alloc, l->bytes, l->len, &hay, &hay_len);
  if (rc == GDEFSTOR_OK) {
    rc = gdefstor_text_fold(q->sb->alloc, r->bytes, r->len, &needle,
        &needle_len);
  }
  if (rc != GDEFSTOR_OK) {
    refuse(q, rc);
  } else {
    found = gdefstor_text_holds(op, hay, hay_len, needle, needle_len);
  }
  gcu_allocator_free(q->sb->alloc, hay);
  gcu_allocator_free(q->sb->alloc, needle);
  return found;
}

/* `x = ''`, of a scalar. */
static void scalar_is_empty(Qc * q, const Src * x) {
  gdefssql_sb_kw(q->sb, "(");
  if (x->nullable) {
    scalar(q, x);
    gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
  }
  scalar(q, x);
  gdefssql_sb_kw(q->sb, " = ");
  empty_param(q);
  gdefssql_sb_kw(q->sb, ")");
}

/*
 * A text predicate where a side is a field flagged EMPTY_IF_NONE: to the pairs
 * of real values it adds those of the empty text such a field reads as. A
 * haystack with no value holds a needle that is empty; a needle with no value
 * is held by every haystack there is.
 */
static void compare_text(Qc * q, int op, const Src * l, const Src * r) {
  int l_reads_empty = l->kind == SRC_FIELD && l->empty;
  int r_reads_empty = r->kind == SRC_FIELD && r->empty;
  if (through_path(q, op, l, r)) {
    return;
  }
  if (flat_compare(q, op, l, r)) {
    return;
  }
  if (!l_reads_empty && !r_reads_empty) {
    compare_plain(q, op, l, r);
    return;
  }
  gdefssql_sb_kw(q->sb, "(");
  compare_plain(q, op, l, r);
  if (l_reads_empty) {
    if (r->kind == SRC_VALUES) {
      size_t i;
      int has = 0;
      for (i = 0; i < r->nvalues; i++) {
        has |= is_empty_text(&r->values[i]);
      }
      if (has) {
        gdefssql_sb_kw(q->sb, " OR ");
        field_none(q, l);
      }
    } else {
      /* A needle field with no value is the second case's. */
      gdefssql_sb_kw(q->sb, " OR (");
      field_none(q, l);
      gdefssql_sb_kw(q->sb, " AND ");
      if (r->kind == SRC_SCALAR) {
        scalar_is_empty(q, r);
      } else {
        field_has_empty(q, r);
      }
      gdefssql_sb_kw(q->sb, ")");
    }
  }
  if (r_reads_empty) {
    if (l->kind == SRC_VALUES ? l->nvalues > 0 : l->empty) {
      gdefssql_sb_kw(q->sb, " OR ");
      field_none(q, r);
    } else if (l->kind == SRC_FIELD) {
      gdefssql_sb_kw(q->sb, " OR (");
      field_none(q, r);
      gdefssql_sb_kw(q->sb, " AND NOT ");
      field_none(q, l);
      gdefssql_sb_kw(q->sb, ")");
    } else if (l->kind == SRC_SCALAR) {
      gdefssql_sb_kw(q->sb, " OR (");
      if (l->nullable) {
        scalar(q, l);
        gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
      }
      field_none(q, r);
      gdefssql_sb_kw(q->sb, ")");
    }
  }
  gdefssql_sb_kw(q->sb, ")");
}

static void compare_plain(Qc * q, int op, const Src * l, const Src * r) {
  if (l->kind == SRC_VALUES && r->kind == SRC_VALUES) {
    /* Two constant lists: decided here, with the port's order. */
    size_t a;
    size_t b;
    int found = 0;
    for (a = 0; a < l->nvalues && !found; a++) {
      for (b = 0; b < r->nvalues && !found; b++) {
        found = text_op(op)
                    ? constants_hold(q, op, &l->values[a], &r->values[b])
                    : holds(op, gdefssql_value_compare(&l->values[a],
                                    &r->values[b]));
      }
    }
    truth(q, found);
    return;
  }
  if ((l->kind == SRC_VALUES && l->nvalues == 0) ||
      (r->kind == SRC_VALUES && r->nvalues == 0)) {
    /* An empty set has no pair. */
    truth(q, 0);
    return;
  }
  if (l->kind == SRC_FIELD && r->kind == SRC_FIELD) {
    field_field(q, op, l, r);
  } else if (l->kind == SRC_FIELD || r->kind == SRC_FIELD) {
    field_in(q, op, l, r);
  } else {
    scalar_cmp(q, op, l, r);
  }
}

/* ---- blind-index equality ------------------------------------------------- */

/* SELECT b.ent FROM tN_b b JOIN tN_cG c ON c.ent = b.ent AND c.item = b.item
 * AND c.vfrom = b.vfrom AND c.lang = b.lang [its entity, its climb] WHERE
 * <c shown from place @p k> AND b.fld = ? AND b.mac = ?. */
static void blind_branch(Qc * q, const Src * f, uint32_t fld,
    const GDEFSSQL_Datum * mac, size_t k, const char * only) {
  Item it;
  char a[GDEFSSQL_NAME_CAP];
  char x[GDEFSSQL_NAME_CAP];
  char t[GDEFSSQL_NAME_CAP];
  next_alias(q, a);
  next_alias(q, it.a);
  gdefssql_sb_kw(q->sb, "SELECT ");
  gdefssql_sb_col(q->sb, a, "ent");
  gdefssql_sb_kw(q->sb, " FROM ");
  gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_BLIND, 0);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, a);
  gdefssql_sb_kw(q->sb, " JOIN ");
  gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_CURRENT, f->grp);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, it.a);
  gdefssql_sb_kw(q->sb, " ON ");
  same_col(q, it.a, a, "ent");
  gdefssql_sb_kw(q->sb, " AND ");
  same_col(q, it.a, a, "item");
  gdefssql_sb_kw(q->sb, " AND ");
  same_col(q, it.a, a, "vfrom");
  gdefssql_sb_kw(q->sb, " AND ");
  same_col(q, it.a, a, "lang");
  x[0] = '\0';
  if (needs_entity(f)) {
    next_alias(q, x);
    join_entity(q, f, x, a);
  }
  if (f->localized) {
    climb(q, f, &it);
  }
  gdefssql_sb_kw(q->sb, " WHERE ");
  arm(q, f, &it, x, k);
  if (only != NULL) {
    gdefssql_sb_kw(q->sb, " AND ");
    same_col(q, it.a, only, "item");
  }
  gdefssql_sb_kw(q->sb, " AND ");
  col_is(q, a, "fld");
  gdefssql_sb_int(q->sb, fld);
  gdefssql_sb_kw(q->sb, " AND ");
  col_is(q, a, "mac");
  gdefssql_sb_param(q->sb, mac);
}

/* owner.rid IN (SELECT ...): a blind row of this field with this MAC whose
 * version holds a value shown (a select for each place it can be, as a
 * value's). The join on vfrom is what keeps an older version's MAC from
 * matching; the (fld, mac) index drives it. Two-valued: keys IN keys. */
static void blind_in(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here,
    const char * only) {
  const GDEFSTOR_QueryOperand * l = &n->left;
  const GDEFSTOR_QueryOperand * r = &n->right;
  GDEFSTOR_FieldInfo f;
  size_t at = 0;
  size_t k;
  GDEFSSQL_Datum mac;
  Src src;
  if (n->child_count != 0 || l->kind != GDEFSTOR_QUERY_FIELD ||
      (l->flags & ~GDEFSTOR_QUERY_SOURCE) != 0 ||
      r->kind != GDEFSTOR_QUERY_CONST || r->flags != 0 ||
      r->text_count != 1 || r->texts == NULL || r->texts[0].bytes == NULL ||
      r->texts[0].len != GDEFSTOR_BLIND_MAC_BYTES || l->field == NULL ||
      gdefstor_type_find(here->type, l->field, l->field_len, &at) !=
          GDEFSTOR_OK ||
      !field_info(here->type, at, &f) || f.type == GDEFSTOR_FIELD_GROUP ||
      f.retired || (f.flags & GDEFSTOR_FIELD_PERSONAL) == 0) {
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
  memset(&src, 0, sizeof src);
  field_source(q, here, at, &f,
      (l->flags & GDEFSTOR_QUERY_SOURCE) != 0
          ? 0
          : q->plan->query->language_count,
      &src);
  memset(&mac, 0, sizeof mac);
  mac.kind = GDEFSSQL_DATUM_BYTES;
  mac.bytes = r->texts[0].bytes;
  mac.len = GDEFSTOR_BLIND_MAC_BYTES;
  gdefssql_sb_kw(q->sb, "(");
  gdefssql_sb_col(q->sb, here->e, "rid");
  gdefssql_sb_kw(q->sb, " IN (");
  for (k = 0; k < arms(&src) && !failed(q); k++) {
    gdefssql_sb_kw(q->sb, k == 0 ? "" : " UNION ALL ");
    blind_branch(q, &src, f.id, &mac, k, only);
  }
  gdefssql_sb_kw(q->sb, "))");
}

/* ---- the predicate -------------------------------------------------------- */

static void node(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here,
    const Scope * outer, size_t depth);

/* An equality at the top of an EXISTS's predicate that may be sought. */
typedef struct Leaf {
  const GDEFSTOR_QueryNode * n;
  uint32_t col; /* the flat column's number */
  /* A tie only: whether its column and the outer field are flagged
   * EMPTY_IF_NONE, and what the outer operand is. */
  int inner_empty;
  int outer_empty;
  int outer_field; /* its items, or its path's instances, drive */
  int path;
} Leaf;

enum { SEEK_LEAVES = 8 };

/* What the predicate of an EXISTS offers to seek by, over the conjuncts at
 * its top. */
typedef struct Seek {
  /* Equalities of a flat column with an operand of the outer entity, and
   * with non-empty constants, each in the order written. */
  Leaf ties[SEEK_LEAVES];
  size_t nties;
  Leaf cons[SEEK_LEAVES];
  size_t ncons;
  int flat;  /* some comparison reads the flat row */
  int nulls; /* a conjunct other than the ties is false on a NULL row */
  /* What seek_choose() takes of them. The ties the arms are written from: the
   * second only where an index is over both. */
  const Leaf * tie[2];
  const Leaf * with; /* a constant an index pairs with the tie, or with con */
  const Leaf * con;  /* the constant driven from where no tie is */
} Seek;

static int comparison(int op) {
  return op == GDEFSTOR_QUERY_EQ || op == GDEFSTOR_QUERY_NE ||
         op == GDEFSTOR_QUERY_IN || op == GDEFSTOR_QUERY_LT ||
         op == GDEFSTOR_QUERY_LE || op == GDEFSTOR_QUERY_GT ||
         op == GDEFSTOR_QUERY_GE || text_op(op);
}

/* The two operands of comparison @p n, if both resolve and are of one
 * class. A node that does not is refused where it is written. */
static int operands(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here,
    const Scope * outer, Src * l, Src * r) {
  if (n->child_count != 0 || !comparison(n->op)) {
    return 0;
  }
  resolve(q, &n->left, here, outer, l);
  if (!failed(q)) {
    resolve(q, &n->right, here, outer, r);
  }
  return !failed(q) && same_class(l, r);
}

static void survey(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * inner,
    const Scope * outer, int top, size_t depth, Seek * out) {
  size_t i;
  Src l;
  Src r;
  const Src * f;
  const Src * o;
  if (n == NULL || depth > GDEFSTOR_QUERY_MAX_DEPTH || failed(q)) {
    return;
  }
  if (n->op == GDEFSTOR_QUERY_AND || n->op == GDEFSTOR_QUERY_OR ||
      n->op == GDEFSTOR_QUERY_NOT) {
    top = top && n->op == GDEFSTOR_QUERY_AND;
    for (i = 0; n->children != NULL && i < n->child_count; i++) {
      survey(q, n->children[i], inner, outer, top, depth + 1, out);
    }
    return;
  }
  if (!operands(q, n, inner, outer, &l, &r) || !flat_pair(&l, &r, inner)) {
    return;
  }
  out->flat = 1;
  if (!top || n->op == GDEFSTOR_QUERY_NE) {
    return;
  }
  f = is_flat(&l, inner) ? &l : &r;
  o = f == &l ? &r : &l;
  if ((n->op == GDEFSTOR_QUERY_EQ || n->op == GDEFSTOR_QUERY_IN) &&
      !is_flat(o, inner)) {
    const GDEFSTOR_QueryOperand * other = f == &l ? &n->right : &n->left;
    if ((other->flags & GDEFSTOR_QUERY_OUTER) != 0 &&
        (other->kind == GDEFSTOR_QUERY_FIELD ||
            other->kind == GDEFSTOR_QUERY_ENTITY ||
            (other->kind == GDEFSTOR_QUERY_META &&
                (other->meta == GDEFSTOR_META_CREATOR ||
                    other->meta == GDEFSTOR_META_REVISION_WHO)))) {
      if (out->nties < SEEK_LEAVES) {
        Leaf * t = &out->ties[out->nties++];
        t->n = n;
        t->col = f->col;
        t->inner_empty = f->empty;
        t->outer_empty =
            (o->kind == SRC_FIELD || o->kind == SRC_PATH) && o->empty;
        t->outer_field = o->kind == SRC_FIELD || o->kind == SRC_PATH;
        t->path = o->kind == SRC_PATH;
        if (out->nties == 1) {
          return;
        }
      }
    } else if (o->kind == SRC_VALUES && o->nvalues > 0) {
      for (i = 0; i < o->nvalues && !is_empty_text(&o->values[i]); i++) {
      }
      if (i == o->nvalues) {
        if (out->ncons < SEEK_LEAVES) {
          Leaf * c = &out->cons[out->ncons++];
          c->n = n;
          c->col = f->col;
        }
        out->nulls = 1;
        return;
      }
    }
  }
  /* An unflagged column that is NULL makes its comparison false. */
  if (!f->empty || (is_flat(o, inner) && !o->empty)) {
    out->nulls = 1;
  }
}

/* Whether @p type declares an index over the columns @p a and @p b of its root
 * group, in either order. */
static int indexed_together(const GDEFSTOR_Type * type, uint32_t a,
    uint32_t b) {
  size_t i;
  for (i = 0; i < gdefstor_type_index_count(type); i++) {
    size_t at[2] = {0, 0};
    GDEFSTOR_FieldInfo x;
    GDEFSTOR_FieldInfo y;
    if (gdefstor_type_index(type, i, &at[0], &at[1]) == GDEFSTOR_OK &&
        field_info(type, at[0], &x) && field_info(type, at[1], &y) &&
        ((x.column == a && y.column == b) ||
            (x.column == b && y.column == a))) {
      return 1;
    }
  }
  return 0;
}

/*
 * What to seek by. Where the type declares an index over two columns that
 * conjuncts equate, both are left for the engine to seek: a tie with a
 * constant first (no more arms), then two ties, then two constants with no
 * tie. Otherwise the first tie written; and where a constant alone is sought,
 * the second written where there are two, core writing the relation's name
 * first, which every row of the relation has.
 */
static void seek_choose(const GDEFSTOR_Type * type, Seek * s) {
  size_t i;
  size_t k;
  s->tie[0] = s->nties > 0 ? &s->ties[0] : NULL;
  s->con = s->ncons > 1 ? &s->cons[1] : (s->ncons > 0 ? &s->cons[0] : NULL);
  for (i = 0; i < s->nties; i++) {
    for (k = 0; k < s->ncons; k++) {
      if (indexed_together(type, s->ties[i].col, s->cons[k].col)) {
        s->tie[0] = &s->ties[i];
        s->with = &s->cons[k];
        return;
      }
    }
  }
  for (i = 0; i < s->nties; i++) {
    for (k = i + 1; k < s->nties; k++) {
      const Leaf * a = &s->ties[i];
      const Leaf * b = &s->ties[k];
      if (!a->path && !b->path && indexed_together(type, a->col, b->col)) {
        /* A field's items lead the join. */
        int swap = b->outer_field && !a->outer_field;
        s->tie[0] = swap ? b : a;
        s->tie[1] = swap ? a : b;
        return;
      }
    }
  }
  for (i = 0; s->nties == 0 && i < s->ncons; i++) {
    for (k = i + 1; k < s->ncons; k++) {
      if (indexed_together(type, s->cons[i].col, s->cons[k].col)) {
        s->con = &s->cons[i];
        s->with = &s->cons[k];
        return;
      }
    }
  }
}

/* The join of @p table as @p alias, the FROM list before it driving: the
 * condition follows, then driven_close(). */
static void driven_open(Qc * q, const char * table, const char * alias) {
  if (q->d->lateral_joins) {
    gdefssql_sb_kw(q->sb, " CROSS JOIN LATERAL (SELECT * FROM ");
  } else {
    gdefssql_sb_kw(q->sb, " CROSS JOIN ");
  }
  gdefssql_sb_table(q->sb, table);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, alias);
  gdefssql_sb_kw(q->sb, q->d->lateral_joins ? " WHERE " : " ON ");
}

static void driven_close(Qc * q, const char * alias) {
  if (q->d->lateral_joins) {
    exists_close(q);
    gdefssql_sb_kw(q->sb, " ");
    gdefssql_sb_ident(q->sb, alias);
  }
}

/* The inner entity's tables, driven by its flat row. */
static void driven_entity(Qc * q, const Scope * inner) {
  char t[GDEFSSQL_NAME_CAP];
  gdefssql_name_table(t, inner->tno, GDEFSSQL_ROLE_ENTITY, 0);
  driven_open(q, t, inner->e);
  col_is(q, inner->e, "rid");
  gdefssql_sb_col(q->sb, q->row, "ent");
  driven_close(q, inner->e);
  gdefssql_name_table(t, inner->tno, GDEFSSQL_ROLE_NOW, 0);
  driven_open(q, t, inner->n);
  col_is(q, inner->n, "rid");
  gdefssql_sb_col(q->sb, inner->e, "rid");
  driven_close(q, inner->n);
}

/* One arm of an EXISTS as it is being written. */
typedef struct Arm {
  const Seek * seek;
  unsigned empty; /* bit k: tie k is in its empty-value case */
  unsigned nulls; /* bit k: in it, the column is NULL and not the empty text */
  const Leaf * driver; /* the constant left plain where no tie is, or NULL */
  int driven; /* something is sought: every other leaf is fenced */
  int paired; /* two leaves are left plain, an index being over both */
  int joined; /* outer items drive: the sought leaves are in the join */
} Arm;

/* The flat column of the comparison @p n and its other side. */
static void split(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * inner,
    const Scope * outer, Src * f, Src * o) {
  Src l;
  Src r;
  if (!operands(q, n, inner, outer, &l, &r)) {
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    memset(f, 0, sizeof *f);
    memset(o, 0, sizeof *o);
    return;
  }
  *f = is_flat(&l, inner) ? l : r;
  *o = is_flat(&l, inner) ? r : l;
}

/* The tie in the arm that drives from the outer value: `r.v = x` for a
 * scalar; a field's is in the join of r already. */
static void tie_plain(Qc * q, const Leaf * tie, const Scope * inner,
    const Scope * outer) {
  Src f;
  Src o;
  split(q, tie->n, inner, outer, &f, &o);
  if (failed(q) || o.kind == SRC_FIELD || o.kind == SRC_PATH) {
    truth(q, 1);
    return;
  }
  field_col(q, q->row, &f);
  gdefssql_sb_kw(q->sb, " = ");
  scalar(q, &o);
}

/* The tie in the other arm: the column is the empty text, or reads as it.
 * Where the column is one of two an index is over, the two ways are two arms,
 * each a plain equality the index serves: an OR on it would leave the index
 * reading every row of the other column's value. */
static void tie_empty(Qc * q, const Arm * a, unsigned k, const Scope * inner,
    const Scope * outer) {
  const Leaf * tie = a->seek->tie[k];
  Src f;
  Src o;
  split(q, tie->n, inner, outer, &f, &o);
  if (failed(q)) {
    return;
  }
  if (a->paired) {
    field_col(q, q->row, &f);
    if ((a->nulls & (1u << k)) != 0) {
      gdefssql_sb_kw(q->sb, " IS NULL");
    } else {
      gdefssql_sb_kw(q->sb, " = ");
      empty_param(q);
    }
    return;
  }
  gdefssql_sb_kw(q->sb, "(");
  field_col(q, q->row, &f);
  gdefssql_sb_kw(q->sb, " = ");
  empty_param(q);
  if (tie->inner_empty) {
    gdefssql_sb_kw(q->sb, " OR ");
    field_col(q, q->row, &f);
    gdefssql_sb_kw(q->sb, " IS NULL");
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* A constant sought: `r.v = ?` or `r.v IN (?, ...)`, which may be UNKNOWN and
 * here, a conjunct, is then as good as false. */
static void constant_plain(Qc * q, const Leaf * c, const Scope * inner,
    const Scope * outer) {
  Src f;
  Src o;
  split(q, c->n, inner, outer, &f, &o);
  if (!failed(q)) {
    against_values(q, GDEFSTOR_QUERY_EQ, &f, &o, q->row);
  }
}

/* The conjuncts of one arm, in a balanced tree: what is sought plain, and
 * every other leaf (where anything is sought) behind a CASE no planner looks
 * into. */
static void conjunct(Qc * q, const Arm * a, const GDEFSTOR_QueryNode * n,
    const Scope * inner, const Scope * outer, size_t depth);

static void conjuncts(Qc * q, const Arm * a, const GDEFSTOR_QueryNode * n,
    size_t from, size_t to, const Scope * inner, const Scope * outer,
    size_t depth) {
  size_t mid = from + (to - from + 1) / 2;
  if (to - from == 1) {
    conjunct(q, a, n->children[from], inner, outer, depth + 1);
    return;
  }
  gdefssql_sb_kw(q->sb, "(");
  conjuncts(q, a, n, from, mid, inner, outer, depth);
  gdefssql_sb_kw(q->sb, " AND ");
  conjuncts(q, a, n, mid, to, inner, outer, depth);
  gdefssql_sb_kw(q->sb, ")");
}

static void conjunct(Qc * q, const Arm * a, const GDEFSTOR_QueryNode * n,
    const Scope * inner, const Scope * outer, size_t depth) {
  unsigned k;
  int empty_tie = -1;
  if (failed(q)) {
    return;
  }
  if (n != NULL && depth <= GDEFSTOR_QUERY_MAX_DEPTH &&
      n->op == GDEFSTOR_QUERY_AND && n->child_count > 0 &&
      n->children != NULL) {
    conjuncts(q, a, n, 0, n->child_count, inner, outer, depth);
    return;
  }
  for (k = 0; k < 2; k++) {
    const Leaf * t = a->seek->tie[k];
    if (t == NULL || n != t->n) {
      continue;
    }
    if ((a->empty & (1u << k)) != 0) {
      if (!a->paired) {
        empty_tie = (int)k; /* fenced: the constant is what is sought */
      } else if (a->joined) {
        truth(q, 1);
        return;
      } else {
        tie_empty(q, a, k, inner, outer);
        return;
      }
    } else {
      if (a->joined && a->paired) {
        truth(q, 1);
      } else {
        tie_plain(q, t, inner, outer);
      }
      return;
    }
  }
  if (a->seek->with != NULL && n == a->seek->with->n) {
    if (a->joined) {
      truth(q, 1);
    } else {
      constant_plain(q, a->seek->with, inner, outer);
    }
    return;
  }
  if (a->driver != NULL && n == a->driver->n) {
    constant_plain(q, a->driver, inner, outer);
    return;
  }
  if (a->driven) {
    gdefssql_sb_kw(q->sb, "CASE WHEN ");
  }
  if (empty_tie >= 0) {
    tie_empty(q, a, (unsigned)empty_tie, inner, outer);
  } else {
    node(q, n, inner, outer, depth);
  }
  if (a->driven) {
    gdefssql_sb_kw(q->sb,
        " THEN (NULL IS NULL) ELSE (NULL IS NOT NULL) END");
  }
}

/* What the join of r seeks by, where outer items drive it: each tie, and the
 * constant paired with it, then the row's language. */
static void join_condition(Qc * q, const Arm * a, const Scope * inner,
    const Scope * outer, const Item * items, const Src * values) {
  unsigned k;
  Src f;
  Src o;
  for (k = 0; k < 2; k++) {
    const Leaf * t = a->seek->tie[k];
    if (t == NULL) {
      continue;
    }
    if ((a->empty & (1u << k)) != 0) {
      tie_empty(q, a, k, inner, outer);
    } else {
      split(q, t->n, inner, outer, &f, &o);
      if (failed(q)) {
        return;
      }
      field_col(q, q->row, &f);
      gdefssql_sb_kw(q->sb, " = ");
      if (t->path) {
        scalar(q, &values[k]);
      } else if (t->outer_field) {
        value_of(q, &values[k], &items[k]);
      } else {
        scalar(q, &o);
      }
    }
    gdefssql_sb_kw(q->sb, " AND ");
  }
  if (a->seek->with != NULL) {
    constant_plain(q, a->seek->with, inner, outer);
    gdefssql_sb_kw(q->sb, " AND ");
  }
  col_is(q, q->row, "lang");
  empty_param(q);
}

/* One EXISTS over the inner type, its flat fields read from one row: the arm
 * in which the ties of @p empty are in their empty-value case. */
static void seek_arm(Qc * q, const Seek * seek, unsigned empty,
    unsigned nulls, const GDEFSTOR_QueryNode * child, const Scope * base,
    const Scope * outer, size_t depth) {
  Scope inner = *base;
  char row[GDEFSSQL_NAME_CAP];
  char t[GDEFSSQL_NAME_CAP];
  Src f;
  Src values[2];
  Item it[2];
  Arm a;
  unsigned k;
  int plain = 0;
  memset(&a, 0, sizeof a);
  memset(values, 0, sizeof values);
  a.seek = seek;
  a.empty = empty;
  a.nulls = nulls;
  a.paired = seek->tie[1] != NULL || seek->with != NULL;
  for (k = 0; k < 2; k++) {
    const Leaf * tie = seek->tie[k];
    if (tie != NULL && (empty & (1u << k)) == 0) {
      plain = 1;
      a.joined |= tie->outer_field;
    }
  }
  if (!plain && seek->tie[1] == NULL && seek->with == NULL) {
    a.driver = seek->con;
  } else if (seek->tie[0] == NULL) {
    a.driver = seek->con; /* two constants, no tie */
  }
  a.driven = plain || a.paired || a.driver != NULL;
  next_alias(q, inner.e);
  next_alias(q, inner.n);
  next_alias(q, row);
  q->row = row;
  q->row_of = &inner;
  gdefssql_name_table(t, inner.tno, GDEFSSQL_ROLE_CURRENT, 0);
  gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL FROM ");
  if (a.joined && seek->tie[0]->path) {
    /* The instances drive the inner row by its column. */
    split(q, seek->tie[0]->n, &inner, outer, &f, &values[1]);
    if (!failed(q)) {
      at_instance(&values[1], &values[0]);
      values[0].empty = 0;
      values[0].nullable = 1;
      q->path->from(q, &values[0]);
      driven_open(q, t, row);
      join_condition(q, &a, &inner, outer, it, values);
      driven_close(q, row);
      driven_entity(q, &inner);
      gdefssql_sb_kw(q->sb, " WHERE ");
    }
  } else if (a.joined) {
    /* The outer fields' items drive the inner row by its columns. */
    int first = 1;
    for (k = 0; k < 2 && !failed(q); k++) {
      const Leaf * tie = seek->tie[k];
      char items_table[GDEFSSQL_NAME_CAP];
      if (tie == NULL || !tie->outer_field || (empty & (1u << k)) != 0) {
        continue;
      }
      split(q, tie->n, &inner, outer, &f, &values[k]);
      if (failed(q)) {
        break;
      }
      next_alias(q, it[k].a);
      gdefssql_name_table(items_table, values[k].owner->tno,
          GDEFSSQL_ROLE_CURRENT, values[k].grp);
      if (!first) {
        gdefssql_sb_kw(q->sb, " CROSS JOIN ");
      }
      first = 0;
      gdefssql_sb_table(q->sb, items_table);
      gdefssql_sb_kw(q->sb, " ");
      gdefssql_sb_ident(q->sb, it[k].a);
      item_joins(q, &values[k], &it[k]);
    }
    if (!failed(q)) {
      driven_open(q, t, row);
      join_condition(q, &a, &inner, outer, it, values);
      driven_close(q, row);
      driven_entity(q, &inner);
      gdefssql_sb_kw(q->sb, " WHERE ");
      for (k = 0; k < 2; k++) {
        const Leaf * tie = seek->tie[k];
        if (tie == NULL || !tie->outer_field || (empty & (1u << k)) != 0) {
          continue;
        }
        col_is(q, it[k].a, "ent");
        gdefssql_sb_col(q->sb, values[k].owner->e, "rid");
        gdefssql_sb_kw(q->sb, " AND ");
        in_rows(q, &values[k], &it[k]);
        gdefssql_sb_kw(q->sb, " AND ");
      }
    }
  } else if (a.driven && !(seek->tie[1] != NULL && seek->with == NULL &&
                             nulls == 3u)) {
    /* Not where every column sought is IS NULL: an entity with no root row
     * answers that, and only the left join below finds it. */
    gdefssql_sb_table(q->sb, t);
    gdefssql_sb_kw(q->sb, " ");
    gdefssql_sb_ident(q->sb, row);
    driven_entity(q, &inner);
    gdefssql_sb_kw(q->sb, " WHERE ");
    col_is(q, row, "lang");
    empty_param(q);
    gdefssql_sb_kw(q->sb, " AND ");
  } else {
    /* An entity with no row has every column NULL: joined inner only where
     * some conjunct is false on that. */
    int nulls = seek->nulls ||
                ((empty & 1u) != 0 && !seek->tie[0]->inner_empty);
    scope_tables(q, &inner);
    gdefssql_sb_kw(q->sb, nulls ? " JOIN " : " LEFT JOIN ");
    gdefssql_sb_table(q->sb, t);
    gdefssql_sb_kw(q->sb, " ");
    gdefssql_sb_ident(q->sb, row);
    gdefssql_sb_kw(q->sb, " ON ");
    col_is(q, row, "ent");
    gdefssql_sb_col(q->sb, inner.e, "rid");
    gdefssql_sb_kw(q->sb, " AND ");
    col_is(q, row, "lang");
    empty_param(q);
    gdefssql_sb_kw(q->sb, " WHERE ");
  }
  conjunct(q, &a, child, &inner, outer, depth + 1);
  exists_close(q);
  q->row = NULL;
  q->row_of = NULL;
}

/* What lets the second arm match: the outer side has the empty text, or it is
 * a flagged field with no value. Two-valued, so that a `not` over the whole
 * is its complement: a scalar with no value is not the empty text. */
static void empty_guard(Qc * q, const Leaf * tie, const Scope * base,
    const Scope * outer) {
  Scope probe = *base;
  Src f;
  Src o;
  split(q, tie->n, &probe, outer, &f, &o);
  if (failed(q)) {
    return;
  }
  if (o.kind == SRC_PATH) {
    /* The empty text is in T: some instance's value is it (or, flagged, has
     * none). */
    Src at;
    at_instance(&o, &at);
    gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL FROM ");
    q->path->from(q, &at);
    gdefssql_sb_kw(q->sb, " WHERE ");
    scalar(q, &at);
    gdefssql_sb_kw(q->sb, " = ");
    empty_param(q);
    exists_close(q);
    return;
  }
  if (o.kind == SRC_FIELD) {
    gdefssql_sb_kw(q->sb, "(");
    if (tie->outer_empty) {
      field_none(q, &o);
      gdefssql_sb_kw(q->sb, " OR ");
    }
    field_has_empty(q, &o);
    gdefssql_sb_kw(q->sb, ")");
    return;
  }
  if (o.nullable) {
    scalar(q, &o);
    gdefssql_sb_kw(q->sb, " IS NOT NULL AND ");
  }
  scalar(q, &o);
  gdefssql_sb_kw(q->sb, " = ");
  empty_param(q);
}

/*
 * EXISTS an entity of the inner type whose predicate holds. A predicate that
 * reads no flat column is written as it stands.
 *
 * Otherwise the inner entity's flat columns come from one row r. Where a
 * conjunct ties r.v to an outer operand x by equality, with S = {r.v} (or
 * {''} where r.v is NULL and flagged, I) and T the outer values V (or {''}
 * where V is empty and the outer field is flagged, O), the tie holds iff S
 * and T meet: r.v is a value of V, or '' is in T and r.v is '' (or NULL
 * under I). The first is the arm driven from x, sought on r.v; the second is
 * `((V empty and O) or '' in V) and EXISTS(r.v = '' (or NULL under I) ...)`,
 * needed only where I or O. The two arms are the EXISTS distributed over that
 * `or`, the other conjuncts being the same in both.
 *
 * Where the inner type has an index over two columns that conjuncts equate,
 * both are left plain. With a non-empty constant for one (S then meets it
 * only where r.v is that value, NULL included) nothing else changes. With two
 * ties each is such an `or`, the arms are its four choices, each guard as
 * above, and both columns are sought in every arm. In such an arm a column
 * that reads NULL as '' is asked for '' and for NULL apart, the EXISTS being
 * distributed over that `or` too.
 */
static void write_exists(Qc * q, const GDEFSTOR_QueryNode * n,
    const Scope * base, const Scope * here, size_t depth);

static void exists(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here,
    const Scope * outer, size_t depth) {
  Scope inner;
  const char * name = NULL;
  size_t name_len = 0;
  if (outer != NULL || q->in_exists || n->child_count != 1 ||
      n->children == NULL ||
      n->children[0] == NULL || n->exists_type == NULL) {
    /* An EXISTS inside an EXISTS is outside the form. */
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
  if (q->exists_at >= q->plan->exists_count ||
      q->exists_at + 1 >= q->ntnos ||
      gdefstor_type_name(q->plan->exists_types[q->exists_at], &name,
          &name_len) != GDEFSTOR_OK ||
      name_len != n->exists_type_len ||
      memcmp(name, n->exists_type, name_len) != 0) {
    /* The plan's types are one per EXISTS, depth first. */
    refuse(q, GDEFSTOR_ERR_INVALID);
    return;
  }
  memset(&inner, 0, sizeof inner);
  inner.type = q->plan->exists_types[q->exists_at];
  inner.tno = q->tnos[q->exists_at + 1];
  inner.use = q->uses != NULL ? &q->uses[q->exists_at + 1] : NULL;
  q->exists_at += 1;
  q->in_exists = 1;
  write_exists(q, n, &inner, here, depth);
  q->in_exists = 0;
}

static void write_exists(Qc * q, const GDEFSTOR_QueryNode * n,
    const Scope * base, const Scope * here, size_t depth) {
  Scope inner = *base;
  Scope probe;
  Seek seek;
  unsigned empty;
  unsigned nulls;
  unsigned can_null;
  memset(&seek, 0, sizeof seek);
  probe = inner;
  survey(q, n->children[0], &probe, here, 1, depth + 1, &seek);
  if (failed(q)) {
    return;
  }
  if (!seek.flat) {
    next_alias(q, inner.e);
    next_alias(q, inner.n);
    gdefssql_sb_kw(q->sb, "EXISTS (SELECT NULL FROM ");
    scope_tables(q, &inner);
    gdefssql_sb_kw(q->sb, " WHERE ");
    node(q, n->children[0], &inner, here, depth + 1);
    exists_close(q);
    return;
  }
  seek_choose(inner.type, &seek);
  if (seek.tie[0] == NULL) {
    seek_arm(q, &seek, 0, 0, n->children[0], &inner, here, depth);
    return;
  }
  /* One arm for each choice, per tie, of the value or the empty-value case. */
  gdefssql_sb_kw(q->sb, "(");
  seek_arm(q, &seek, 0, 0, n->children[0], &inner, here, depth);
  for (empty = 1; empty < 4; empty++) {
    unsigned k;
    int possible = 1;
    for (k = 0; k < 2; k++) {
      const Leaf * t = seek.tie[k];
      if ((empty & (1u << k)) != 0) {
        possible = possible && t != NULL && (t->inner_empty || t->outer_empty);
      }
    }
    if (!possible) {
      continue;
    }
    gdefssql_sb_kw(q->sb, " OR (");
    for (k = 0; k < 2; k++) {
      if ((empty & (1u << k)) != 0) {
        empty_guard(q, seek.tie[k], &inner, here);
        gdefssql_sb_kw(q->sb, " AND ");
      }
    }
    /* Where two columns are sought, a column that reads NULL as the empty
     * text is asked for each in an arm of its own (tie_empty()). */
    can_null = 0;
    for (k = 0; k < 2; k++) {
      if ((empty & (1u << k)) != 0 && seek.tie[k]->inner_empty &&
          (seek.tie[1] != NULL || seek.with != NULL)) {
        can_null |= 1u << k;
      }
    }
    if (can_null != 0) {
      gdefssql_sb_kw(q->sb, "(");
    }
    seek_arm(q, &seek, empty, 0, n->children[0], &inner, here, depth);
    for (nulls = 1; nulls <= can_null; nulls++) {
      if ((nulls & ~can_null) != 0) {
        continue;
      }
      gdefssql_sb_kw(q->sb, " OR ");
      seek_arm(q, &seek, empty, nulls, n->children[0], &inner, here, depth);
    }
    gdefssql_sb_kw(q->sb, can_null != 0 ? "))" : ")");
  }
  gdefssql_sb_kw(q->sb, ")");
}

/* The children @p from to @p to of an and, or an or, as a balanced tree: an
 * engine bounds an expression's depth, and a list is as long as its
 * predicate. */
static void junction(Qc * q, const GDEFSTOR_QueryNode * n, size_t from,
    size_t to, const Scope * here, const Scope * outer, size_t depth) {
  size_t mid = from + (to - from + 1) / 2;
  if (to - from == 1) {
    node(q, n->children[from], here, outer, depth + 1);
    return;
  }
  gdefssql_sb_kw(q->sb, "(");
  junction(q, n, from, mid, here, outer, depth);
  gdefssql_sb_kw(q->sb, n->op == GDEFSTOR_QUERY_AND ? " AND " : " OR ");
  junction(q, n, mid, to, here, outer, depth);
  gdefssql_sb_kw(q->sb, ")");
}

static void node(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here,
    const Scope * outer, size_t depth) {
  if (failed(q)) {
    return;
  }
  if (n == NULL || depth > GDEFSTOR_QUERY_MAX_DEPTH) {
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
  switch (n->op) {
  case GDEFSTOR_QUERY_TRUE:
  case GDEFSTOR_QUERY_FALSE:
    if (n->child_count != 0) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    truth(q, n->op == GDEFSTOR_QUERY_TRUE);
    return;
  case GDEFSTOR_QUERY_AND:
  case GDEFSTOR_QUERY_OR:
    if (n->child_count > 0 && n->children == NULL) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    if (n->child_count == 0) {
      /* An empty and is true, an empty or false. */
      truth(q, n->op == GDEFSTOR_QUERY_AND);
      return;
    }
    {
      size_t count = n->child_count;
      if (count == 1) {
        gdefssql_sb_kw(q->sb, "(");
      }
      junction(q, n, 0, count, here, outer, depth);
      if (count == 1) {
        gdefssql_sb_kw(q->sb, ")");
      }
    }
    return;
  case GDEFSTOR_QUERY_NOT:
    if (n->child_count != 1 || n->children == NULL) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    gdefssql_sb_kw(q->sb, "(NOT ");
    node(q, n->children[0], here, outer, depth + 1);
    gdefssql_sb_kw(q->sb, ")");
    return;
  case GDEFSTOR_QUERY_EXISTS:
    exists(q, n, here, outer, depth);
    return;
  case GDEFSTOR_QUERY_BLIND:
    if (q->path != NULL &&
        (here == NULL || (n->left.flags & GDEFSTOR_QUERY_OUTER) != 0)) {
      q->path->blind(q, n);
      return;
    }
    blind_in(q, n, here, NULL);
    return;
  case GDEFSTOR_QUERY_MISSING:
    if (q->path == NULL ||
        (here != NULL && (n->left.flags & GDEFSTOR_QUERY_OUTER) == 0)) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    q->path->missing(q, n);
    return;
  case GDEFSTOR_QUERY_EQ:
  case GDEFSTOR_QUERY_NE:
  case GDEFSTOR_QUERY_IN:
  case GDEFSTOR_QUERY_LT:
  case GDEFSTOR_QUERY_LE:
  case GDEFSTOR_QUERY_GT:
  case GDEFSTOR_QUERY_GE:
  case GDEFSTOR_QUERY_CONTAINS:
  case GDEFSTOR_QUERY_STARTS_WITH: {
    Src l;
    Src r;
    int op = n->op;
    if (n->child_count != 0 ||
        (op == GDEFSTOR_QUERY_IN && n->right.kind != GDEFSTOR_QUERY_VALUES)) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    resolve(q, &n->left, here, outer, &l);
    resolve(q, &n->right, here, outer, &r);
    if (failed(q)) {
      return;
    }
    if (!same_class(&l, &r) ||
        (op >= GDEFSTOR_QUERY_LT && op <= GDEFSTOR_QUERY_GE &&
            (!ordered(l.type) || !ordered(r.type)))) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    if (text_op(op)) {
      /* Text fields and text constants only: no reference read as one. */
      if (((n->left.flags | n->right.flags) & GDEFSTOR_QUERY_AS_TEXT) != 0 ||
          (l.type != 0 && l.type != GDEFSTOR_FIELD_TEXT) ||
          (r.type != 0 && r.type != GDEFSTOR_FIELD_TEXT)) {
        refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
        return;
      }
      l.folded = 1;
      r.folded = 1;
      compare_text(q, op, &l, &r);
      return;
    }
    if (op == GDEFSTOR_QUERY_NE) {
      /* No pair is equal: the negation of some pair being equal. */
      gdefssql_sb_kw(q->sb, "(NOT ");
      compare(q, GDEFSTOR_QUERY_EQ, &l, &r);
      gdefssql_sb_kw(q->sb, ")");
      return;
    }
    compare(q, op == GDEFSTOR_QUERY_IN ? GDEFSTOR_QUERY_EQ : op, &l, &r);
    return;
  }
  default:
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
}

/* ---- the statements ------------------------------------------------------- */

/* The sort key's expression; *nullable when it can be no value. */
/* (SELECT <value> FROM tN_cG c [its joins] WHERE c.ent = e.rid AND <c is
 * shown> AND <value> IS NOT NULL ORDER BY c.ord, c.item LIMIT ? OFFSET ?),
 * bound 1 and 0: a root multiple's first value, in the order its items
 * have. */
static void first_item(Qc * q, const Src * f) {
  Item it;
  char t[GDEFSSQL_NAME_CAP];
  next_alias(q, it.a);
  gdefssql_sb_kw(q->sb, "(SELECT ");
  /* The select list names the joins before the FROM list writes them: their
   * aliases are the next ones. */
  {
    unsigned alias = q->alias;
    size_t k;
    for (k = 0; f->trans && k < f->nlang; k++) {
      next_alias(q, it.tr[k]);
    }
    value_of(q, f, &it);
    q->alias = alias;
  }
  gdefssql_sb_kw(q->sb, " FROM ");
  gdefssql_name_table(t, f->owner->tno, GDEFSSQL_ROLE_CURRENT, f->grp);
  gdefssql_sb_table(q->sb, t);
  gdefssql_sb_kw(q->sb, " ");
  gdefssql_sb_ident(q->sb, it.a);
  item_joins(q, f, &it);
  gdefssql_sb_kw(q->sb, " WHERE ");
  col_is(q, it.a, "ent");
  gdefssql_sb_col(q->sb, f->owner->e, "rid");
  gdefssql_sb_kw(q->sb, " AND ");
  in_rows(q, f, &it);
  gdefssql_sb_kw(q->sb, " AND ");
  value_of(q, f, &it);
  gdefssql_sb_kw(q->sb, " IS NOT NULL ORDER BY ");
  gdefssql_sb_col(q->sb, it.a, "ord");
  gdefssql_sb_kw(q->sb, ", ");
  gdefssql_sb_col(q->sb, it.a, "item");
  gdefssql_sb_kw(q->sb, " LIMIT ");
  gdefssql_sb_int(q->sb, 1);
  gdefssql_sb_kw(q->sb, " OFFSET ");
  gdefssql_sb_int(q->sb, 0);
  gdefssql_sb_kw(q->sb, ")");
}

/* The aliases of the sorts' translation joins of the root item: r2 on. */
static void root_alias(char out[GDEFSSQL_NAME_CAP], size_t k) {
  snprintf(out, GDEFSSQL_NAME_CAP, "r%u", (unsigned)(k + 2));
}

static void sort_key(Qc * q, const GDEFSTOR_QuerySort * s, const Scope * main,
    int * nullable) {
  const GDEFSTOR_QueryOperand * o = &s->key;
  int first = (o->flags & GDEFSTOR_QUERY_FIRST) != 0;
  int empty = (o->flags & GDEFSTOR_QUERY_EMPTY_IF_NONE) != 0;
  *nullable = 0;
  if ((o->flags & ~(GDEFSTOR_QUERY_FIRST | GDEFSTOR_QUERY_EMPTY_IF_NONE)) !=
      0) {
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
  if (o->kind == GDEFSTOR_QUERY_FIELD) {
    GDEFSTOR_FieldInfo f;
    Src src;
    /* One value per entity: a single field of the root group, or (FIRST) a
     * multiple scalar one's first item. */
    if (!resolve_field(main->type, o->field, o->field_len, &f) ||
        f.parent != GDEFSTOR_TYPE_ROOT ||
        ((f.flags & GDEFSTOR_FIELD_MULTIPLE) != 0) != first ||
        (!first && f.in_group != 0) ||
        (empty && f.type != GDEFSTOR_FIELD_TEXT &&
            f.type != GDEFSTOR_FIELD_REFERENCE)) {
      refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
      return;
    }
    if (empty) {
      /* No value sorts as the empty text, tied with it. */
      gdefssql_sb_kw(q->sb, "COALESCE(");
    }
    {
      size_t at = 0;
      if (gdefstor_type_find(main->type, o->field, o->field_len, &at) !=
          GDEFSTOR_OK) {
        refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
        return;
      }
      memset(&src, 0, sizeof src);
      field_source(q, main, at, &f, q->plan->query->language_count, &src);
    }
    if (first) {
      first_item(q, &src);
    } else if (gdefssql_c_saved_copy(q, &src) != NULL) {
      /* s2 is the copy's row of the root item (statement()). */
      field_col(q, "s2", &src);
    } else {
      /* a2 is the root's '' row, r2 on its translations. */
      Item it;
      size_t k;
      strcpy(it.a, "a2");
      for (k = 0; k < src.nlang; k++) {
        root_alias(it.tr[k], k);
      }
      value_of(q, &src, &it);
    }
    if (empty) {
      gdefssql_sb_kw(q->sb, ", ");
      empty_param(q);
      gdefssql_sb_kw(q->sb, ")");
    }
    *nullable = !empty;
    return;
  }
  if (o->flags != 0) {
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
  if (o->kind == GDEFSTOR_QUERY_META || o->kind == GDEFSTOR_QUERY_ENTITY) {
    Src k;
    resolve(q, o, main, NULL, &k);
    if (failed(q)) {
      return;
    }
    scalar(q, &k);
    *nullable = k.nullable;
    return;
  }
  refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
}

/* Whether a sort reads the root row, (*translated) its translation, and
 * (*copied) the copy's: the field that says which copy. */
static int needs_root(Qc * q, const Scope * main, int * translated,
    Src * copied) {
  const GDEFSTOR_Query * query = q->plan->query;
  size_t i;
  int root = 0;
  *translated = 0;
  memset(copied, 0, sizeof *copied);
  for (i = 0; i < query->sort_count; i++) {
    const GDEFSTOR_QueryOperand * o = &query->sorts[i].key;
    GDEFSTOR_FieldInfo f;
    size_t at = 0;
    Src src;
    if (o->kind != GDEFSTOR_QUERY_FIELD ||
        (o->flags & GDEFSTOR_QUERY_FIRST) != 0) {
      continue;
    }
    root = 1;
    if (!resolve_field(main->type, o->field, o->field_len, &f) ||
        gdefstor_type_find(main->type, o->field, o->field_len, &at) !=
            GDEFSTOR_OK) {
      continue;
    }
    memset(&src, 0, sizeof src);
    field_source(q, main, at, &f, query->language_count, &src);
    if (gdefssql_c_saved_copy(q, &src) != NULL && src.grp == 0 &&
        !src.multiple) {
      *copied = src;
    } else if (src.trans && src.nlang > 0) {
      *translated = 1;
    }
  }
  return root;
}

static void statement(Qc * q, const Scope * main, int page) {
  const GDEFSTOR_Query * query = q->plan->query;
  size_t i;
  int translated = 0;
  Src copied;
  /* a0 and a1 are the queried entity and its state, a2 its root item; the
   * predicate's aliases start at a3 in both statements. */
  q->alias = 3;
  q->exists_at = 0;
  gdefssql_sb_kw(q->sb, page ? "SELECT " : "SELECT COUNT(*) FROM ");
  if (page) {
    gdefssql_sb_col(q->sb, main->e, "rid");
    gdefssql_sb_kw(q->sb, ", ");
    gdefssql_sb_col(q->sb, main->e, "pid");
    gdefssql_sb_kw(q->sb, " FROM ");
  }
  scope_tables(q, main);
  if (page && needs_root(q, main, &translated, &copied)) {
    char t[GDEFSSQL_NAME_CAP];
    gdefssql_sb_kw(q->sb, " LEFT JOIN ");
    gdefssql_name_table(t, main->tno, GDEFSSQL_ROLE_CURRENT, 0);
    gdefssql_sb_table(q->sb, t);
    gdefssql_sb_kw(q->sb, " ");
    gdefssql_sb_ident(q->sb, "a2");
    gdefssql_sb_kw(q->sb, " ON ");
    gdefssql_sb_col(q->sb, "a2", "ent");
    gdefssql_sb_kw(q->sb, " = ");
    gdefssql_sb_col(q->sb, main->e, "rid");
    /* In the ON, not the WHERE: an entity with no root yet stays, with no
     * value to sort by. */
    gdefssql_sb_kw(q->sb, " AND ");
    gdefssql_sb_col(q->sb, "a2", "lang");
    gdefssql_sb_kw(q->sb, " = ");
    empty_param(q);
    {
      size_t k;
      for (k = 0; translated && k < query->language_count; k++) {
        char r[GDEFSSQL_NAME_CAP];
        root_alias(r, k);
        gdefssql_sb_kw(q->sb, " LEFT JOIN ");
        gdefssql_name_table(t, main->tno, GDEFSSQL_ROLE_CURRENT, 0);
        gdefssql_sb_table(q->sb, t);
        gdefssql_sb_kw(q->sb, " ");
        gdefssql_sb_ident(q->sb, r);
        gdefssql_sb_kw(q->sb, " ON ");
        col_is(q, r, "ent");
        gdefssql_sb_col(q->sb, main->e, "rid");
        gdefssql_sb_kw(q->sb, " AND ");
        col_is(q, r, "lang");
        lang_param(q, k);
        gdefssql_sb_kw(q->sb, " AND ");
        reaches(q, main->e, k);
      }
    }
    if (copied.kind == SRC_FIELD) {
      /* In the ON too: an entity with no revision has no row and stays. */
      const GDEFSSQL_CopyUse * u = gdefssql_c_saved_copy(q, &copied);
      gdefssql_sb_kw(q->sb, " LEFT JOIN ");
      gdefssql_c_copy_table(&copied, t);
      gdefssql_sb_table(q->sb, t);
      gdefssql_sb_kw(q->sb, " ");
      gdefssql_sb_ident(q->sb, "s2");
      gdefssql_sb_kw(q->sb, " ON ");
      col_is(q, "s2", "cno");
      gdefssql_sb_int(q->sb, (int64_t)u->number);
      gdefssql_sb_kw(q->sb, " AND ");
      col_is(q, "s2", "ent");
      gdefssql_sb_col(q->sb, main->e, "rid");
      /* The root item: the whole key, so the record's row is sought by it. */
      gdefssql_sb_kw(q->sb, " AND ");
      col_is(q, "s2", "item");
      gdefssql_sb_int(q->sb, 1);
    }
  }
  if (query->where != NULL) {
    gdefssql_sb_kw(q->sb, " WHERE ");
    node(q, query->where, main, NULL, 1);
  }
  if (!failed(q) && q->exists_at != q->plan->exists_count) {
    refuse(q, GDEFSTOR_ERR_INVALID);
  }
  if (!page || failed(q)) {
    return;
  }
  gdefssql_sb_kw(q->sb, " ORDER BY ");
  for (i = 0; i < query->sort_count; i++) {
    const GDEFSTOR_QuerySort * s = &query->sorts[i];
    int nullable = 0;
    sort_key(q, s, main, &nullable);
    if (s->descending) {
      gdefssql_sb_kw(q->sb, " DESC");
    }
    if (nullable) {
      /* No value first ascending, last descending: as the port's order. */
      int want_first = !s->descending;
      int engine_first = q->d->nulls_low ? !s->descending : s->descending;
      if (want_first != engine_first) {
        gdefssql_sb_kw(q->sb, want_first ? " NULLS FIRST" : " NULLS LAST");
      }
    }
    gdefssql_sb_kw(q->sb, ", ");
  }
  /* The final tiebreak, ascending under any sort: the row. */
  gdefssql_sb_col(q->sb, main->e, "rid");
  gdefssql_sb_kw(q->sb, " LIMIT ");
  gdefssql_sb_int(q->sb, q->plan->limit > (uint64_t)INT64_MAX
                             ? INT64_MAX
                             : (int64_t)q->plan->limit);
  gdefssql_sb_kw(q->sb, " OFFSET ");
  gdefssql_sb_int(q->sb, query->offset > (uint64_t)INT64_MAX
                             ? INT64_MAX
                             : (int64_t)query->offset);
}

static GDEFSTOR_Result compile_plan_once(const GDEFSSQL_Dialect * d,
    const char * qual, const GDEFSTOR_ModelPlan * plan,
    const uint32_t * tnos, size_t ntnos, const GDEFSSQL_CopyUse * copies,
    GDEFSSQL_Sb * total, GDEFSSQL_Sb * page) {
  const GDEFSTOR_Query * query;
  Scope main;
  Qc q;
  int pass;
  (void)qual;
  if (d == NULL || plan == NULL || plan->query == NULL || plan->type == NULL ||
      tnos == NULL || ntnos != 1 + plan->exists_count ||
      (plan->exists_count > 0 && plan->exists_types == NULL) ||
      plan->query->size != sizeof(GDEFSTOR_Query) ||
      (plan->query->languages == NULL && plan->query->language_count != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  query = plan->query;
  if (query->language_count > GDEFSTOR_QUERY_MAX_LANGUAGES) {
    return GDEFSTOR_ERR_UNSUPPORTED;
  }
  {
    size_t k;
    for (k = 0; k < query->language_count; k++) {
      if (query->languages[k].tag == NULL || query->languages[k].len == 0 ||
          query->languages[k].len > GDEFSTOR_MODEL_MAX_LANGUAGE_BYTES) {
        return GDEFSTOR_ERR_INVALID;
      }
    }
  }
  if (query->sort_count > GDEFSTOR_QUERY_MAX_SORTS ||
      (query->sorts == NULL && query->sort_count != 0)) {
    return GDEFSTOR_ERR_UNSUPPORTED;
  }
  memset(&main, 0, sizeof main);
  main.type = plan->type;
  main.tno = tnos[0];
  main.use = copies;
  gdefssql_name_alias(main.e, 0);
  gdefssql_name_alias(main.n, 1);
  for (pass = 0; pass < (plan->count_only ? 1 : 2); pass++) {
    memset(&q, 0, sizeof q);
    q.d = d;
    q.plan = plan;
    q.tnos = tnos;
    q.ntnos = ntnos;
    q.uses = copies;
    q.reads_copies = 1;
    q.sb = pass == 0 ? total : page;
    statement(&q, &main, pass == 1);
    /* A builder that ran out of memory stopped the walk wherever it was, so
     * its error comes first: what the walk concluded after it means nothing. */
    if (q.sb->rc != GDEFSTOR_OK) {
      return q.sb->rc;
    }
    if (q.rc != GDEFSTOR_OK) {
      return q.rc;
    }
    if (q.sb->nbinds > d->max_binds) {
      return GDEFSTOR_ERR_LIMIT;
    }
  }
  return GDEFSTOR_OK;
}

/* ---- for the nested compiler (compile_internal.h) ------------------------ */

void gdefssql_c_refuse(Qc * q, GDEFSTOR_Result rc) {
  refuse(q, rc);
}

void gdefssql_c_next_alias(Qc * q, char out[GDEFSSQL_NAME_CAP]) {
  next_alias(q, out);
}

void gdefssql_c_seek(Qc * q, const GDEFSTOR_QueryNode * n,
    const Scope * here, const Src * f) {
  Src l = *f;
  Src r;
  l.owner = here;
  resolve(q, &n->right, here, NULL, &r);
  if (failed(q)) {
    return;
  }
  if (!same_class(&l, &r)) {
    refuse(q, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
  field_in(q, n->op, &l, &r);
}

void gdefssql_c_node(Qc * q, const GDEFSTOR_QueryNode * n,
    const Scope * here) {
  node(q, n, here, NULL, 1);
}

void gdefssql_c_truth(Qc * q, int value) {
  truth(q, value);
}

void gdefssql_c_lang_param(Qc * q, size_t k) {
  lang_param(q, k);
}

void gdefssql_c_empty_param(Qc * q) {
  empty_param(q);
}

void gdefssql_c_reaches(Qc * q, const char * ent, size_t k) {
  reaches(q, ent, k);
}

int gdefssql_c_resolve_field(const GDEFSTOR_Type * type, const char * path,
    size_t len, GDEFSTOR_FieldInfo * out) {
  return resolve_field(type, path, len, out);
}

void gdefssql_c_field_source(Qc * q, const Scope * owner, size_t at,
    const GDEFSTOR_FieldInfo * f, size_t nlang, Src * out) {
  field_source(q, owner, at, f, nlang, out);
}

void gdefssql_c_in_rows(Qc * q, const Src * f, const Item * it) {
  in_rows(q, f, it);
}

void gdefssql_c_item_joins(Qc * q, const Src * f, Item * it) {
  item_joins(q, f, it);
}

void gdefssql_c_value_of(Qc * q, const Src * f, const Item * it) {
  value_of(q, f, it);
}

void gdefssql_c_driven_open(Qc * q, const char * table, const char * alias) {
  driven_open(q, table, alias);
}

void gdefssql_c_driven_close(Qc * q, const char * alias) {
  driven_close(q, alias);
}

void gdefssql_c_exists_close(Qc * q) {
  exists_close(q);
}

void gdefssql_c_blind(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here,
    const char * item) {
  blind_in(q, n, here, item);
}

GDEFSTOR_Result gdefssql_compile_plan(const GDEFSSQL_Dialect * d,
    const char * qual, const GDEFSTOR_ModelPlan * plan,
    const uint32_t * tnos, size_t ntnos, const GDEFSSQL_CopyUse * copies,
    GDEFSSQL_Sb * total, GDEFSSQL_Sb * page) {
  GDEFSTOR_Result rc = compile_plan_once(d, qual, plan, tnos, ntnos, copies,
      total, page);
  /* A copy's parameters must never refuse a statement the current tables
   * answer. */
  if (rc == GDEFSTOR_ERR_LIMIT && copies != NULL) {
    gdefssql_sb_reset(total);
    total->rc = GDEFSTOR_OK;
    if (page != NULL) {
      gdefssql_sb_reset(page);
      page->rc = GDEFSTOR_OK;
    }
    rc = compile_plan_once(d, qual, plan, tnos, ntnos, NULL, total, page);
  }
  return rc;
}

/* ---- the public form ------------------------------------------------------ */

struct GDEFSSQL_Compiled {
  const GDEFSTOR_Allocator * alloc;
  GDEFSSQL_Dialect d;
  size_t count;
  GDEFSSQL_Sb sb[2];
};

GDEFSSQL_Result gdefssql_query_compile(const GDEFSSQL_Dialect * dialect,
    const char * qualifier, const GDEFSTOR_ModelPlan * plan,
    const uint32_t * type_numbers, size_t type_number_count,
    const GDEFSSQL_CopyUse * copies, const GDEFSSQL_Allocator * allocator,
    GDEFSSQL_Compiled ** out) {
  const GDEFSTOR_Allocator * alloc =
      allocator != NULL ? allocator : gcu_allocator_default();
  GDEFSSQL_Compiled * c;
  GDEFSTOR_Result rc;
  GDEFSSQL_Result check;
  if (out == NULL || plan == NULL) {
    return GDEFSSQL_ERR_INVALID;
  }
  check = gdefssql_dialect_check(dialect);
  if (check != GDEFSSQL_OK) {
    return check;
  }
  if (qualifier != NULL && qualifier[0] != '\0' &&
      !gdefssql_name_ok(qualifier, dialect->max_identifier)) {
    return GDEFSSQL_ERR_INVALID;
  }
  c = (GDEFSSQL_Compiled *)gdefssql_mem0(alloc, sizeof *c);
  if (c == NULL) {
    return GDEFSSQL_ERR_OOM;
  }
  c->alloc = alloc;
  c->d = *dialect;
  c->count = plan->count_only ? 1 : 2;
  gdefssql_sb_init(&c->sb[0], alloc, &c->d, qualifier);
  gdefssql_sb_init(&c->sb[1], alloc, &c->d, qualifier);
  rc = gdefssql_compile_plan(&c->d, qualifier, plan, type_numbers,
      type_number_count, copies, &c->sb[0], &c->sb[1]);
  if (rc != GDEFSTOR_OK) {
    gdefssql_compiled_free(c);
    return gdefssql_result_from_port(rc);
  }
  *out = c;
  return GDEFSSQL_OK;
}

GDEFSSQL_Result gdefssql_nested_compile(const GDEFSSQL_Dialect * dialect,
    const char * qualifier, const GDEFSTOR_ModelNestedPlan * plan,
    const uint32_t * type_numbers, size_t type_number_count,
    const GDEFSSQL_CopyUse * copies, const GDEFSSQL_Allocator * allocator,
    GDEFSSQL_Compiled ** out) {
  const GDEFSTOR_Allocator * alloc =
      allocator != NULL ? allocator : gcu_allocator_default();
  GDEFSSQL_Compiled * c;
  GDEFSTOR_Result rc;
  GDEFSSQL_Result check;
  if (out == NULL || plan == NULL) {
    return GDEFSSQL_ERR_INVALID;
  }
  check = gdefssql_dialect_check(dialect);
  if (check != GDEFSSQL_OK) {
    return check;
  }
  if (qualifier != NULL && qualifier[0] != '\0' &&
      !gdefssql_name_ok(qualifier, dialect->max_identifier)) {
    return GDEFSSQL_ERR_INVALID;
  }
  c = (GDEFSSQL_Compiled *)gdefssql_mem0(alloc, sizeof *c);
  if (c == NULL) {
    return GDEFSSQL_ERR_OOM;
  }
  c->alloc = alloc;
  c->d = *dialect;
  c->count = 1;
  gdefssql_sb_init(&c->sb[0], alloc, &c->d, qualifier);
  gdefssql_sb_init(&c->sb[1], alloc, &c->d, qualifier);
  rc = gdefssql_compile_nested(&c->d, qualifier, plan, type_numbers,
      type_number_count, copies, &c->sb[0], NULL);
  if (rc != GDEFSTOR_OK) {
    gdefssql_compiled_free(c);
    return gdefssql_result_from_port(rc);
  }
  *out = c;
  return GDEFSSQL_OK;
}

size_t gdefssql_compiled_count(const GDEFSSQL_Compiled * c) {
  return c == NULL ? 0 : c->count;
}

GDEFSSQL_Result gdefssql_compiled_text(const GDEFSSQL_Compiled * c,
    size_t index, const char ** out_text, size_t * out_len) {
  if (c == NULL || index >= c->count || out_text == NULL || out_len == NULL) {
    return GDEFSSQL_ERR_INVALID;
  }
  *out_text = c->sb[index].text != NULL ? c->sb[index].text : "";
  *out_len = c->sb[index].len;
  return GDEFSSQL_OK;
}

size_t gdefssql_compiled_bind_count(const GDEFSSQL_Compiled * c,
    size_t index) {
  return (c == NULL || index >= c->count) ? 0 : c->sb[index].nbinds;
}

GDEFSSQL_Result gdefssql_compiled_bind(const GDEFSSQL_Compiled * c,
    size_t index, size_t k, GDEFSSQL_Datum * out) {
  if (c == NULL || index >= c->count || out == NULL ||
      k >= c->sb[index].nbinds) {
    return GDEFSSQL_ERR_INVALID;
  }
  *out = c->sb[index].binds[k];
  return GDEFSSQL_OK;
}

void gdefssql_compiled_free(GDEFSSQL_Compiled * c) {
  if (c == NULL) {
    return;
  }
  gdefssql_sb_free(&c->sb[0]);
  gdefssql_sb_free(&c->sb[1]);
  gcu_allocator_free(c->alloc, c);
}
