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
 * The nested query compiler (compile.h): one statement that means exactly what
 * gdefstor_model_nested_scan() answers (nested_query.h). The statement is
 *
 *     WITH "page" AS MATERIALIZED (the base: present, sorted, paged, counted),
 *          "lN" AS MATERIALIZED (the members of list N), ...   -- lists with
 *                                                             -- lists under
 *     SELECT ... FROM "page" ...                 -- base rows
 *     UNION ALL SELECT ... FROM (members) ...    -- one for each listed list
 *     UNION ALL SELECT ... WHERE NOT EXISTS (SELECT NULL FROM "page")
 *     ORDER BY "pos", "n1", "i1", ... LIMIT ?
 *
 * A list's members are numbered and counted by its parent ROW, which is the
 * provenance of the parent (one record may be the parent many times), before
 * the cap. The last branch carries the total of a page past the end.
 *
 * A record is one instance of a node: the columns of every target type it may
 * be, at most one of which is not NULL. A value is a correlated subquery on
 * the current table (the translation of the first consulted language that has
 * one, else the shared row), so languages add no tables to a join; a field
 * hidden by a condition is `CASE WHEN cond THEN value END` wherever it is
 * read. `where`, `link_where`, tests and conditions are compiled by the query
 * compiler (compile.c), and a path predicate's operands are the instances
 * PathOps reaches, so the predicate forms are one implementation.
 */

#include <ghoti.io/defiant-storage-sql/macros.h>
#include "compile_internal.h"

#include <ghoti.io/cutil/allocator.h>
#include <string.h>

#define MAX_TARGETS GDEFSTOR_NESTED_MAX_TARGETS

/* One instance of a node in a FROM list. For each target of its record node
 * that the instance reads (the bits of `live`): the entity and state aliases,
 * and for an ITEMS node the item row's, its group and whether it is in a
 * per-language list. */
typedef struct Inst {
  size_t node;
  unsigned live;
  Scope s[MAX_TARGETS];
  char item[MAX_TARGETS][GDEFSSQL_NAME_CAP]; /* "" for a record */
  uint32_t group[MAX_TARGETS];
  int localized[MAX_TARGETS];
  struct Inst * next; /* the allocations */
} Inst;

typedef struct Nc {
  Qc q;
  const GDEFSTOR_ModelNestedPlan * plan;
  const GDEFSTOR_NestedQuery * nq;
  const uint32_t * tnos;
  const GDEFSSQL_CopyUse * copies; /* by type, or NULL */
  int narrow; /* may add seeks and walk a sort key's index */
  GDEFSTOR_Query query;         /* the languages, for the predicate compiler */
  GDEFSTOR_ModelPlan languages; /* the plan outside a predicate */
  Inst * all;                   /* every instance, for release */
  Inst * scope;                 /* the path predicate's */
  size_t tables;                /* joined so far by the SELECT being written */
  /* The statement's value columns: the SQL type of each, and for the branch
   * being written the query column and part that fill it (column * 4 + part,
   * plus 1; 0 for none). */
  int * out_types;
  size_t * out_owner;
  size_t nouts;
} Nc;

/* What a value column holds of a query column. */
enum { PART_VALUE, PART_LANGUAGE, PART_SUBJECT };

/* A join being written. */
typedef struct Join {
  char alias[GDEFSSQL_NAME_CAP];
  int left;
} Join;

/* A place in the statement. */
typedef struct Mark {
  size_t len;
  size_t binds;
} Mark;

static const PathOps kPath;

/* ---- small things --------------------------------------------------------- */

static Nc * nc_of(Qc * q) {
  return (Nc *)q->path_ctx;
}

static int failed(const Nc * c) {
  return c->q.rc != GDEFSTOR_OK || c->q.sb->rc != GDEFSTOR_OK;
}

static void refuse(Nc * c, GDEFSTOR_Result rc) {
  gdefssql_c_refuse(&c->q, rc);
}

static void kw(Nc * c, const char * s) {
  gdefssql_sb_kw(c->q.sb, s);
}

static void col(Nc * c, const char * alias, const char * name) {
  gdefssql_sb_col(c->q.sb, alias, name);
}

static void ident(Nc * c, const char * name) {
  gdefssql_sb_ident(c->q.sb, name);
}

static void bind(Nc * c, int64_t v) {
  gdefssql_sb_int(c->q.sb, v);
}

static void empty_text(Nc * c) {
  gdefssql_c_empty_param(&c->q);
}

static Mark mark(const Nc * c) {
  Mark m;
  m.len = c->q.sb->len;
  m.binds = c->q.sb->nbinds;
  return m;
}

/* What was written since @p mid goes before what was written from @p from. */
static void rotate(Nc * c, Mark from, Mark mid) {
  gdefssql_sb_rotate(c->q.sb, from.len, mid.len, from.binds, mid.binds);
}

/* The dialect's name of a column type, with no collation: what a CAST
 * takes. */
static void type_name(Nc * c, int coltype) {
  kw(c, c->q.d->type_names[coltype]);
}

static void collation(Nc * c) {
  if (c->q.d->text_collation != NULL && c->q.d->text_collation[0] != '\0') {
    kw(c, " ");
    kw(c, c->q.d->text_collation);
  }
}

static void null_as(Nc * c, int coltype) {
  kw(c, "CAST(NULL AS ");
  type_name(c, coltype);
  kw(c, ")");
}

/* A bound integer in a select list, where no column gives it a type. */
static void int_column(Nc * c, int64_t v) {
  kw(c, "CAST(");
  bind(c, v);
  kw(c, " AS ");
  type_name(c, GDEFSSQL_COL_INTEGER);
  kw(c, ")");
}

/* @p head followed by @p n in decimal. */
static void numbered_name(char out[GDEFSSQL_NAME_CAP], const char * head,
    size_t n) {
  char digits[24];
  size_t len = 0;
  size_t at = strlen(head);
  memcpy(out, head, at);
  do {
    digits[len++] = (char)('0' + n % 10);
    n /= 10;
  } while (n != 0);
  while (len > 0) {
    out[at++] = digits[--len];
  }
  out[at] = '\0';
}

/* ` AS "head<n>"`. */
static void as_numbered(Nc * c, const char * head, size_t n) {
  char name[GDEFSSQL_NAME_CAP];
  numbered_name(name, head, n);
  kw(c, " AS ");
  ident(c, name);
}

static void as_name(Nc * c, const char * name) {
  kw(c, " AS ");
  ident(c, name);
}

/* `, alias."head<n>"`. */
static void more_numbered(Nc * c, const char * alias, const char * head,
    size_t n) {
  char name[GDEFSSQL_NAME_CAP];
  numbered_name(name, head, n);
  kw(c, ", ");
  col(c, alias, name);
}

/* The tables one SELECT joins are within the dialect's limit. */
static void joins(Nc * c, size_t n) {
  c->tables += n;
  if (c->q.d->max_joins != 0 && c->tables > c->q.d->max_joins) {
    refuse(c, GDEFSTOR_ERR_LIMIT);
  }
}

/* ---- the tree ------------------------------------------------------------- */

static int is_list(const Nc * c, size_t n) {
  int kind = c->nq->nodes[n].kind;
  return kind == GDEFSTOR_NESTED_ITEMS || kind == GDEFSTOR_NESTED_REVERSE ||
         kind == GDEFSTOR_NESTED_LINK;
}

static int is_listed(const Nc * c, size_t n) {
  return n == 0 || (is_list(c, n) && c->nq->nodes[n].listed != 0);
}

static size_t record_node(const Nc * c, size_t n) {
  while (c->nq->nodes[n].kind == GDEFSTOR_NESTED_ITEMS) {
    n = c->nq->nodes[n].parent;
  }
  return n;
}

/* The listed node whose rows node @p n is read in, or SIZE_MAX. */
static size_t home_of(const Nc * c, size_t n) {
  while (n != 0 && !is_list(c, n)) {
    n = c->nq->nodes[n].parent;
  }
  return is_listed(c, n) ? n : SIZE_MAX;
}

/* How many listed lists are on the way to listed node @p n, itself one. */
static size_t depth_of(const Nc * c, size_t n) {
  size_t d = 0;
  for (; n != 0; n = c->nq->nodes[n].parent) {
    d += is_listed(c, n) ? 1 : 0;
  }
  return d;
}

/* The listed node above listed list @p n. */
static size_t list_above(const Nc * c, size_t n) {
  return home_of(c, c->nq->nodes[n].parent);
}

static int has_lists_under(const Nc * c, size_t n) {
  size_t i;
  for (i = n + 1; i < c->nq->node_count; i++) {
    if (is_listed(c, i) && list_above(c, i) == n) {
      return 1;
    }
  }
  return 0;
}

static size_t type_at(const Nc * c, const char * name, size_t len) {
  size_t i;
  for (i = 0; i < c->plan->type_count; i++) {
    const char * n = NULL;
    size_t l = 0;
    if (gdefstor_type_name(c->plan->types[i], &n, &l) == GDEFSTOR_OK &&
        l == len && memcmp(n, name, len) == 0) {
      return i;
    }
  }
  return SIZE_MAX;
}

static size_t ntargets(const Nc * c, size_t node) {
  return c->nq->nodes[record_node(c, node)].target_count;
}

static const GDEFSTOR_NestedTarget * target(const Nc * c, size_t node,
    size_t k) {
  return &c->nq->nodes[record_node(c, node)].targets[k];
}

static unsigned all_targets(const Nc * c, size_t node) {
  return (1u << ntargets(c, node)) - 1u;
}

static int live(const Inst * in, size_t k) {
  return (in->live >> k) & 1u;
}

static size_t live_count(const Inst * in) {
  unsigned bits = in->live;
  size_t n = 0;
  for (; bits != 0; bits >>= 1) {
    n += bits & 1u;
  }
  return n;
}

static int field_info(const GDEFSTOR_Type * t, size_t at,
    GDEFSTOR_FieldInfo * out) {
  memset(out, 0, sizeof *out);
  out->size = sizeof *out;
  return gdefstor_type_field(t, at, out) == GDEFSTOR_OK;
}

/* The group that holds group @p group of @p type. */
static uint32_t group_above(const GDEFSTOR_Type * type, uint32_t group) {
  size_t n = gdefstor_type_field_count(type);
  size_t i;
  for (i = 0; i < n; i++) {
    GDEFSTOR_FieldInfo f;
    if (field_info(type, i, &f) &&
        (f.type == GDEFSTOR_FIELD_GROUP ||
            (f.flags & GDEFSTOR_FIELD_MULTIPLE) != 0) &&
        f.group == group) {
      return f.in_group;
    }
  }
  return 0;
}

/* The field @p path (the node's list's own for "") of @p type at node @p node,
 * or 0 if the type has none. */
static int find_field(const Nc * c, size_t node, const GDEFSTOR_Type * type,
    const char * path, size_t len, size_t * out, GDEFSTOR_FieldInfo * f) {
  if (len == 0) {
    path = c->nq->nodes[node].field;
    len = c->nq->nodes[node].field_len;
  }
  return path != NULL && len != 0 &&
         gdefstor_type_find(type, path, len, out) == GDEFSTOR_OK &&
         field_info(type, *out, f);
}

/* Whether target @p k of list node @p node has its list. */
static int has_list(const Nc * c, size_t node, const GDEFSTOR_Type * type) {
  size_t at = 0;
  return gdefstor_type_find(type, c->nq->nodes[node].field,
             c->nq->nodes[node].field_len, &at) == GDEFSTOR_OK;
}

/* ---- instances ------------------------------------------------------------ */

/* An instance of @p node reading every target, its tables not yet named. */
static Inst * inst_new(Nc * c, size_t node) {
  Inst * in = (Inst *)gdefssql_mem0(c->q.sb->alloc, sizeof *in);
  size_t k;
  if (in == NULL) {
    refuse(c, GDEFSTOR_ERR_OOM);
    return NULL;
  }
  in->node = node;
  in->next = c->all;
  c->all = in;
  in->live = all_targets(c, node);
  for (k = 0; k < ntargets(c, node); k++) {
    const GDEFSTOR_NestedTarget * t = target(c, node, k);
    size_t type = type_at(c, t->type, t->type_len);
    if (type == SIZE_MAX) {
      refuse(c, GDEFSTOR_ERR_INVALID);
      return NULL;
    }
    in->s[k].type = c->plan->types[type];
    in->s[k].tno = c->tnos[type];
    in->s[k].use = c->copies != NULL ? &c->copies[type] : NULL;
  }
  return in;
}

static void inst_release(Nc * c) {
  while (c->all != NULL) {
    Inst * in = c->all;
    c->all = in->next;
    gcu_allocator_free(c->q.sb->alloc, in);
  }
}

/* The entity column @p name of record instance @p in, whichever its type. */
static void entity_column(Nc * c, const Inst * in, const char * name) {
  size_t k;
  size_t n = live_count(in);
  size_t done = 0;
  if (n > 1) {
    kw(c, "COALESCE(");
  }
  for (k = 0; k < MAX_TARGETS; k++) {
    if (live(in, k)) {
      kw(c, done++ == 0 ? "" : ", ");
      col(c, in->s[k].e, name);
    }
  }
  if (n > 1) {
    kw(c, ")");
  }
}

/* ---- joins ---------------------------------------------------------------- */

/* A join whose condition follows: inner, the FROM list before it driving, or
 * left, keeping a row where nothing matches. */
static void join_open(Nc * c, int left, const char * table, Join * j) {
  j->left = left;
  if (!left) {
    gdefssql_c_driven_open(&c->q, table, j->alias);
  } else {
    kw(c, c->q.d->lateral_joins ? " LEFT JOIN LATERAL (SELECT * FROM "
                                : " LEFT JOIN ");
    gdefssql_sb_table(c->q.sb, table);
    kw(c, " ");
    ident(c, j->alias);
    kw(c, c->q.d->lateral_joins ? " WHERE " : " ON ");
  }
  joins(c, 1);
}

static void join_close(Nc * c, const Join * j) {
  if (!j->left) {
    gdefssql_c_driven_close(&c->q, j->alias);
  } else if (c->q.d->lateral_joins) {
    gdefssql_c_exists_close(&c->q);
    kw(c, " ");
    ident(c, j->alias);
    kw(c, " ON (NULL IS NULL)");
  }
}

/* A condition on the rows of the FROM list so far: a join of one row where it
 * holds, the condition following. */
static void filter_open(Nc * c, char x[GDEFSSQL_NAME_CAP]) {
  gdefssql_c_next_alias(&c->q, x);
  kw(c, c->q.d->lateral_joins ? " CROSS JOIN LATERAL (SELECT "
                              : " CROSS JOIN (SELECT ");
  int_column(c, 1);
  as_name(c, "one");
  if (c->q.d->lateral_joins) {
    kw(c, " WHERE ");
  } else {
    kw(c, ") ");
    ident(c, x);
    kw(c, " ON ");
  }
  joins(c, 1);
}

static void filter_close(Nc * c, const char * x) {
  if (c->q.d->lateral_joins) {
    gdefssql_c_exists_close(&c->q);
    kw(c, " ");
    ident(c, x);
  }
}

/* The state rows of the record instance's entities, joined. */
static void join_states(Nc * c, Inst * in) {
  size_t k;
  for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
    char t[GDEFSSQL_NAME_CAP];
    Join j;
    if (!live(in, k)) {
      continue;
    }
    gdefssql_c_next_alias(&c->q, in->s[k].n);
    memcpy(j.alias, in->s[k].n, sizeof j.alias);
    gdefssql_name_table(t, in->s[k].tno, GDEFSSQL_ROLE_NOW, 0);
    join_open(c, 1, t, &j);
    col(c, j.alias, "rid");
    kw(c, " = ");
    col(c, in->s[k].e, "rid");
    join_close(c, &j);
  }
}

/* The join of the entity table of target @p k of @p in, at a new alias: the
 * condition follows. */
static void join_entity(Nc * c, Inst * in, size_t k, int left, Join * j) {
  char t[GDEFSSQL_NAME_CAP];
  gdefssql_c_next_alias(&c->q, in->s[k].e);
  memcpy(j->alias, in->s[k].e, sizeof j->alias);
  gdefssql_name_table(t, in->s[k].tno, GDEFSSQL_ROLE_ENTITY, 0);
  join_open(c, left, t, j);
}

/* ---- the predicate compiler ----------------------------------------------- */

static size_t count_exists(const GDEFSTOR_QueryNode * n,
    const GDEFSTOR_QueryNode ** out, size_t at, size_t depth) {
  size_t i;
  if (n == NULL || depth > GDEFSTOR_QUERY_MAX_DEPTH) {
    return at;
  }
  if (n->op == GDEFSTOR_QUERY_EXISTS) {
    if (out != NULL) {
      out[at] = n;
    }
    return at + 1;
  }
  for (i = 0; n->children != NULL && i < n->child_count; i++) {
    at = count_exists(n->children[i], out, at, depth + 1);
  }
  return at;
}

/* Compile tree @p n: a `where`-form one over @p scope, or a path one at
 * instance @p at (then @p scope is NULL). Whatever the compiler was doing
 * around it is put back: a condition is compiled where a value is read. */
static void predicate(Nc * c, const GDEFSTOR_QueryNode * n,
    const Scope * scope, Inst * at, int reads_copies) {
  Qc * q = &c->q;
  const GDEFSTOR_Allocator * alloc = q->sb->alloc;
  GDEFSTOR_ModelPlan plan;
  const GDEFSTOR_QueryNode ** nodes;
  const GDEFSTOR_Type ** types;
  uint32_t * tnos;
  GDEFSSQL_CopyUse * uses;
  const Qc held = *q;
  Inst * scope_held = c->scope;
  size_t count = count_exists(n, NULL, 0, 0);
  size_t i;
  if (failed(c)) {
    return;
  }
  nodes = (const GDEFSTOR_QueryNode **)gdefssql_mem0(alloc,
      (count + 1) * sizeof *nodes);
  types = (const GDEFSTOR_Type **)gdefssql_mem0(alloc,
      (count + 1) * sizeof *types);
  tnos = (uint32_t *)gdefssql_mem0(alloc, (count + 1) * sizeof *tnos);
  uses = (GDEFSSQL_CopyUse *)gdefssql_mem0(alloc, (count + 1) * sizeof *uses);
  if (nodes == NULL || types == NULL || tnos == NULL || uses == NULL) {
    refuse(c, GDEFSTOR_ERR_OOM);
    goto done;
  }
  count_exists(n, nodes, 0, 0);
  tnos[0] = scope != NULL ? scope->tno : 0;
  for (i = 0; i < count; i++) {
    size_t t = type_at(c, nodes[i]->exists_type, nodes[i]->exists_type_len);
    if (t == SIZE_MAX) {
      refuse(c, GDEFSTOR_ERR_INVALID);
      goto done;
    }
    types[i] = c->plan->types[t];
    tnos[i + 1] = c->tnos[t];
    if (c->copies != NULL) {
      uses[i + 1] = c->copies[t];
    }
  }
  if (scope != NULL && scope->use != NULL) {
    uses[0] = *scope->use;
  }
  memset(&plan, 0, sizeof plan);
  plan.alloc = alloc;
  plan.query = &c->query;
  plan.type = scope != NULL ? scope->type : NULL;
  plan.exists_types = types;
  plan.exists_count = count;
  q->plan = &plan;
  q->tnos = tnos;
  q->ntnos = count + 1;
  q->uses = uses;
  q->reads_copies = reads_copies;
  q->exists_at = 0;
  q->row = NULL;
  q->row_of = NULL;
  q->in_exists = 0;
  q->path = scope != NULL ? NULL : &kPath;
  c->scope = scope != NULL ? NULL : at;
  gdefssql_c_node(q, n, scope);
done:
  /* The aliases used and the first error stay. */
  q->plan = held.plan;
  q->tnos = held.tnos;
  q->ntnos = held.ntnos;
  q->uses = held.uses;
  q->reads_copies = held.reads_copies;
  q->exists_at = held.exists_at;
  q->row = held.row;
  q->row_of = held.row_of;
  q->in_exists = held.in_exists;
  q->path = held.path;
  c->scope = scope_held;
  gcu_allocator_free(alloc, (void *)nodes);
  gcu_allocator_free(alloc, (void *)types);
  gcu_allocator_free(alloc, tnos);
  gcu_allocator_free(alloc, uses);
}

/* ---- values --------------------------------------------------------------- */

enum { READ_VALUE, READ_FOLDED, READ_SUBJECT, READ_LANGUAGE };

static void column_name(char out[GDEFSSQL_NAME_CAP], uint32_t column,
    int mode) {
  if (mode == READ_LANGUAGE) {
    memcpy(out, "lang", 5);
    return;
  }
  gdefssql_name_column(out, column,
      mode == READ_FOLDED ? GDEFSSQL_COLUMN_FOLDED
      : mode == READ_SUBJECT ? GDEFSSQL_COLUMN_SUBJECT
                             : GDEFSSQL_COLUMN_VALUE);
}

/* That row @p a of group @p group is under item row @p item of group
 * @p above, through the single groups between them. */
static void under_item(Nc * c, const Scope * s, const char * a, uint32_t group,
    const char * item, uint32_t above) {
  uint32_t up = group_above(s->type, group);
  col(c, a, "parent");
  if (up == above) {
    kw(c, " = ");
    col(c, item, "item");
  } else {
    char m[GDEFSSQL_NAME_CAP];
    char t[GDEFSSQL_NAME_CAP];
    gdefssql_c_next_alias(&c->q, m);
    gdefssql_name_table(t, s->tno, GDEFSSQL_ROLE_CURRENT, up);
    kw(c, " IN (SELECT ");
    col(c, m, "item");
    kw(c, " FROM ");
    gdefssql_sb_table(c->q.sb, t);
    kw(c, " ");
    ident(c, m);
    kw(c, " WHERE ");
    col(c, m, "ent");
    kw(c, " = ");
    col(c, s->e, "rid");
    kw(c, " AND ");
    col(c, m, "lang");
    kw(c, " = ");
    col(c, item, "lang");
    kw(c, " AND ");
    under_item(c, s, m, up, item, above);
    kw(c, ")");
  }
}

/* (SELECT a.col FROM tN_cG a WHERE <the row of the record, or under the item,
 * in one language>): language @p k's translation, or (k == SIZE_MAX) the
 * shared row's value. */
static void read_row(Nc * c, const Src * f, const Inst * in, size_t target_k,
    size_t k, int mode) {
  const Scope * s = &in->s[target_k];
  const char * item = in->item[target_k];
  char a[GDEFSSQL_NAME_CAP];
  char t[GDEFSSQL_NAME_CAP];
  char name[GDEFSSQL_NAME_CAP];
  gdefssql_c_next_alias(&c->q, a);
  column_name(name, f->col, mode);
  gdefssql_name_table(t, s->tno, GDEFSSQL_ROLE_CURRENT, f->grp);
  kw(c, "(SELECT ");
  col(c, a, name);
  kw(c, " FROM ");
  gdefssql_sb_table(c->q.sb, t);
  kw(c, " ");
  ident(c, a);
  kw(c, " WHERE ");
  col(c, a, "ent");
  kw(c, " = ");
  col(c, s->e, "rid");
  if (item[0] != '\0') {
    kw(c, " AND ");
    if (f->grp == in->group[target_k]) {
      col(c, a, "item");
      kw(c, " = ");
      col(c, item, "item");
    } else {
      under_item(c, s, a, f->grp, item, in->group[target_k]);
    }
  }
  kw(c, " AND ");
  col(c, a, "lang");
  kw(c, " = ");
  if (k != SIZE_MAX) {
    gdefssql_c_lang_param(&c->q, k);
    kw(c, " AND ");
    gdefssql_c_reaches(&c->q, s->e, k);
  } else if (item[0] != '\0') {
    col(c, item, "lang");
  } else {
    empty_text(c);
  }
  kw(c, ")");
}

/* The value (or what goes with it) of field @p f in target @p t of @p in. */
static void field_value(Nc * c, const Src * f, const Inst * in, size_t t,
    int mode) {
  const Scope * s = &in->s[t];
  const char * item = in->item[t];
  const int own = item[0] == '\0';
  const int on_item = !own && f->grp == in->group[t];
  char name[GDEFSSQL_NAME_CAP];
  size_t k;
  column_name(name, f->col, mode);
  if (own && f->localized) {
    /* A record reads no per-language list: an ITEMS node does. */
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  if (mode != READ_LANGUAGE && own && f->grp == 0 && !f->multiple &&
      gdefssql_c_saved_copy(&c->q, f) != NULL) {
    /* A sort key: the copy's row of the record. */
    char a[GDEFSSQL_NAME_CAP];
    char table[GDEFSSQL_NAME_CAP];
    gdefssql_c_next_alias(&c->q, a);
    gdefssql_c_copy_table(f, table);
    joins(c, 1);
    kw(c, "(SELECT ");
    col(c, a, name);
    kw(c, " FROM ");
    gdefssql_sb_table(c->q.sb, table);
    kw(c, " ");
    ident(c, a);
    kw(c, " WHERE ");
    col(c, a, "cno");
    kw(c, " = ");
    bind(c, (int64_t)gdefssql_c_saved_copy(&c->q, f)->number);
    kw(c, " AND ");
    col(c, a, "ent");
    kw(c, " = ");
    col(c, s->e, "rid");
    /* The root item: the whole key, so no engine reads a copy's every entry
     * through the value index to find one record. */
    kw(c, " AND ");
    col(c, a, "item");
    kw(c, " = ");
    bind(c, 1);
    kw(c, ")");
    return;
  }
  if (f->trans && f->nlang > 0) {
    if (mode == READ_LANGUAGE) {
      /* The tag the value was read from, else the record's source. */
      kw(c, "CASE");
      for (k = 0; k < f->nlang; k++) {
        kw(c, k == 0 ? " WHEN " : " ELSE CASE WHEN ");
        read_row(c, f, in, t, k, READ_VALUE);
        kw(c, " IS NOT NULL THEN CAST(");
        gdefssql_c_lang_param(&c->q, k);
        kw(c, " AS ");
        type_name(c, GDEFSSQL_COL_TEXT);
        kw(c, ")");
        collation(c);
      }
      kw(c, " ELSE ");
      col(c, s->e, "srclang");
      for (k = 0; k < f->nlang; k++) {
        kw(c, " END");
      }
      return;
    }
    kw(c, "COALESCE(");
    for (k = 0; k < f->nlang; k++) {
      read_row(c, f, in, t, k, mode);
      kw(c, ", ");
    }
    if (on_item) {
      col(c, item, name);
    } else {
      read_row(c, f, in, t, SIZE_MAX, mode);
    }
    kw(c, ")");
    return;
  }
  if (mode == READ_LANGUAGE) {
    if (f->trans) {
      col(c, s->e, "srclang");
      return;
    }
    if (!f->localized) {
      null_as(c, GDEFSSQL_COL_TEXT);
      return;
    }
  }
  if (on_item) {
    col(c, item, name);
    return;
  }
  read_row(c, f, in, t, SIZE_MAX, mode);
}

/* Whether a condition of @p t covers field @p at. */
static int covers(const GDEFSTOR_Type * type, const GDEFSTOR_NestedTarget * t,
    size_t at) {
  size_t i;
  for (i = 0; i < t->condition_count; i++) {
    size_t cf = 0;
    size_t up = at;
    GDEFSTOR_FieldInfo f;
    if (gdefstor_type_find(type, t->conditions[i].field,
            t->conditions[i].field_len, &cf) != GDEFSTOR_OK) {
      continue;
    }
    for (;;) {
      if (up == cf) {
        return 1;
      }
      if (!field_info(type, up, &f) || f.parent == GDEFSTOR_TYPE_ROOT) {
        break;
      }
      up = f.parent;
    }
  }
  return 0;
}

/* The conditions of target @p t that cover field @p at, each AND the next.
 * @p s names its entity and state tables. */
static void conditions(Nc * c, const Scope * s,
    const GDEFSTOR_NestedTarget * t, size_t at) {
  size_t i;
  int n = 0;
  for (i = 0; i < t->condition_count; i++) {
    GDEFSTOR_NestedTarget one = *t;
    one.conditions = &t->conditions[i];
    one.condition_count = 1;
    if (!covers(s->type, &one, at)) {
      continue;
    }
    kw(c, n++ == 0 ? "(" : " AND (");
    predicate(c, t->conditions[i].when, s, NULL, 0);
    kw(c, ")");
  }
}

/* AND the conditions of target @p t on field @p at, asked of the entity of
 * @p s, whose state table is not joined here. Writes nothing when there are
 * none. */
static void and_visible(Nc * c, const Scope * s,
    const GDEFSTOR_NestedTarget * t, size_t at) {
  Scope here = *s;
  char table[GDEFSSQL_NAME_CAP];
  if (!covers(s->type, t, at)) {
    return;
  }
  gdefssql_c_next_alias(&c->q, here.n);
  gdefssql_name_table(table, here.tno, GDEFSSQL_ROLE_NOW, 0);
  kw(c, " AND EXISTS (SELECT NULL FROM ");
  gdefssql_sb_table(c->q.sb, table);
  kw(c, " ");
  ident(c, here.n);
  kw(c, " WHERE ");
  col(c, here.n, "rid");
  kw(c, " = ");
  col(c, here.e, "rid");
  kw(c, " AND ");
  conditions(c, &here, t, at);
  gdefssql_c_exists_close(&c->q);
}

/* Whether the field @p path exists for target @p k of instance @p in: its
 * number and source. An item reads its own fields and those under it, not the
 * record's. */
static int source_at(Nc * c, const Inst * in, size_t k, const char * path,
    size_t len, size_t * at, Src * src) {
  GDEFSTOR_FieldInfo f;
  if (!live(in, k) ||
      !find_field(c, in->node, in->s[k].type, path, len, at, &f)) {
    return 0;
  }
  memset(src, 0, sizeof *src);
  gdefssql_c_field_source(&c->q, &in->s[k], *at, &f, c->nq->language_count,
      src);
  if (in->item[k][0] != '\0') {
    uint32_t g = src->grp;
    while (g != in->group[k] && g != 0) {
      g = group_above(in->s[k].type, g);
    }
    if (g != in->group[k]) {
      return 0;
    }
  }
  return 1;
}

/* The field @p path of instance @p in: over every target that has it, hidden
 * where a condition says. NULL where there is none. */
static void field_of(Nc * c, const Inst * in, const char * path, size_t len,
    int mode, int coltype) {
  size_t have = 0;
  size_t done = 0;
  size_t k;
  for (k = 0; k < MAX_TARGETS; k++) {
    size_t at;
    Src src;
    have += (size_t)source_at(c, in, k, path, len, &at, &src);
  }
  if (have == 0) {
    null_as(c, coltype);
    return;
  }
  if (have > 1) {
    kw(c, "COALESCE(");
  }
  for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
    size_t at;
    Src src;
    int hidden;
    if (!source_at(c, in, k, path, len, &at, &src)) {
      continue;
    }
    kw(c, done++ == 0 ? "" : ", ");
    hidden = covers(in->s[k].type, target(c, in->node, k), at);
    if (hidden) {
      kw(c, "CASE WHEN ");
      conditions(c, &in->s[k], target(c, in->node, k), at);
      kw(c, " THEN ");
    }
    field_value(c, &src, in, k, mode);
    if (hidden) {
      kw(c, " END");
    }
  }
  if (have > 1) {
    kw(c, ")");
  }
}

/* The class of operand @p o at node @p o->node: the field type a value of it
 * has, its scale and whether it is personal. */
static int operand_class(Nc * c, const GDEFSTOR_QueryOperand * o, int * scale,
    int * personal) {
  size_t k;
  *scale = 0;
  *personal = 0;
  switch (o->kind) {
  case GDEFSTOR_QUERY_ENTITY:
    return GDEFSTOR_FIELD_REFERENCE;
  case GDEFSTOR_QUERY_TYPE:
    return GDEFSTOR_FIELD_TEXT;
  case GDEFSTOR_QUERY_META:
    switch (o->meta) {
    case GDEFSTOR_META_PUBLISHED:
    case GDEFSTOR_META_DELETED:
      return GDEFSTOR_FIELD_BOOLEAN;
    case GDEFSTOR_META_CREATED:
      return GDEFSTOR_FIELD_DATETIME;
    case GDEFSTOR_META_REVISION:
      return GDEFSTOR_FIELD_INTEGER;
    case GDEFSTOR_META_CREATOR:
    case GDEFSTOR_META_REVISION_WHO:
      return GDEFSTOR_FIELD_REFERENCE;
    default:
      break;
    }
    break;
  case GDEFSTOR_QUERY_FIELD:
    for (k = 0; k < ntargets(c, o->node); k++) {
      const GDEFSTOR_NestedTarget * t = target(c, o->node, k);
      size_t type = type_at(c, t->type, t->type_len);
      size_t at;
      GDEFSTOR_FieldInfo f;
      if (type != SIZE_MAX &&
          find_field(c, o->node, c->plan->types[type], o->field, o->field_len,
              &at, &f)) {
        *scale = f.scale;
        *personal = (f.flags & GDEFSTOR_FIELD_PERSONAL) != 0;
        return f.type;
      }
    }
    break;
  default:
    break;
  }
  refuse(c, GDEFSTOR_ERR_INVALID);
  return GDEFSTOR_FIELD_TEXT;
}

/* The newest revision's author of @p s, none for the system's. */
static void revision_who(Nc * c, const Scope * s) {
  char a[GDEFSSQL_NAME_CAP];
  char t[GDEFSSQL_NAME_CAP];
  gdefssql_c_next_alias(&c->q, a);
  gdefssql_name_table(t, s->tno, GDEFSSQL_ROLE_REVISION, 0);
  kw(c, "(SELECT NULLIF(");
  col(c, a, "who");
  kw(c, ", ");
  empty_text(c);
  kw(c, ") FROM ");
  gdefssql_sb_table(c->q.sb, t);
  kw(c, " ");
  ident(c, a);
  kw(c, " WHERE ");
  col(c, a, "rid");
  kw(c, " = ");
  col(c, s->e, "rid");
  kw(c, " AND ");
  col(c, a, "rev");
  kw(c, " = ");
  col(c, s->e, "rev");
  kw(c, ")");
}

/* The value of operand @p o at instance @p in: NULL where there is none. */
static void operand_value(Nc * c, const Inst * in,
    const GDEFSTOR_QueryOperand * o, int folded) {
  size_t k;
  size_t n = live_count(in);
  size_t done = 0;
  if (failed(c)) {
    return;
  }
  if (n == 0 && o->kind != GDEFSTOR_QUERY_FIELD) {
    /* A list no target in hand has: no instance, a value of the class. */
    int scale;
    int personal;
    int type = operand_class(c, o, &scale, &personal);
    null_as(c, gdefssql_value_coltype(type, personal));
    return;
  }
  switch (o->kind) {
  case GDEFSTOR_QUERY_FIELD: {
    int scale;
    int personal;
    int type = operand_class(c, o, &scale, &personal);
    field_of(c, in, o->field, o->field_len,
        folded ? READ_FOLDED : READ_VALUE,
        gdefssql_value_coltype(type, personal));
    return;
  }
  case GDEFSTOR_QUERY_ENTITY:
    entity_column(c, in, "pid");
    return;
  case GDEFSTOR_QUERY_TYPE:
    kw(c, "CASE");
    for (k = 0; k < MAX_TARGETS; k++) {
      const GDEFSTOR_NestedTarget * t;
      if (!live(in, k)) {
        continue;
      }
      t = target(c, in->node, k);
      kw(c, " WHEN ");
      col(c, in->s[k].e, "rid");
      kw(c, " IS NOT NULL THEN CAST(");
      if (folded) {
        gdefssql_sb_folded(c->q.sb, t->type, t->type_len);
      } else {
        gdefssql_sb_text(c->q.sb, t->type, t->type_len);
      }
      kw(c, " AS ");
      type_name(c, GDEFSSQL_COL_TEXT);
      kw(c, ")");
      collation(c);
    }
    kw(c, " END");
    return;
  case GDEFSTOR_QUERY_META:
    switch (o->meta) {
    case GDEFSTOR_META_CREATOR:
      entity_column(c, in, "creator");
      return;
    case GDEFSTOR_META_CREATED:
      entity_column(c, in, "created");
      return;
    case GDEFSTOR_META_REVISION:
      entity_column(c, in, "rev");
      return;
    case GDEFSTOR_META_PUBLISHED:
    case GDEFSTOR_META_DELETED:
    case GDEFSTOR_META_REVISION_WHO:
      if (n > 1) {
        kw(c, "COALESCE(");
      }
      for (k = 0; k < MAX_TARGETS; k++) {
        if (!live(in, k)) {
          continue;
        }
        kw(c, done++ == 0 ? "" : ", ");
        if (o->meta == GDEFSTOR_META_REVISION_WHO) {
          revision_who(c, &in->s[k]);
        } else {
          col(c, in->s[k].n,
              o->meta == GDEFSTOR_META_PUBLISHED ? "pub" : "del");
        }
      }
      if (n > 1) {
        kw(c, ")");
      }
      return;
    default:
      break;
    }
    break;
  default:
    break;
  }
  refuse(c, GDEFSTOR_ERR_INVALID);
}

/* ---- which records and items a node has ----------------------------------- */

static void single_exists(Nc * c, const Inst * from, size_t node);

/* AND every required single child of instance @p in is there. */
static void required_singles(Nc * c, const Inst * in) {
  size_t i;
  for (i = in->node + 1; i < c->nq->node_count && !failed(c); i++) {
    const GDEFSTOR_NestedNode * n = &c->nq->nodes[i];
    if (n->parent == in->node && n->required && !is_list(c, i)) {
      kw(c, " AND ");
      single_exists(c, in, i);
    }
  }
}

static int requires_more(const Nc * c, size_t node) {
  size_t i;
  if (c->nq->nodes[node].require != NULL) {
    return 1;
  }
  for (i = node + 1; i < c->nq->node_count; i++) {
    if (c->nq->nodes[i].parent == node && c->nq->nodes[i].required &&
        !is_list(c, i)) {
      return 1;
    }
  }
  return 0;
}

/* Whether @p n can hold only for a record with a value that matches: a
 * comparison of a field with constants that no record without one passes. */
static int narrows(const GDEFSTOR_QueryNode * n) {
  switch (n->op) {
  case GDEFSTOR_QUERY_EQ:
  case GDEFSTOR_QUERY_IN:
  case GDEFSTOR_QUERY_LT:
  case GDEFSTOR_QUERY_LE:
  case GDEFSTOR_QUERY_GT:
  case GDEFSTOR_QUERY_GE:
    /* A text predicate compares folded text through a function no index
     * answers, so it stays as it is. */
    return n->child_count == 0 && n->left.kind == GDEFSTOR_QUERY_FIELD &&
           n->right.kind == GDEFSTOR_QUERY_VALUES && n->left.flags == 0 &&
           n->right.flags == 0;
  default:
    return 0;
  }
}

/* Writes, for each top-level AND conjunct of @p n that compares the record's
 * own copied root field with constants, read from the copy or from the shared
 * rows, the set the field's index gives: `AND e.rid IN (...)`. The conjunct
 * itself, with the field's conditions, is compiled where it stands: this only
 * narrows what it is asked of. */
static void seeks(Nc * c, const Inst * in, size_t k,
    const GDEFSTOR_QueryNode * n, size_t depth) {
  size_t i;
  size_t at = 0;
  Src src;
  if (n == NULL || failed(c) || depth > GDEFSTOR_QUERY_MAX_DEPTH) {
    return;
  }
  if (n->op == GDEFSTOR_QUERY_AND) {
    for (i = 0; n->children != NULL && i < n->child_count; i++) {
      seeks(c, in, k, n->children[i], depth + 1);
    }
    return;
  }
  if (!narrows(n) || n->left.node != in->node) {
    return;
  }
  c->q.reads_copies = 1;
  if (source_at(c, in, k, n->left.field, n->left.field_len, &at, &src) &&
      src.copied && src.grp == 0 && !src.multiple &&
      (src.nlang == 0 || gdefssql_c_saved_copy(&c->q, &src) != NULL)) {
    kw(c, " AND ");
    gdefssql_c_seek(&c->q, n, &in->s[k], &src);
  }
  c->q.reads_copies = 0;
}

/* The record of target @p k of record node @p node at entity alias @p e is
 * one the node has: revised, not deleted, passing `where`, `require` and the
 * required singles. */
static void present(Nc * c, size_t node, size_t k, const char * e) {
  Inst * in = inst_new(c, node);
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  const GDEFSTOR_NestedTarget * t;
  char table[GDEFSSQL_NAME_CAP];
  const size_t tables = c->tables;
  if (in == NULL || failed(c)) {
    return;
  }
  t = &n->targets[k];
  in->live = 1u << k;
  memcpy(in->s[k].e, e, GDEFSSQL_NAME_CAP);
  gdefssql_c_next_alias(&c->q, in->s[k].n);
  col(c, e, "rev");
  kw(c, " > ");
  bind(c, 0);
  kw(c, " AND EXISTS (SELECT NULL FROM ");
  gdefssql_name_table(table, in->s[k].tno, GDEFSSQL_ROLE_NOW, 0);
  gdefssql_sb_table(c->q.sb, table);
  kw(c, " ");
  ident(c, in->s[k].n);
  c->tables = 0;
  joins(c, 1);
  kw(c, " WHERE ");
  col(c, in->s[k].n, "rid");
  kw(c, " = ");
  col(c, e, "rid");
  kw(c, " AND ");
  col(c, in->s[k].n, "del");
  kw(c, " = ");
  bind(c, 0);
  if (t->where != NULL) {
    kw(c, " AND ");
    predicate(c, t->where, &in->s[k], NULL, 1);
  }
  if (n->require != NULL) {
    if (node == 0 && c->narrow) {
      seeks(c, in, k, n->require, 0);
    }
    kw(c, " AND ");
    predicate(c, n->require, NULL, in, 0);
  }
  required_singles(c, in);
  gdefssql_c_exists_close(&c->q);
  c->tables = tables;
}

/* Which rows of a record's group table are the items of list @p node, the
 * table joined as in->item[k]: its holder's, in the language the order shows,
 * hidden where a condition says. */
static void item_of_list(Nc * c, size_t node, const Inst * from,
    const Inst * in, size_t k) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  const GDEFSTOR_NestedTarget * t = target(c, node, k);
  const char * row = in->item[k];
  GDEFSTOR_FieldInfo f;
  size_t at = 0;
  Src src;
  const Scope * owner = &from->s[k];
  if (gdefstor_type_find(owner->type, n->field, n->field_len, &at) !=
          GDEFSTOR_OK ||
      !field_info(owner->type, at, &f)) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  memset(&src, 0, sizeof src);
  gdefssql_c_field_source(&c->q, owner, at, &f, c->nq->language_count, &src);
  /* The rows are the list's own items, whatever kind of list it is. */
  src.grp = f.group;
  src.items_of = at;
  src.trans = 0;
  col(c, row, "ent");
  kw(c, " = ");
  col(c, owner->e, "rid");
  if (from->item[k][0] != '\0') {
    kw(c, " AND ");
    under_item(c, owner, row, f.group, from->item[k], from->group[k]);
    if (from->localized[k]) {
      kw(c, " AND ");
      col(c, row, "lang");
      kw(c, " = ");
      col(c, from->item[k], "lang");
    }
  }
  kw(c, " AND ");
  if (!src.localized) {
    col(c, row, "lang");
    kw(c, " = ");
    empty_text(c);
  } else {
    /* The row is one of the chosen list's: found again with the climb the
     * choice asks of it. */
    Item it;
    char table[GDEFSSQL_NAME_CAP];
    memset(&it, 0, sizeof it);
    gdefssql_c_next_alias(&c->q, it.a);
    memcpy(it.top, it.a, sizeof it.top);
    gdefssql_name_table(table, owner->tno, GDEFSSQL_ROLE_CURRENT, f.group);
    kw(c, "EXISTS (SELECT NULL FROM ");
    gdefssql_sb_table(c->q.sb, table);
    kw(c, " ");
    ident(c, it.a);
    gdefssql_c_item_joins(&c->q, &src, &it);
    kw(c, " WHERE ");
    col(c, it.a, "ent");
    kw(c, " = ");
    col(c, row, "ent");
    kw(c, " AND ");
    col(c, it.a, "item");
    kw(c, " = ");
    col(c, row, "item");
    kw(c, " AND ");
    col(c, it.a, "lang");
    kw(c, " = ");
    col(c, row, "lang");
    kw(c, " AND ");
    gdefssql_c_in_rows(&c->q, &src, &it);
    gdefssql_c_exists_close(&c->q);
  }
  if (covers(owner->type, t, at)) {
    and_visible(c, owner, t, at);
  }
}

/* What an item instance reads of the items of @p node for target @p k. */
static void item_facts(Nc * c, size_t node, Inst * in, size_t k) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  GDEFSTOR_FieldInfo f;
  size_t at = 0;
  Src src;
  if (gdefstor_type_find(in->s[k].type, n->field, n->field_len, &at) !=
          GDEFSTOR_OK ||
      !field_info(in->s[k].type, at, &f)) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  memset(&src, 0, sizeof src);
  gdefssql_c_field_source(&c->q, &in->s[k], at, &f, c->nq->language_count,
      &src);
  in->group[k] = f.group;
  in->localized[k] = src.localized;
}

/* AND the require and required singles of ITEMS instance @p in. */
static void item_complete(Nc * c, Inst * in) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[in->node];
  if (n->require != NULL) {
    kw(c, " AND ");
    predicate(c, n->require, NULL, in, 0);
  }
  required_singles(c, in);
}

/* Record field @p f can be sought by its value: one column of a shared row. */
static int seekable(const Src * f) {
  return !f->trans && !f->localized;
}

/* A MATCH's records of target @p k whose field equals the creator of @p from,
 * present and not hidden: `FROM ... WHERE ...`, the entity at alias @p e. 0,
 * and nothing written, when the type has no such field. */
static int match_records(Nc * c, const Inst * from, size_t node, size_t k,
    const char * e) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  const GDEFSTOR_NestedTarget * t = &n->targets[k];
  Inst * in = inst_new(c, node);
  char table[GDEFSSQL_NAME_CAP];
  size_t at = 0;
  Src src;
  if (in == NULL || failed(c)) {
    return 0;
  }
  in->live = 1u << k;
  memcpy(in->s[k].e, e, GDEFSSQL_NAME_CAP);
  if (!source_at(c, in, k, n->field, n->field_len, &at, &src)) {
    return 0;
  }
  if (seekable(&src)) {
    char a[GDEFSSQL_NAME_CAP];
    char name[GDEFSSQL_NAME_CAP];
    Join j;
    gdefssql_c_next_alias(&c->q, a);
    gdefssql_name_table(table, in->s[k].tno, GDEFSSQL_ROLE_CURRENT, src.grp);
    kw(c, " FROM ");
    gdefssql_sb_table(c->q.sb, table);
    kw(c, " ");
    ident(c, a);
    joins(c, 1);
    memcpy(j.alias, e, sizeof j.alias);
    gdefssql_name_table(table, in->s[k].tno, GDEFSSQL_ROLE_ENTITY, 0);
    join_open(c, 0, table, &j);
    col(c, e, "rid");
    kw(c, " = ");
    col(c, a, "ent");
    join_close(c, &j);
    kw(c, " WHERE ");
    gdefssql_name_column(name, src.col, GDEFSSQL_COLUMN_VALUE);
    col(c, a, name);
    kw(c, " = ");
    entity_column(c, from, "creator");
    kw(c, " AND ");
    col(c, a, "lang");
    kw(c, " = ");
    empty_text(c);
    and_visible(c, &in->s[k], t, at);
  } else {
    gdefssql_name_table(table, in->s[k].tno, GDEFSSQL_ROLE_ENTITY, 0);
    kw(c, " FROM ");
    gdefssql_sb_table(c->q.sb, table);
    kw(c, " ");
    ident(c, e);
    joins(c, 1);
    kw(c, " WHERE ");
    field_value(c, &src, in, k, READ_VALUE);
    kw(c, " = ");
    entity_column(c, from, "creator");
    and_visible(c, &in->s[k], t, at);
  }
  kw(c, " AND ");
  present(c, node, k, e);
  return 1;
}

/* The record single node @p node reaches from @p from, for target @p k at
 * entity alias @p e: the condition on that entity. */
static void single_match(Nc * c, const Inst * from, size_t node, size_t k,
    const char * e) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  size_t j;
  if (n->kind == GDEFSTOR_NESTED_FOLLOW) {
    col(c, e, "pid");
    kw(c, " = ");
    field_of(c, from, n->field, n->field_len, READ_VALUE,
        GDEFSSQL_COL_REFERENCE);
    kw(c, " AND ");
    present(c, node, k, e);
    return;
  }
  /* MATCH: a creator that is not the system or empty, and the lowest row of
   * the records present, over every target. */
  entity_column(c, from, "creator");
  kw(c, " <> ");
  empty_text(c);
  for (j = 0; j < n->target_count && !failed(c); j++) {
    char m[GDEFSSQL_NAME_CAP];
    const size_t tables = c->tables;
    Mark at;
    gdefssql_c_next_alias(&c->q, m);
    c->tables = 0;
    at = mark(c);
    if (j == k) {
      kw(c, " AND ");
      col(c, e, "rid");
      kw(c, " = (SELECT ");
      col(c, m, "rid");
    } else {
      kw(c, " AND NOT EXISTS (SELECT NULL");
    }
    if (!match_records(c, from, node, j, m)) {
      /* The type has no such field: none of its records matches. */
      c->q.sb->len = at.len;
      c->q.sb->text[at.len] = '\0';
      c->q.sb->nbinds = at.binds;
      if (j == k) {
        kw(c, " AND ");
        gdefssql_c_truth(&c->q, 0);
      }
    } else if (j == k) {
      kw(c, " ORDER BY ");
      col(c, m, "rid");
      kw(c, " LIMIT ");
      bind(c, 1);
      kw(c, ")");
    } else {
      kw(c, " AND ");
      col(c, m, "rid");
      kw(c, " < ");
      col(c, e, "rid");
      gdefssql_c_exists_close(&c->q);
    }
    c->tables = tables;
  }
}

/* EXISTS the record single node @p node reaches from @p from. */
static void single_exists(Nc * c, const Inst * from, size_t node) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  Inst * in = inst_new(c, node);
  size_t k;
  if (in == NULL || failed(c)) {
    return;
  }
  kw(c, "(");
  for (k = 0; k < n->target_count && !failed(c); k++) {
    char t[GDEFSSQL_NAME_CAP];
    char e[GDEFSSQL_NAME_CAP];
    const size_t tables = c->tables;
    gdefssql_c_next_alias(&c->q, e);
    gdefssql_name_table(t, in->s[k].tno, GDEFSSQL_ROLE_ENTITY, 0);
    kw(c, k == 0 ? "" : " OR ");
    kw(c, "EXISTS (SELECT NULL FROM ");
    gdefssql_sb_table(c->q.sb, t);
    kw(c, " ");
    ident(c, e);
    c->tables = 0;
    joins(c, 1);
    kw(c, " WHERE ");
    single_match(c, from, node, k, e);
    gdefssql_c_exists_close(&c->q);
    c->tables = tables;
  }
  kw(c, ")");
}

/* The single node's record joined under @p from: a missing one is a row with
 * every column NULL. */
static Inst * join_single(Nc * c, const Inst * from, size_t node) {
  Inst * in = inst_new(c, node);
  size_t k;
  if (in == NULL || failed(c)) {
    return in;
  }
  for (k = 0; k < ntargets(c, node) && !failed(c); k++) {
    Join j;
    join_entity(c, in, k, 1, &j);
    single_match(c, from, node, k, j.alias);
    join_close(c, &j);
  }
  join_states(c, in);
  return in;
}

/* A LINK's rows from the parent: the row type's root table driven by the near
 * column, then its entity and state, live, passing `link_where`. Gives the
 * alias and column the far end is read from. */
static void link_rows(Nc * c, const Inst * from, size_t node,
    char out_alias[GDEFSSQL_NAME_CAP], char far[GDEFSSQL_NAME_CAP]) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  size_t type = type_at(c, n->link_type, n->link_type_len);
  Scope row;
  Src near_src;
  Src far_src;
  GDEFSTOR_FieldInfo f;
  size_t at = 0;
  char a[GDEFSSQL_NAME_CAP];
  char name[GDEFSSQL_NAME_CAP];
  char t[GDEFSSQL_NAME_CAP];
  Join j;
  if (type == SIZE_MAX) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  memset(&row, 0, sizeof row);
  row.type = c->plan->types[type];
  row.tno = c->tnos[type];
  row.use = c->copies != NULL ? &c->copies[type] : NULL;
  memset(&near_src, 0, sizeof near_src);
  memset(&far_src, 0, sizeof far_src);
  if (gdefstor_type_find(row.type, n->near_field, n->near_field_len, &at) !=
          GDEFSTOR_OK ||
      !field_info(row.type, at, &f)) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  gdefssql_c_field_source(&c->q, &row, at, &f, 0, &near_src);
  if (gdefstor_type_find(row.type, n->far_field, n->far_field_len, &at) !=
          GDEFSTOR_OK ||
      !field_info(row.type, at, &f)) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  gdefssql_c_field_source(&c->q, &row, at, &f, 0, &far_src);
  gdefssql_c_next_alias(&c->q, a);
  gdefssql_c_next_alias(&c->q, row.e);
  gdefssql_c_next_alias(&c->q, row.n);
  gdefssql_name_column(name, near_src.col, GDEFSSQL_COLUMN_VALUE);
  gdefssql_name_table(t, row.tno, GDEFSSQL_ROLE_CURRENT, near_src.grp);
  memcpy(j.alias, a, sizeof j.alias);
  join_open(c, 0, t, &j);
  col(c, a, name);
  kw(c, " = ");
  entity_column(c, from, "pid");
  kw(c, " AND ");
  col(c, a, "lang");
  kw(c, " = ");
  empty_text(c);
  join_close(c, &j);
  gdefssql_name_table(t, row.tno, GDEFSSQL_ROLE_ENTITY, 0);
  memcpy(j.alias, row.e, sizeof j.alias);
  join_open(c, 0, t, &j);
  col(c, row.e, "rid");
  kw(c, " = ");
  col(c, a, "ent");
  kw(c, " AND ");
  col(c, row.e, "rev");
  kw(c, " > ");
  bind(c, 0);
  join_close(c, &j);
  gdefssql_name_table(t, row.tno, GDEFSSQL_ROLE_NOW, 0);
  memcpy(j.alias, row.n, sizeof j.alias);
  join_open(c, 0, t, &j);
  col(c, row.n, "rid");
  kw(c, " = ");
  col(c, row.e, "rid");
  kw(c, " AND ");
  col(c, row.n, "del");
  kw(c, " = ");
  bind(c, 0);
  if (n->link_where != NULL) {
    /* Behind a CASE: what drives the rows is the near column, not a
     * predicate every row of the relation name satisfies. */
    kw(c, " AND CASE WHEN ");
    predicate(c, n->link_where, &row, NULL, 1);
    kw(c, " THEN (NULL IS NULL) ELSE (NULL IS NOT NULL) END");
  }
  join_close(c, &j);
  gdefssql_name_column(far, far_src.col, GDEFSSQL_COLUMN_VALUE);
  if (far_src.grp == near_src.grp) {
    memcpy(out_alias, a, GDEFSSQL_NAME_CAP);
    return;
  }
  /* The far end is in another single group of the row. */
  gdefssql_c_next_alias(&c->q, out_alias);
  gdefssql_name_table(t, row.tno, GDEFSSQL_ROLE_CURRENT, far_src.grp);
  memcpy(j.alias, out_alias, sizeof j.alias);
  join_open(c, 0, t, &j);
  col(c, out_alias, "ent");
  kw(c, " = ");
  col(c, a, "ent");
  kw(c, " AND ");
  col(c, out_alias, "lang");
  kw(c, " = ");
  empty_text(c);
  join_close(c, &j);
}

/* The field a REVERSE asks of target @p k, or 0 if the type has none. */
static int reverse_field(Nc * c, size_t node, const Inst * in, size_t k,
    size_t * at, Src * src) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  GDEFSTOR_FieldInfo f;
  if (!find_field(c, node, in->s[k].type, n->field, n->field_len, at, &f)) {
    return 0;
  }
  memset(src, 0, sizeof *src);
  gdefssql_c_field_source(&c->q, &in->s[k], *at, &f, c->nq->language_count,
      src);
  return 1;
}

/* Whether the entity of @p in's target @p k holds the id of @p from in an item
 * shown of the field. */
static void reverse_holds(Nc * c, const Inst * from, size_t node,
    const Inst * in, size_t k) {
  const Scope * s = &in->s[k];
  size_t at = 0;
  Src src;
  Item it;
  char t[GDEFSSQL_NAME_CAP];
  if (!reverse_field(c, node, in, k, &at, &src)) {
    gdefssql_c_truth(&c->q, 0);
    return;
  }
  /* One column of the shared root row is read as it stands. */
  if (!src.multiple && src.grp == 0 && !src.localized) {
    field_value(c, &src, in, k, READ_VALUE);
    kw(c, " = ");
    entity_column(c, from, "pid");
    return;
  }
  /* Anything else has rows: any item of the list shown, the chosen
   * language's where it is per-language, under any item above it. */
  memset(&it, 0, sizeof it);
  gdefssql_c_next_alias(&c->q, it.a);
  memcpy(it.top, it.a, sizeof it.top);
  gdefssql_name_table(t, s->tno, GDEFSSQL_ROLE_CURRENT, src.grp);
  kw(c, "EXISTS (SELECT NULL FROM ");
  gdefssql_sb_table(c->q.sb, t);
  kw(c, " ");
  ident(c, it.a);
  gdefssql_c_item_joins(&c->q, &src, &it);
  kw(c, " WHERE ");
  col(c, it.a, "ent");
  kw(c, " = ");
  col(c, s->e, "rid");
  kw(c, " AND ");
  gdefssql_c_in_rows(&c->q, &src, &it);
  kw(c, " AND ");
  gdefssql_c_value_of(&c->q, &src, &it);
  kw(c, " = ");
  entity_column(c, from, "pid");
  gdefssql_c_exists_close(&c->q);
}

/* AND the entity at alias @p in->s[k].e is a record of REVERSE node @p node
 * that holds the parent: present, visible and holding. */
static void reverse_record(Nc * c, const Inst * from, size_t node,
    const Inst * in, size_t k) {
  size_t at = 0;
  Src src;
  present(c, node, k, in->s[k].e);
  if (reverse_field(c, node, in, k, &at, &src)) {
    and_visible(c, &in->s[k], &c->nq->nodes[node].targets[k], at);
  }
  kw(c, " AND ");
  reverse_holds(c, from, node, in, k);
}

/* AND one of the instance's targets is there. */
static void any_target(Nc * c, const Inst * in) {
  char x[GDEFSSQL_NAME_CAP];
  size_t k;
  size_t done = 0;
  int items = c->nq->nodes[in->node].kind == GDEFSTOR_NESTED_ITEMS;
  filter_open(c, x);
  kw(c, "(");
  for (k = 0; k < MAX_TARGETS; k++) {
    if (!live(in, k)) {
      continue;
    }
    kw(c, done++ == 0 ? "" : " OR ");
    col(c, items ? in->item[k] : in->s[k].e, items ? "item" : "rid");
    kw(c, " IS NOT NULL");
  }
  if (done == 0) {
    gdefssql_c_truth(&c->q, 0);
  }
  kw(c, ")");
  filter_close(c, x);
}

/* The items of list node @p node under @p from, joined: one row for each. */
static Inst * join_items(Nc * c, const Inst * from, size_t node) {
  Inst * in = inst_new(c, node);
  size_t k;
  size_t have;
  if (in == NULL || failed(c)) {
    return in;
  }
  memcpy(in->s, from->s, sizeof in->s);
  in->live = 0;
  for (k = 0; k < MAX_TARGETS; k++) {
    if (live(from, k) && has_list(c, node, from->s[k].type)) {
      in->live |= 1u << k;
    }
  }
  have = live_count(in);
  for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
    char t[GDEFSSQL_NAME_CAP];
    Join j;
    if (!live(in, k)) {
      continue;
    }
    item_facts(c, node, in, k);
    gdefssql_c_next_alias(&c->q, in->item[k]);
    memcpy(j.alias, in->item[k], sizeof j.alias);
    gdefssql_name_table(t, in->s[k].tno, GDEFSSQL_ROLE_CURRENT, in->group[k]);
    join_open(c, have > 1, t, &j);
    item_of_list(c, node, from, in, k);
    join_close(c, &j);
  }
  if (have != 1) {
    any_target(c, in);
  }
  if (have > 0 && requires_more(c, node)) {
    char x[GDEFSSQL_NAME_CAP];
    filter_open(c, x);
    kw(c, "(NULL IS NULL)");
    item_complete(c, in);
    filter_close(c, x);
  }
  return in;
}

/* The records of a REVERSE or LINK under @p from, joined: one row for each
 * (more, for a record several items or rows link). @p only is the one target
 * to read, or SIZE_MAX for all. */
static Inst * join_linked(Nc * c, const Inst * from, size_t node,
    size_t only) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  Inst * in = inst_new(c, node);
  size_t k;
  size_t count;
  if (in == NULL || failed(c)) {
    return in;
  }
  if (only != SIZE_MAX) {
    in->live = 1u << only;
  }
  count = live_count(in);
  if (n->kind == GDEFSTOR_NESTED_LINK && n->link_type == NULL) {
    /* No rows: no instance. */
    for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
      Join j;
      if (live(in, k)) {
        join_entity(c, in, k, 0, &j);
        gdefssql_c_truth(&c->q, 0);
        join_close(c, &j);
      }
    }
  } else if (n->kind == GDEFSTOR_NESTED_LINK) {
    char row[GDEFSSQL_NAME_CAP];
    char far[GDEFSSQL_NAME_CAP];
    link_rows(c, from, node, row, far);
    for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
      Join j;
      if (!live(in, k)) {
        continue;
      }
      join_entity(c, in, k, count > 1, &j);
      col(c, j.alias, "pid");
      kw(c, " = ");
      col(c, row, far);
      kw(c, " AND ");
      present(c, node, k, j.alias);
      join_close(c, &j);
    }
    if (count > 1) {
      any_target(c, in);
    }
  } else if (count == 1) {
    size_t at = 0;
    Src src;
    Join j;
    for (k = 0; k < MAX_TARGETS && !live(in, k); k++) {
    }
    if (!reverse_field(c, node, in, k, &at, &src)) {
      join_entity(c, in, k, 0, &j);
      gdefssql_c_truth(&c->q, 0);
      join_close(c, &j);
    } else if (seekable(&src)) {
      /* The field's rows that hold the parent drive. */
      char a[GDEFSSQL_NAME_CAP];
      char t[GDEFSSQL_NAME_CAP];
      char name[GDEFSSQL_NAME_CAP];
      Join ja;
      gdefssql_c_next_alias(&c->q, a);
      memcpy(ja.alias, a, sizeof ja.alias);
      gdefssql_name_table(t, in->s[k].tno, GDEFSSQL_ROLE_CURRENT, src.grp);
      gdefssql_name_column(name, src.col, GDEFSSQL_COLUMN_VALUE);
      join_open(c, 0, t, &ja);
      col(c, a, name);
      kw(c, " = ");
      entity_column(c, from, "pid");
      kw(c, " AND ");
      col(c, a, "lang");
      kw(c, " = ");
      empty_text(c);
      join_close(c, &ja);
      join_entity(c, in, k, 0, &j);
      col(c, j.alias, "rid");
      kw(c, " = ");
      col(c, a, "ent");
      kw(c, " AND ");
      present(c, node, k, j.alias);
      and_visible(c, &in->s[k], &n->targets[k], at);
      join_close(c, &j);
    } else {
      join_entity(c, in, k, 0, &j);
      reverse_record(c, from, node, in, k);
      join_close(c, &j);
    }
  } else {
    /* Each type's records are its own: one row for each entity that any of
     * them finds, then each type's join. */
    char d[GDEFSSQL_NAME_CAP];
    Join j;
    gdefssql_c_next_alias(&c->q, d);
    memcpy(j.alias, d, sizeof j.alias);
    join_open(c, 0, "dss_entity", &j);
    kw(c, "(NULL IS NOT NULL)");
    for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
      Inst * found;
      char t[GDEFSSQL_NAME_CAP];
      const size_t tables = c->tables;
      if (!live(in, k)) {
        continue;
      }
      found = inst_new(c, node);
      if (found == NULL) {
        break;
      }
      found->live = 1u << k;
      gdefssql_c_next_alias(&c->q, found->s[k].e);
      gdefssql_name_table(t, found->s[k].tno, GDEFSSQL_ROLE_ENTITY, 0);
      c->tables = 0;
      kw(c, " OR ");
      col(c, d, "rid");
      kw(c, " IN (SELECT ");
      col(c, found->s[k].e, "rid");
      kw(c, " FROM ");
      gdefssql_sb_table(c->q.sb, t);
      kw(c, " ");
      ident(c, found->s[k].e);
      joins(c, 1);
      kw(c, " WHERE ");
      reverse_holds(c, from, node, found, k);
      kw(c, ")");
      c->tables = tables;
    }
    join_close(c, &j);
    for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
      Join e;
      if (!live(in, k)) {
        continue;
      }
      join_entity(c, in, k, 1, &e);
      col(c, e.alias, "rid");
      kw(c, " = ");
      col(c, d, "rid");
      kw(c, " AND ");
      reverse_record(c, from, node, in, k);
      join_close(c, &e);
    }
    any_target(c, in);
  }
  join_states(c, in);
  return in;
}

/* ---- path predicates ------------------------------------------------------ */

/* The one-row source a chain of instances starts from. */
static void one_row(Nc * c) {
  char x[GDEFSSQL_NAME_CAP];
  gdefssql_c_next_alias(&c->q, x);
  kw(c, "(SELECT ");
  int_column(c, 1);
  as_name(c, "one");
  kw(c, ") ");
  ident(c, x);
  joins(c, 1);
}

/* Every instance of @p node reached from @p scope, joined to the FROM list
 * (which holds @p scope already): single nodes keep a row for a missing
 * record, lists give a row for each member. */
static const Inst * reach(Nc * c, const Inst * scope, size_t node) {
  const Inst * above;
  if (node == scope->node || node == 0 || failed(c)) {
    return scope;
  }
  above = reach(c, scope, c->nq->nodes[node].parent);
  if (above == NULL || failed(c)) {
    return above;
  }
  switch (c->nq->nodes[node].kind) {
  case GDEFSTOR_NESTED_ITEMS:
    return join_items(c, above, node);
  case GDEFSTOR_NESTED_FOLLOW:
  case GDEFSTOR_NESTED_MATCH:
    return join_single(c, above, node);
  default:
    return join_linked(c, above, node, SIZE_MAX);
  }
}

static void path_resolve(Qc * q, const GDEFSTOR_QueryOperand * o, Src * out) {
  Nc * c = nc_of(q);
  int scale = 0;
  int personal = 0;
  memset(out, 0, sizeof *out);
  out->kind = SRC_PATH;
  out->operand = o;
  if ((o->flags & ~(GDEFSTOR_QUERY_OUTER | GDEFSTOR_QUERY_EMPTY_IF_NONE |
           GDEFSTOR_QUERY_AS_TEXT)) != 0 ||
      o->node >= c->nq->node_count) {
    refuse(c, GDEFSTOR_ERR_UNSUPPORTED);
    return;
  }
  out->type = operand_class(c, o, &scale, &personal);
  out->scale = scale;
  out->empty = (o->flags & GDEFSTOR_QUERY_EMPTY_IF_NONE) != 0;
  if (personal ||
      (out->empty && out->type != GDEFSTOR_FIELD_TEXT &&
          out->type != GDEFSTOR_FIELD_REFERENCE)) {
    refuse(c, GDEFSTOR_ERR_UNSUPPORTED);
  }
  if ((o->flags & GDEFSTOR_QUERY_AS_TEXT) != 0) {
    if (out->type != GDEFSTOR_FIELD_REFERENCE) {
      refuse(c, GDEFSTOR_ERR_UNSUPPORTED);
    }
    out->type = GDEFSTOR_FIELD_TEXT;
  }
}

static void path_from(Qc * q, Src * at) {
  Nc * c = nc_of(q);
  const size_t tables = c->tables;
  Inst * scope = c->scope;
  if (scope == NULL) {
    refuse(c, GDEFSTOR_ERR_INTERNAL);
    return;
  }
  c->tables = 0;
  one_row(c);
  at->at = reach(c, scope, at->operand->node);
  c->tables = tables;
}

static void path_value(Qc * q, const Src * at) {
  Nc * c = nc_of(q);
  const Inst * in = (const Inst *)at->at;
  if (in == NULL) {
    refuse(c, GDEFSTOR_ERR_INTERNAL);
    return;
  }
  if (at->empty) {
    kw(c, "COALESCE(");
  }
  operand_value(c, in, at->operand, at->folded);
  if (at->empty) {
    kw(c, ", ");
    empty_text(c);
    kw(c, ")");
  }
}

static void path_missing(Qc * q, const GDEFSTOR_QueryNode * n) {
  Nc * c = nc_of(q);
  Src at;
  memset(&at, 0, sizeof at);
  at.kind = SRC_SCALAR;
  at.operand = &n->left;
  if (n->left.node >= c->nq->node_count) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  kw(c, "EXISTS (SELECT NULL FROM ");
  path_from(q, &at);
  kw(c, " WHERE ");
  if (at.at != NULL) {
    operand_value(c, (const Inst *)at.at, &n->left, 0);
  }
  kw(c, " IS NULL");
  gdefssql_c_exists_close(q);
}

static void path_blind(Qc * q, const GDEFSTOR_QueryNode * n) {
  Nc * c = nc_of(q);
  Src at;
  const Inst * in;
  size_t k;
  int any = 0;
  if (n->left.node >= c->nq->node_count) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  memset(&at, 0, sizeof at);
  at.kind = SRC_SCALAR;
  at.operand = &n->left;
  kw(c, "EXISTS (SELECT NULL FROM ");
  path_from(q, &at);
  kw(c, " WHERE (");
  in = (const Inst *)at.at;
  for (k = 0; in != NULL && k < MAX_TARGETS && !failed(c); k++) {
    size_t fi = 0;
    GDEFSTOR_FieldInfo f;
    const PathOps * path = q->path;
    if (!live(in, k) ||
        !find_field(c, in->node, in->s[k].type, n->left.field,
            n->left.field_len, &fi, &f)) {
      continue;
    }
    kw(c, any++ == 0 ? "(" : " OR (");
    col(c, in->s[k].e, "rid");
    kw(c, " IS NOT NULL AND ");
    if (covers(in->s[k].type, target(c, in->node, k), fi)) {
      conditions(c, &in->s[k], target(c, in->node, k), fi);
      kw(c, " AND ");
    }
    q->path = NULL;
    gdefssql_c_blind(q, n, &in->s[k],
        in->item[k][0] != '\0' ? in->item[k] : NULL);
    q->path = path;
    kw(c, ")");
  }
  if (!any) {
    gdefssql_c_truth(q, 0);
  }
  kw(c, ")");
  gdefssql_c_exists_close(q);
}

static const PathOps kPath = {path_resolve, path_from, path_value,
    path_missing, path_blind};

/* ---- order ---------------------------------------------------------------- */

/* The sort key @p o of listed instance @p in: its own column, or a correlated
 * read through the single nodes under it. */
static void sort_key(Nc * c, const Inst * in,
    const GDEFSTOR_QueryOperand * o) {
  const size_t tables = c->tables;
  const Inst * at;
  Mark from;
  Mark value;
  if (o->node == in->node) {
    const int held = c->q.reads_copies;
    c->q.reads_copies = 1;
    operand_value(c, in, o, 0);
    c->q.reads_copies = held;
    return;
  }
  if (o->node >= c->nq->node_count) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  kw(c, "(SELECT ");
  c->tables = 0;
  from = mark(c);
  one_row(c);
  at = reach(c, in, o->node);
  value = mark(c);
  if (at != NULL) {
    operand_value(c, at, o, 0);
  }
  kw(c, " FROM ");
  rotate(c, from, value);
  kw(c, ")");
  c->tables = tables;
}

/* The order of key @p i of @p n after its expression: no value first
 * ascending, last descending. */
static void order_of(Nc * c, const GDEFSTOR_NestedNode * n, size_t i) {
  const GDEFSTOR_NestedSort * s = &n->sorts[i];
  const int want_first = !s->descending;
  const int engine_first = c->q.d->nulls_low ? !s->descending : s->descending;
  if (s->descending) {
    kw(c, " DESC");
  }
  if (want_first != engine_first) {
    kw(c, want_first ? " NULLS FIRST" : " NULLS LAST");
  }
}

/* ---- the statement -------------------------------------------------------- */

/* The relation of listed node @p node with lists under it. */
static void list_name(char out[GDEFSSQL_NAME_CAP], size_t node) {
  if (node == 0) {
    memcpy(out, "page", 5);
    return;
  }
  numbered_name(out, "l", node);
}

/* The instance of listed node @p node as a row of its relation @p m: its
 * entities (and item rows) joined from the ids the row carries. */
static Inst * row_instance(Nc * c, size_t node, const char * m) {
  Inst * in = inst_new(c, node);
  size_t k;
  int items = c->nq->nodes[node].kind == GDEFSTOR_NESTED_ITEMS;
  if (in == NULL || failed(c)) {
    return in;
  }
  if (items) {
    for (k = 0; k < MAX_TARGETS; k++) {
      if (live(in, k) && !has_list(c, node, in->s[k].type)) {
        in->live &= ~(1u << k);
      }
    }
  }
  for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
    char r[GDEFSSQL_NAME_CAP];
    Join j;
    if (!live(in, k)) {
      continue;
    }
    numbered_name(r, "r", k + 1);
    join_entity(c, in, k, 1, &j);
    col(c, j.alias, "rid");
    kw(c, " = ");
    col(c, m, r);
    join_close(c, &j);
  }
  join_states(c, in);
  for (k = 0; items && k < MAX_TARGETS && !failed(c); k++) {
    char t[GDEFSSQL_NAME_CAP];
    Join j;
    if (!live(in, k)) {
      continue;
    }
    item_facts(c, node, in, k);
    gdefssql_c_next_alias(&c->q, in->item[k]);
    memcpy(j.alias, in->item[k], sizeof j.alias);
    gdefssql_name_table(t, in->s[k].tno, GDEFSSQL_ROLE_CURRENT, in->group[k]);
    join_open(c, 1, t, &j);
    col(c, j.alias, "ent");
    kw(c, " = ");
    col(c, in->s[k].e, "rid");
    kw(c, " AND ");
    col(c, j.alias, "item");
    kw(c, " = ");
    col(c, m, "item");
    kw(c, " AND ");
    col(c, j.alias, "lang");
    kw(c, " = ");
    col(c, m, "ilang");
    join_close(c, &j);
  }
  return in;
}

/* The members of list @p node for target @p k, before numbering: the parent
 * row's place, the sort keys, the tiebreak and the member's ids. */
static void members(Nc * c, size_t node, size_t k) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  const size_t above = list_above(c, node);
  const size_t depth = depth_of(c, node);
  const int items = n->kind == GDEFSTOR_NESTED_ITEMS;
  char p[GDEFSSQL_NAME_CAP];
  char parent_name[GDEFSSQL_NAME_CAP];
  const Inst * from;
  Inst * in;
  size_t s;
  Mark start;
  Mark list;
  if (failed(c)) {
    return;
  }
  list_name(parent_name, above);
  gdefssql_c_next_alias(&c->q, p);
  c->tables = 0;
  /* The FROM list first, to name the member; then the select list, which goes
   * before it. */
  start = mark(c);
  ident(c, parent_name);
  kw(c, " ");
  ident(c, p);
  joins(c, 1);
  from = row_instance(c, above, p);
  if (from != NULL) {
    from = reach(c, from, n->parent);
  }
  if (failed(c) || from == NULL) {
    return;
  }
  if (items) {
    char t[GDEFSSQL_NAME_CAP];
    Join j;
    in = inst_new(c, node);
    if (in == NULL) {
      return;
    }
    if (!live(from, k)) {
      refuse(c, GDEFSTOR_ERR_INTERNAL);
      return;
    }
    memcpy(in->s, from->s, sizeof in->s);
    in->live = 1u << k;
    item_facts(c, node, in, k);
    gdefssql_c_next_alias(&c->q, in->item[k]);
    memcpy(j.alias, in->item[k], sizeof j.alias);
    gdefssql_name_table(t, in->s[k].tno, GDEFSSQL_ROLE_CURRENT, in->group[k]);
    join_open(c, 0, t, &j);
    item_of_list(c, node, from, in, k);
    join_close(c, &j);
    kw(c, " WHERE (NULL IS NULL)");
    item_complete(c, in);
  } else {
    in = join_linked(c, from, node, k);
    if (in == NULL || failed(c)) {
      return;
    }
    kw(c, " WHERE (NULL IS NULL)");
  }
  if (n->trim != NULL) {
    kw(c, " AND ");
    predicate(c, n->trim, NULL, in, 0);
  }
  list = mark(c);
  /* A record is one member however many rows or items link it. */
  kw(c, items ? "SELECT " : "SELECT DISTINCT ");
  col(c, p, "pos");
  as_name(c, "pos");
  for (s = 1; s < depth; s++) {
    more_numbered(c, p, "i", s);
    as_numbered(c, "i", s);
  }
  for (s = 0; s < n->sort_count; s++) {
    kw(c, ", ");
    sort_key(c, in, &n->sorts[s].key);
    as_numbered(c, "k", s + 1);
  }
  kw(c, ", ");
  if (items) {
    col(c, in->item[k], "ord");
    as_name(c, "ord");
    kw(c, ", ");
    col(c, in->item[k], "item");
    as_name(c, "item");
    kw(c, ", ");
    col(c, in->item[k], "lang");
    as_name(c, "ilang");
  } else {
    col(c, in->s[k].e, "rid");
    as_name(c, "rid");
    kw(c, ", ");
    null_as(c, GDEFSSQL_COL_ID);
    as_name(c, "item");
    kw(c, ", ");
    null_as(c, GDEFSSQL_COL_TEXT);
    as_name(c, "ilang");
  }
  for (s = 0; s < ntargets(c, node); s++) {
    kw(c, ", ");
    if (s == k) {
      col(c, in->s[k].e, "rid");
    } else {
      null_as(c, GDEFSSQL_COL_ID);
    }
    as_numbered(c, "r", s + 1);
  }
  kw(c, " FROM ");
  rotate(c, start, list);
}

/* The place of a list's parent row, from relation @p alias. */
static void partition(Nc * c, const char * alias, size_t depth) {
  size_t s;
  col(c, alias, "pos");
  for (s = 1; s < depth; s++) {
    more_numbered(c, alias, "i", s);
  }
}

/* A list's members numbered and counted by parent row, the cap applied:
 * columns pos, i1 ... its own, total, item, ilang, r1 ... */
static void numbered(Nc * c, size_t node) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[node];
  const size_t depth = depth_of(c, node);
  const size_t nt = ntargets(c, node);
  const int items = n->kind == GDEFSTOR_NESTED_ITEMS;
  char w[GDEFSSQL_NAME_CAP];
  char u[GDEFSSQL_NAME_CAP];
  char own[GDEFSSQL_NAME_CAP];
  size_t s;
  size_t k;
  int arms = 0;
  gdefssql_c_next_alias(&c->q, w);
  gdefssql_c_next_alias(&c->q, u);
  numbered_name(own, "i", depth);
  kw(c, "SELECT ");
  col(c, w, "pos");
  for (s = 1; s <= depth; s++) {
    more_numbered(c, w, "i", s);
  }
  kw(c, ", ");
  col(c, w, "total");
  kw(c, ", ");
  col(c, w, "item");
  kw(c, ", ");
  col(c, w, "ilang");
  for (k = 0; k < nt; k++) {
    more_numbered(c, w, "r", k + 1);
  }
  kw(c, " FROM (SELECT ");
  partition(c, u, depth);
  kw(c, ", ROW_NUMBER() OVER (PARTITION BY ");
  partition(c, u, depth);
  kw(c, " ORDER BY ");
  for (s = 0; s < n->sort_count; s++) {
    char name[GDEFSSQL_NAME_CAP];
    numbered_name(name, "k", s + 1);
    col(c, u, name);
    order_of(c, n, s);
    kw(c, ", ");
  }
  if (items) {
    col(c, u, "ord");
    kw(c, ", ");
    col(c, u, "item");
  } else {
    col(c, u, "rid");
  }
  kw(c, ")");
  as_name(c, own);
  kw(c, ", COUNT(*) OVER (PARTITION BY ");
  partition(c, u, depth);
  kw(c, ")");
  as_name(c, "total");
  kw(c, ", ");
  col(c, u, "item");
  kw(c, ", ");
  col(c, u, "ilang");
  for (k = 0; k < nt; k++) {
    more_numbered(c, u, "r", k + 1);
  }
  kw(c, " FROM (");
  for (k = 0; k < nt && !failed(c); k++) {
    /* A target whose type has no such list has no members of it. */
    if (items) {
      const GDEFSTOR_NestedTarget * t = target(c, node, k);
      size_t type = type_at(c, t->type, t->type_len);
      if (type == SIZE_MAX || !has_list(c, node, c->plan->types[type])) {
        continue;
      }
    }
    kw(c, arms++ == 0 ? "" : " UNION ALL ");
    members(c, node, k);
  }
  if (arms == 0) {
    refuse(c, GDEFSTOR_ERR_INVALID);
  }
  kw(c, ") ");
  ident(c, u);
  kw(c, ") ");
  ident(c, w);
  kw(c, " WHERE ");
  col(c, w, own);
  kw(c, " <= ");
  bind(c, n->cap == 0 || n->cap > (uint64_t)INT64_MAX ? INT64_MAX
                                                       : (int64_t)n->cap);
}

/* `FROM tN_e e` of the base's type, at alias @p e. */
static void base_table(Nc * c, const Inst * in, const char * e) {
  char t[GDEFSSQL_NAME_CAP];
  gdefssql_name_table(t, in->s[0].tno, GDEFSSQL_ROLE_ENTITY, 0);
  kw(c, " FROM ");
  gdefssql_sb_table(c->q.sb, t);
  kw(c, " ");
  ident(c, e);
  joins(c, 1);
}

/* Whether @p n has a top-level AND conjunct that would narrow the records. */
static int narrowed(const GDEFSTOR_QueryNode * n, size_t depth) {
  size_t i;
  if (n == NULL || depth > GDEFSTOR_QUERY_MAX_DEPTH) {
    return 0;
  }
  if (n->op == GDEFSTOR_QUERY_AND) {
    for (i = 0; n->children != NULL && i < n->child_count; i++) {
      if (narrowed(n->children[i], depth + 1)) {
        return 1;
      }
    }
    return 0;
  }
  return narrows(n);
}

/* Whether the base walks the index of its first sort key: no total to count,
 * no filter that would narrow the records, and the key a copied root field,
 * never hidden, with a row for every record in the copy or among the shared
 * rows. @p src receives the field. */
static int walks_sort(Nc * c, const Inst * in, Src * src) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[0];
  const GDEFSTOR_QueryOperand * o;
  size_t at = 0;
  int found;
  if (!c->narrow || !c->nq->skip_total || n->sort_count == 0 ||
      ntargets(c, 0) != 1) {
    return 0;
  }
  o = &n->sorts[0].key;
  if (o->kind != GDEFSTOR_QUERY_FIELD || o->node != 0 || o->flags != 0 ||
      narrowed(n->targets[0].where, 0) || narrowed(n->require, 0)) {
    return 0;
  }
  c->q.reads_copies = 1;
  found = source_at(c, in, 0, o->field, o->field_len, &at, src) &&
          src->copied && src->grp == 0 && !src->multiple &&
          (src->nlang == 0 || gdefssql_c_saved_copy(&c->q, src) != NULL) &&
          !covers(in->s[0].type, target(c, 0, 0), at);
  c->q.reads_copies = 0;
  return found;
}

/* The base: present records of its type, sorted, paged and counted. */
static void page_query(Nc * c) {
  const GDEFSTOR_NestedNode * n = &c->nq->nodes[0];
  char e[GDEFSSQL_NAME_CAP];
  char u[GDEFSSQL_NAME_CAP];
  Inst * in;
  size_t s;
  char x[GDEFSSQL_NAME_CAP];
  char key[GDEFSSQL_NAME_CAP];
  Src sorted;
  int walks;
  const uint64_t limit = c->nq->limit;
  c->tables = 0;
  gdefssql_c_next_alias(&c->q, u);
  gdefssql_c_next_alias(&c->q, e);
  in = inst_new(c, 0);
  if (in == NULL || failed(c)) {
    return;
  }
  memcpy(in->s[0].e, e, sizeof in->s[0].e);
  gdefssql_c_next_alias(&c->q, in->s[0].n);
  walks = walks_sort(c, in, &sorted);
  if (walks) {
    gdefssql_c_next_alias(&c->q, x);
    gdefssql_name_column(key, sorted.col, GDEFSSQL_COLUMN_VALUE);
  }
  kw(c, "SELECT ");
  col(c, u, "r1");
  kw(c, ", ");
  col(c, u, "total");
  kw(c, ", ROW_NUMBER() OVER (ORDER BY ");
  for (s = 0; s < n->sort_count; s++) {
    char name[GDEFSSQL_NAME_CAP];
    numbered_name(name, "k", s + 1);
    col(c, u, name);
    order_of(c, n, s);
    kw(c, ", ");
  }
  col(c, u, "r1");
  kw(c, ")");
  as_name(c, "pos");
  kw(c, " FROM (SELECT ");
  col(c, e, "rid");
  as_name(c, "r1");
  kw(c, ", ");
  if (c->nq->skip_total) {
    null_as(c, GDEFSSQL_COL_INTEGER);
  } else {
    kw(c, "COUNT(*) OVER ()");
  }
  as_name(c, "total");
  for (s = 0; s < n->sort_count; s++) {
    kw(c, ", ");
    if (s == 0 && walks) {
      col(c, x, key);
    } else {
      sort_key(c, in, &n->sorts[s].key);
    }
    as_numbered(c, "k", s + 1);
  }
  if (walks) {
    /* The index of the key drives, in its order, and the record follows. */
    const GDEFSSQL_CopyUse * use;
    char t[GDEFSSQL_NAME_CAP];
    Join j;
    c->q.reads_copies = 1;
    use = gdefssql_c_saved_copy(&c->q, &sorted);
    c->q.reads_copies = 0;
    if (use != NULL) {
      gdefssql_c_copy_table(&sorted, t);
    } else {
      gdefssql_name_table(t, in->s[0].tno, GDEFSSQL_ROLE_CURRENT, 0);
    }
    kw(c, " FROM ");
    gdefssql_sb_table(c->q.sb, t);
    kw(c, " ");
    ident(c, x);
    joins(c, 1);
    memcpy(j.alias, e, sizeof j.alias);
    gdefssql_name_table(t, in->s[0].tno, GDEFSSQL_ROLE_ENTITY, 0);
    join_open(c, 0, t, &j);
    col(c, e, "rid");
    kw(c, " = ");
    col(c, x, "ent");
    join_close(c, &j);
  } else {
    base_table(c, in, e);
  }
  {
    /* The state the sort keys read. */
    char t[GDEFSSQL_NAME_CAP];
    Join j;
    memcpy(j.alias, in->s[0].n, sizeof j.alias);
    gdefssql_name_table(t, in->s[0].tno, GDEFSSQL_ROLE_NOW, 0);
    join_open(c, 0, t, &j);
    col(c, j.alias, "rid");
    kw(c, " = ");
    col(c, e, "rid");
    join_close(c, &j);
  }
  kw(c, " WHERE ");
  if (walks) {
    const GDEFSSQL_CopyUse * use;
    c->q.reads_copies = 1;
    use = gdefssql_c_saved_copy(&c->q, &sorted);
    c->q.reads_copies = 0;
    if (use != NULL) {
      col(c, x, "cno");
      kw(c, " = ");
      bind(c, (int64_t)use->number);
    } else {
      col(c, x, "lang");
      kw(c, " = ");
      empty_text(c);
    }
    kw(c, " AND ");
  }
  present(c, 0, 0, e);
  kw(c, " ORDER BY ");
  for (s = 0; s < n->sort_count; s++) {
    char name[GDEFSSQL_NAME_CAP];
    numbered_name(name, "k", s + 1);
    ident(c, name);
    order_of(c, n, s);
    kw(c, ", ");
  }
  col(c, e, "rid");
  kw(c, " LIMIT ");
  bind(c, limit == 0 || limit > (uint64_t)INT64_MAX ? INT64_MAX
                                                    : (int64_t)limit);
  kw(c, " OFFSET ");
  bind(c, c->nq->offset > (uint64_t)INT64_MAX ? INT64_MAX
                                              : (int64_t)c->nq->offset);
  kw(c, ") ");
  ident(c, u);
}

/* What a column of the query is in the result. */
static void column_slot(Nc * c, const GDEFSTOR_NestedColumn * column,
    GDEFSSQL_NestedSlot * slot) {
  const GDEFSTOR_QueryOperand * o = &column->operand;
  int scale = 0;
  int personal = 0;
  size_t k;
  if (o->node >= c->nq->node_count) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  if (o->kind == 0) {
    slot->type = GDEFSTOR_FIELD_BOOLEAN;
    return;
  }
  slot->type = operand_class(c, o, &scale, &personal);
  slot->scale = scale;
  slot->personal = personal;
  if (o->kind != GDEFSTOR_QUERY_FIELD) {
    return;
  }
  for (k = 0; k < ntargets(c, o->node) && !failed(c); k++) {
    const GDEFSTOR_NestedTarget * t = target(c, o->node, k);
    size_t type = type_at(c, t->type, t->type_len);
    size_t at = 0;
    GDEFSTOR_FieldInfo f;
    Scope s;
    Src src;
    if (type == SIZE_MAX ||
        !find_field(c, o->node, c->plan->types[type], o->field, o->field_len,
            &at, &f)) {
      continue;
    }
    memset(&s, 0, sizeof s);
    s.type = c->plan->types[type];
    s.tno = c->tnos[type];
    memset(&src, 0, sizeof src);
    gdefssql_c_field_source(&c->q, &s, at, &f, c->nq->language_count, &src);
    slot->language |= src.localized || src.trans;
  }
}

/* A test column at record instance @p in: each target's predicate, 1 or 0,
 * NULL for a missing record. */
static void test_value(Nc * c, const GDEFSTOR_NestedColumn * column,
    const Inst * in) {
  size_t k;
  if (column->test_count != ntargets(c, in->node) || column->tests == NULL) {
    refuse(c, GDEFSTOR_ERR_INVALID);
    return;
  }
  kw(c, "CASE");
  for (k = 0; k < MAX_TARGETS && !failed(c); k++) {
    if (!live(in, k)) {
      continue;
    }
    kw(c, " WHEN ");
    col(c, in->s[k].e, "rid");
    kw(c, " IS NOT NULL THEN CASE WHEN ");
    predicate(c, column->tests[k], &in->s[k], NULL, 0);
    kw(c, " THEN ");
    int_column(c, 1);
    kw(c, " ELSE ");
    int_column(c, 0);
    kw(c, " END");
  }
  kw(c, " END");
}

/* A value column of SQL type @p coltype that no column of list @p bit has
 * taken: two columns of one list's rows are both read there, two of different
 * lists' are not. A column is shared only between values of one SQL type. */
static unsigned place(Nc * c, uint64_t * taken, int coltype, size_t bit) {
  const char * want = c->q.d->type_names[coltype];
  size_t j;
  for (j = 0; j < c->nouts; j++) {
    if ((taken[j] & ((uint64_t)1 << bit)) == 0 &&
        strcmp(c->q.d->type_names[c->out_types[j]], want) == 0) {
      break;
    }
  }
  if (j == c->nouts) {
    c->out_types[c->nouts++] = coltype;
  }
  taken[j] |= (uint64_t)1 << bit;
  return (unsigned)j;
}

/* Give each query column its value columns. */
static void pack_columns(Nc * c, GDEFSSQL_NestedSlot * slots) {
  const GDEFSTOR_Allocator * alloc = c->q.sb->alloc;
  const size_t cap = c->nq->column_count * 3 + 1;
  uint64_t * taken = (uint64_t *)gdefssql_mem0(alloc, cap * sizeof *taken);
  size_t i;
  c->out_types = (int *)gdefssql_mem0(alloc, cap * sizeof *c->out_types);
  c->out_owner = (size_t *)gdefssql_mem0(alloc, cap * sizeof *c->out_owner);
  if (taken == NULL || c->out_types == NULL || c->out_owner == NULL) {
    refuse(c, GDEFSTOR_ERR_OOM);
  }
  for (i = 0; i < c->nq->column_count && !failed(c); i++) {
    GDEFSSQL_NestedSlot * slot = &slots[i];
    size_t bit = 0;
    size_t n;
    slot->home = home_of(c, c->nq->columns[i].operand.node);
    if (slot->home == SIZE_MAX) {
      refuse(c, GDEFSTOR_ERR_INVALID);
      break;
    }
    /* The listed nodes are at most the base and MAX_LISTS. */
    for (n = 1; n <= slot->home; n++) {
      bit += is_listed(c, n) ? 1 : 0;
    }
    if (bit >= 64) {
      refuse(c, GDEFSTOR_ERR_LIMIT);
      break;
    }
    slot->value_at = place(c, taken,
        gdefssql_value_coltype(slot->type, slot->personal), bit);
    if (slot->language) {
      slot->language_at = place(c, taken, GDEFSSQL_COL_TEXT, bit);
    }
    if (slot->personal) {
      slot->subject_at = place(c, taken, GDEFSSQL_COL_TEXT, bit);
    }
  }
  gcu_allocator_free(alloc, taken);
  if (!failed(c) && GDEFSSQL_NESTED_FIXED + c->nouts > c->q.d->max_columns) {
    refuse(c, GDEFSTOR_ERR_LIMIT);
  }
}

/* The value columns of a row of listed node @p node (SIZE_MAX: none), @p at
 * the instance of each node it reads. */
static void value_columns(Nc * c, size_t node, const Inst * const * at,
    const GDEFSSQL_NestedSlot * slots) {
  size_t i;
  size_t j;
  if (failed(c)) {
    return;
  }
  memset(c->out_owner, 0, c->nouts * sizeof *c->out_owner);
  for (i = 0; node != SIZE_MAX && i < c->nq->column_count; i++) {
    if (slots[i].home != node) {
      continue;
    }
    c->out_owner[slots[i].value_at] = i * 4 + PART_VALUE + 1;
    if (slots[i].language) {
      c->out_owner[slots[i].language_at] = i * 4 + PART_LANGUAGE + 1;
    }
    if (slots[i].personal) {
      c->out_owner[slots[i].subject_at] = i * 4 + PART_SUBJECT + 1;
    }
  }
  for (j = 0; j < c->nouts && !failed(c); j++) {
    const GDEFSTOR_NestedColumn * column = NULL;
    const GDEFSTOR_QueryOperand * o = NULL;
    const Inst * in = NULL;
    size_t part = 0;
    if (c->out_owner[j] != 0) {
      column = &c->nq->columns[(c->out_owner[j] - 1) / 4];
      part = (c->out_owner[j] - 1) % 4;
      o = &column->operand;
      in = at[o->node];
    }
    kw(c, ", ");
    if (in == NULL) {
      null_as(c, c->out_types[j]);
    } else if (part == PART_LANGUAGE) {
      field_of(c, in, o->field, o->field_len, READ_LANGUAGE,
          GDEFSSQL_COL_TEXT);
    } else if (part == PART_SUBJECT) {
      field_of(c, in, o->field, o->field_len, READ_SUBJECT,
          GDEFSSQL_COL_TEXT);
    } else if (o->kind == 0) {
      test_value(c, column, in);
    } else {
      operand_value(c, in, o, 0);
    }
    as_numbered(c, "v", j);
  }
}

/* One UNION ALL branch: the rows of listed node @p node. */
static void branch(Nc * c, size_t node, const GDEFSSQL_NestedSlot * slots) {
  const size_t depth = node == 0 ? 0 : depth_of(c, node);
  size_t path[GDEFSTOR_NESTED_MAX_DEPTH + 1];
  char m[GDEFSSQL_NAME_CAP];
  char name[GDEFSSQL_NAME_CAP];
  const Inst ** at;
  size_t i;
  size_t s;
  size_t n;
  Mark start;
  Mark list;
  if (depth > GDEFSTOR_NESTED_MAX_DEPTH) {
    refuse(c, GDEFSTOR_ERR_LIMIT);
    return;
  }
  memset(path, 0, sizeof path);
  for (n = node, s = depth; s > 0; s--) {
    path[s] = n;
    n = list_above(c, n);
  }
  at = (const Inst **)gdefssql_mem0(c->q.sb->alloc,
      c->nq->node_count * sizeof *at);
  if (at == NULL) {
    refuse(c, GDEFSTOR_ERR_OOM);
    return;
  }
  gdefssql_c_next_alias(&c->q, m);
  c->tables = 0;
  start = mark(c);
  if (node == 0 || has_lists_under(c, node)) {
    list_name(name, node);
    ident(c, name);
    kw(c, " ");
  } else {
    kw(c, "(");
    numbered(c, node);
    kw(c, ") ");
    c->tables = 0;
  }
  ident(c, m);
  joins(c, 1);
  at[node] = row_instance(c, node, m);
  /* The single nodes a column of this list's rows is read at. */
  for (i = node + 1; i < c->nq->node_count && !failed(c); i++) {
    size_t k;
    int wanted = 0;
    if (is_list(c, i) || home_of(c, i) != node) {
      continue;
    }
    for (k = 0; k < c->nq->column_count && !wanted; k++) {
      size_t o = c->nq->columns[k].operand.node;
      while (o > i && o < c->nq->node_count) {
        o = c->nq->nodes[o].parent;
      }
      wanted = o == i;
    }
    if (wanted && at[c->nq->nodes[i].parent] != NULL) {
      at[i] = join_single(c, at[c->nq->nodes[i].parent], i);
    }
  }
  list = mark(c);
  kw(c, "SELECT ");
  col(c, m, "pos");
  as_name(c, "pos");
  for (s = 1; s <= GDEFSTOR_NESTED_MAX_DEPTH; s++) {
    kw(c, ", ");
    int_column(c, (int64_t)path[s]);
    as_numbered(c, "n", s);
    kw(c, ", ");
    if (s <= depth) {
      numbered_name(name, "i", s);
      col(c, m, name);
    } else {
      int_column(c, 0);
    }
    as_numbered(c, "i", s);
  }
  kw(c, ", ");
  if (node == 0) {
    null_as(c, GDEFSSQL_COL_INTEGER);
  } else {
    col(c, m, "total");
  }
  as_name(c, "list_total");
  kw(c, ", ");
  if (node == 0) {
    col(c, m, "total");
  } else {
    null_as(c, GDEFSSQL_COL_INTEGER);
  }
  as_name(c, "base_total");
  value_columns(c, node, at, slots);
  kw(c, " FROM ");
  rotate(c, start, list);
  gcu_allocator_free(c->q.sb->alloc, (void *)at);
}

/* The total of a page past the end, which has no row to carry it: a row of
 * position 0. */
static void past_the_end(Nc * c, const GDEFSSQL_NestedSlot * slots) {
  char e[GDEFSSQL_NAME_CAP];
  Inst * in = inst_new(c, 0);
  size_t s;
  if (in == NULL || failed(c)) {
    return;
  }
  gdefssql_c_next_alias(&c->q, e);
  kw(c, " UNION ALL SELECT ");
  int_column(c, 0);
  for (s = 1; s <= GDEFSTOR_NESTED_MAX_DEPTH; s++) {
    kw(c, ", ");
    int_column(c, 0);
    kw(c, ", ");
    int_column(c, 0);
  }
  kw(c, ", ");
  null_as(c, GDEFSSQL_COL_INTEGER);
  kw(c, ", (SELECT COUNT(*)");
  c->tables = 0;
  base_table(c, in, e);
  kw(c, " WHERE ");
  present(c, 0, 0, e);
  kw(c, ")");
  value_columns(c, SIZE_MAX, NULL, slots);
  kw(c, " WHERE NOT EXISTS (SELECT NULL FROM ");
  ident(c, "page");
  gdefssql_c_exists_close(&c->q);
}

static void statement(Nc * c, const GDEFSSQL_NestedSlot * slots) {
  char name[GDEFSSQL_NAME_CAP];
  size_t i;
  size_t s;
  kw(c, "WITH ");
  ident(c, "page");
  kw(c, " AS MATERIALIZED (");
  page_query(c);
  kw(c, ")");
  for (i = 1; i < c->nq->node_count && !failed(c); i++) {
    if (is_listed(c, i) && has_lists_under(c, i)) {
      list_name(name, i);
      kw(c, ", ");
      ident(c, name);
      kw(c, " AS MATERIALIZED (");
      c->tables = 0;
      numbered(c, i);
      kw(c, ")");
    }
  }
  kw(c, " ");
  branch(c, 0, slots);
  for (i = 1; i < c->nq->node_count && !failed(c); i++) {
    if (is_listed(c, i)) {
      kw(c, " UNION ALL ");
      branch(c, i, slots);
    }
  }
  if (!c->nq->skip_total && !failed(c)) {
    past_the_end(c, slots);
  }
  kw(c, " ORDER BY ");
  ident(c, "pos");
  for (s = 1; s <= GDEFSTOR_NESTED_MAX_DEPTH; s++) {
    numbered_name(name, "n", s);
    kw(c, ", ");
    ident(c, name);
    numbered_name(name, "i", s);
    kw(c, ", ");
    ident(c, name);
  }
  kw(c, " LIMIT ");
  /* One past the budget, to see it passed. */
  bind(c, c->nq->row_budget == 0 ||
                  c->nq->row_budget >= (uint64_t)INT64_MAX
              ? INT64_MAX
              : (int64_t)c->nq->row_budget + 1);
}

static GDEFSTOR_Result compile_nested_once(const GDEFSSQL_Dialect * d,
    const char * qual, const GDEFSTOR_ModelNestedPlan * plan,
    const uint32_t * tnos, size_t ntnos, const GDEFSSQL_CopyUse * copies,
    int narrow, GDEFSSQL_Sb * sb, GDEFSSQL_NestedSlot ** out_slots) {
  Nc c;
  GDEFSSQL_NestedSlot * slots;
  GDEFSTOR_Result rc;
  size_t i;
  (void)qual;
  if (d == NULL || plan == NULL || plan->query == NULL || plan->types == NULL ||
      tnos == NULL || ntnos != plan->type_count || sb == NULL ||
      plan->query->size != sizeof(GDEFSTOR_NestedQuery) ||
      plan->query->nodes == NULL || plan->query->node_count == 0 ||
      plan->query->node_count > GDEFSTOR_NESTED_MAX_NODES ||
      plan->query->column_count > GDEFSTOR_NESTED_MAX_COLUMNS ||
      (plan->query->columns == NULL && plan->query->column_count != 0) ||
      plan->query->language_count > GDEFSTOR_QUERY_MAX_LANGUAGES ||
      (plan->query->languages == NULL && plan->query->language_count != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  for (i = 0; i < plan->query->node_count; i++) {
    const GDEFSTOR_NestedNode * n = &plan->query->nodes[i];
    if ((i > 0 && n->parent >= i) || n->target_count > MAX_TARGETS ||
        (n->targets == NULL && n->target_count != 0) ||
        (n->sorts == NULL && n->sort_count != 0) ||
        n->sort_count > GDEFSTOR_QUERY_MAX_SORTS) {
      return GDEFSTOR_ERR_INVALID;
    }
  }
  memset(&c, 0, sizeof c);
  c.plan = plan;
  c.nq = plan->query;
  c.tnos = tnos;
  c.copies = copies;
  c.narrow = narrow;
  c.query.size = sizeof c.query;
  c.query.languages = plan->query->languages;
  c.query.language_count = plan->query->language_count;
  c.languages.alloc = sb->alloc;
  c.languages.query = &c.query;
  c.q.d = d;
  c.q.sb = sb;
  c.q.plan = &c.languages;
  c.q.path_ctx = &c;
  slots = (GDEFSSQL_NestedSlot *)gdefssql_mem0(sb->alloc,
      (plan->query->column_count + 1) * sizeof *slots);
  if (slots == NULL) {
    return GDEFSTOR_ERR_OOM;
  }
  for (i = 0; i < plan->query->column_count && !failed(&c); i++) {
    column_slot(&c, &plan->query->columns[i], &slots[i]);
  }
  if (!failed(&c)) {
    pack_columns(&c, slots);
  }
  if (!failed(&c)) {
    statement(&c, slots);
  }
  inst_release(&c);
  gcu_allocator_free(sb->alloc, c.out_types);
  gcu_allocator_free(sb->alloc, c.out_owner);
  rc = sb->rc != GDEFSTOR_OK ? sb->rc : c.q.rc;
  if (rc == GDEFSTOR_OK && (sb->nbinds > d->max_binds ||
                               (d->max_statement != 0 &&
                                   sb->len > d->max_statement))) {
    rc = GDEFSTOR_ERR_LIMIT;
  }
  if (rc == GDEFSTOR_OK && out_slots != NULL) {
    *out_slots = slots;
  } else {
    gcu_allocator_free(sb->alloc, slots);
  }
  return rc;
}

GDEFSTOR_Result gdefssql_compile_nested(const GDEFSSQL_Dialect * d,
    const char * qual, const GDEFSTOR_ModelNestedPlan * plan,
    const uint32_t * tnos, size_t ntnos, const GDEFSSQL_CopyUse * copies,
    GDEFSSQL_Sb * sb, GDEFSSQL_NestedSlot ** out_slots) {
  GDEFSTOR_Result rc = compile_nested_once(d, qual, plan, tnos, ntnos, copies,
      1, sb, out_slots);
  /* A copy's parameters and text, a seek's second binding of its constants and
   * a walk of a sort key's index must never refuse a statement the current tables
   * answer. Seeks and the walk need no copy: a query with no language has
   * them too. */
  if (rc == GDEFSTOR_ERR_LIMIT) {
    gdefssql_sb_reset(sb);
    sb->rc = GDEFSTOR_OK;
    rc = compile_nested_once(d, qual, plan, tnos, ntnos, NULL, 0, sb,
        out_slots);
  }
  return rc;
}
