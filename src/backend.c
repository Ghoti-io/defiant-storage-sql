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
 * The entity backend (backend.h): every member of GDEFSTOR_ModelBackend as
 * statements run through the executor.
 *
 * The port decides what every write means (model_backend.h); this file keeps
 * the rows it is handed in the tables of schema.c, and reads them back. The
 * truth is only ever inserted, except `vto`, written once from NULL, and the
 * entity's newest revision and last item; tN_n, tN_cG and dss_entity are
 * derived, written in the same transaction, and rebuilt from the truth.
 */

#include <ghoti.io/defiant-storage-sql/macros.h>
#include "backend_internal.h"
#include "compile_internal.h"

#include <ghoti.io/cutil/allocator.h>
#include <stdlib.h>
#include <string.h>

typedef struct GDEFSSQL_Ready {
  char * tenant;
  size_t len;
  int pending; /* an index build is still to do (AD-15): sweep after commits */
  struct GDEFSSQL_Ready * next;
} Ready;

/* A counter value a write took (story S6a): kept as the counter's floor if
 * the write does not commit. */
typedef struct GDEFSSQL_Taken {
  char * name;
  size_t len;
  uint64_t value;
} Taken;

typedef struct GDEFSSQL_Txn {
  GDEFSSQL_Back * b;
  char * tenant;
  size_t tenant_len;
  GDEFSSQL_Cx cx;
  uint64_t cseq; /* this write's commit sequence, once a revision took it */
  Taken * taken; /* counters advanced, newest value per name */
  size_t ntaken;
  size_t captaken;
  struct GDEFSSQL_Txn * next;
} Txn;

typedef GDEFSSQL_Back Back;
typedef GDEFSSQL_Cx Cx;
typedef GDEFSSQL_Sb Sb;
typedef GDEFSSQL_St St;

/* ---- small things --------------------------------------------------------- */

static int same(const char * a, size_t an, const char * b, size_t bn) {
  return an == bn && (an == 0 || memcmp(a, b, an) == 0);
}

static char * dup(const GDEFSTOR_Allocator * alloc, const void * p, size_t n) {
  char * c = (char *)gcu_allocator_malloc(alloc, n + 1);
  if (c == NULL) {
    return NULL;
  }
  if (n > 0) {
    memcpy(c, p, n);
  }
  c[n] = '\0';
  return c;
}

static GDEFSSQL_Datum dint(int64_t v) {
  GDEFSSQL_Datum d;
  memset(&d, 0, sizeof d);
  d.kind = GDEFSSQL_DATUM_INT;
  d.integer = v;
  return d;
}

static GDEFSSQL_Datum dreal(double v) {
  GDEFSSQL_Datum d;
  memset(&d, 0, sizeof d);
  d.kind = GDEFSSQL_DATUM_REAL;
  d.real = v;
  return d;
}

static GDEFSSQL_Datum dbytes(int kind, const void * p, size_t n) {
  GDEFSSQL_Datum d;
  memset(&d, 0, sizeof d);
  d.kind = kind;
  d.bytes = (const uint8_t *)p;
  d.len = n;
  return d;
}

/* A port number in an int64 column. */
static int fits(uint64_t v) {
  return v <= (uint64_t)INT64_MAX;
}

static void sb_open(Sb * sb, const Cx * c) {
  gdefssql_sb_init(sb, c->b->alloc, &c->b->d, c->qual);
}

/* " FROM <table> "a0"" */
static void from(Sb * sb, const char * table) {
  gdefssql_sb_kw(sb, " FROM ");
  gdefssql_sb_table(sb, table);
  gdefssql_sb_kw(sb, " ");
  gdefssql_sb_ident(sb, "a0");
}

/* "a0"."col" = ? */
static void where_eq(Sb * sb, const char * kw, const char * col,
    const GDEFSSQL_Datum * v) {
  gdefssql_sb_kw(sb, kw);
  gdefssql_sb_col(sb, "a0", col);
  gdefssql_sb_kw(sb, " = ");
  gdefssql_sb_param(sb, v);
}

/* col = ? in an UPDATE or DELETE, which name no alias. */
static void bare_eq(Sb * sb, const char * kw, const char * col,
    const GDEFSSQL_Datum * v) {
  gdefssql_sb_kw(sb, kw);
  gdefssql_sb_ident(sb, col);
  gdefssql_sb_kw(sb, " = ");
  gdefssql_sb_param(sb, v);
}

/* A column and its value, for an INSERT. */
typedef struct Kv {
  const char * col;
  GDEFSSQL_Datum v;
} Kv;

static void insert_sql(Sb * sb, const char * table, const Kv * kv, size_t n) {
  size_t i;
  gdefssql_sb_kw(sb, "INSERT INTO ");
  gdefssql_sb_table(sb, table);
  gdefssql_sb_kw(sb, " (");
  for (i = 0; i < n; i++) {
    gdefssql_sb_kw(sb, i == 0 ? "" : ", ");
    gdefssql_sb_ident(sb, kv[i].col);
  }
  gdefssql_sb_kw(sb, ") VALUES (");
  for (i = 0; i < n; i++) {
    gdefssql_sb_kw(sb, i == 0 ? "" : ", ");
    gdefssql_sb_param(sb, &kv[i].v);
  }
  gdefssql_sb_kw(sb, ")");
}

static GDEFSTOR_Result insert(Cx * c, const char * table, const Kv * kv,
    size_t n) {
  Sb sb;
  GDEFSTOR_Result rc;
  sb_open(&sb, c);
  insert_sql(&sb, table, kv, n);
  rc = gdefssql_cx_run(c, &sb);
  gdefssql_sb_free(&sb);
  return rc;
}

/* Insert, or replace the non-key columns of the row with the first @p nkey
 * columns' values: the dialect's upsert. */
static GDEFSTOR_Result upsert(Cx * c, const char * table, const Kv * kv,
    size_t n, size_t nkey) {
  Sb sb;
  GDEFSTOR_Result rc;
  size_t i;
  sb_open(&sb, c);
  insert_sql(&sb, table, kv, n);
  if (c->b->d.upsert == GDEFSSQL_UPSERT_ON_CONFLICT) {
    gdefssql_sb_kw(&sb, " ON CONFLICT (");
    for (i = 0; i < nkey; i++) {
      gdefssql_sb_kw(&sb, i == 0 ? "" : ", ");
      gdefssql_sb_ident(&sb, kv[i].col);
    }
    gdefssql_sb_kw(&sb, ") DO UPDATE SET ");
    for (i = nkey; i < n; i++) {
      gdefssql_sb_kw(&sb, i == nkey ? "" : ", ");
      gdefssql_sb_ident(&sb, kv[i].col);
      gdefssql_sb_kw(&sb, " = EXCLUDED.");
      gdefssql_sb_ident(&sb, kv[i].col);
    }
  } else {
    gdefssql_sb_kw(&sb, " ON DUPLICATE KEY UPDATE ");
    for (i = nkey; i < n; i++) {
      gdefssql_sb_kw(&sb, i == nkey ? "" : ", ");
      gdefssql_sb_ident(&sb, kv[i].col);
      gdefssql_sb_kw(&sb, " = VALUES(");
      gdefssql_sb_ident(&sb, kv[i].col);
      gdefssql_sb_kw(&sb, ")");
    }
  }
  rc = gdefssql_cx_run(c, &sb);
  gdefssql_sb_free(&sb);
  return rc;
}

/* One of the dialect's transaction statements: the dialect's own text, run
 * as it is, so that a commit or a rollback never needs an allocation. */
static GDEFSTOR_Result txn_sql(Cx * c, const char * sql) {
  GDEFSTOR_Result rc = c->b->x.exec(c->b->x.ctx, c->conn, sql, strlen(sql));
  if (rc != GDEFSTOR_OK) {
    c->failed = 1;
  }
  return rc;
}

/* ---- connections ---------------------------------------------------------- */

static GDEFSTOR_Result checked_qualifier(const Back * b, const char * q) {
  if (q == NULL || q[0] == '\0' || gdefssql_name_ok(q, b->d.max_identifier)) {
    return GDEFSTOR_OK;
  }
  return GDEFSTOR_ERR_INTERNAL;
}

/* A read: the write's own connection, or a snapshot of the last commit. */
typedef struct Rd {
  Cx local;
  Cx * c;
  int own;
  int empty; /* the tenant has no store */
} Rd;

static GDEFSTOR_Result rd_open(Back * b, Txn * x, const char * tenant,
    size_t tenant_len, Rd * r) {
  const char * qual = NULL;
  GDEFSTOR_Result rc;
  memset(r, 0, sizeof *r);
  if (x != NULL) {
    r->c = &x->cx;
    return GDEFSTOR_OK;
  }
  r->own = 1;
  r->c = &r->local;
  r->local.b = b;
  rc = b->x.open(b->x.ctx, tenant, tenant_len, 0, &r->local.conn, &qual);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (r->local.conn == NULL) {
    r->empty = 1;
    return GDEFSTOR_OK;
  }
  r->local.qual = qual;
  rc = checked_qualifier(b, qual);
  if (rc == GDEFSTOR_OK) {
    rc = txn_sql(&r->local, b->d.begin_read);
  }
  if (rc != GDEFSTOR_OK) {
    b->x.close(b->x.ctx, r->local.conn, 1);
    r->local.conn = NULL;
  }
  return rc;
}

static GDEFSTOR_Result rd_close(Rd * r, GDEFSTOR_Result rc) {
  Back * b = r->c->b;
  if (!r->own || r->empty || r->local.conn == NULL) {
    return rc;
  }
  if (rc == GDEFSTOR_OK) {
    rc = txn_sql(&r->local, b->d.commit);
  } else {
    txn_sql(&r->local, b->d.rollback);
    r->local.failed = 1;
  }
  b->x.close(b->x.ctx, r->local.conn, r->local.failed);
  r->local.conn = NULL;
  return rc;
}

/* ---- lookups -------------------------------------------------------------- */

/* The type number and public id of entity row @p rid. */
static GDEFSTOR_Result entity_tno(Cx * c, uint64_t rid, uint32_t * out) {
  Sb sb;
  St s;
  GDEFSTOR_Result rc;
  GDEFSSQL_Datum v = dint((int64_t)rid);
  int row = 0;
  int64_t tno = 0;
  if (!fits(rid)) {
    return GDEFSTOR_ERR_INVALID;
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "tno");
  from(&sb, "dss_entity");
  where_eq(&sb, " WHERE ", "rid", &v);
  rc = gdefssql_st_open(c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK && !row) {
    rc = GDEFSTOR_ERR_INVALID;
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(&s, 0, &tno, NULL);
  }
  if (rc == GDEFSTOR_OK && (tno <= 0 || tno > (int64_t)UINT32_MAX)) {
    rc = GDEFSTOR_ERR_CORRUPT;
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  if (rc == GDEFSTOR_OK) {
    *out = (uint32_t)tno;
  }
  return rc;
}

/* The name of type number @p tno, allocated. */
static GDEFSTOR_Result type_name(Cx * c, uint32_t tno, char ** out,
    size_t * out_len) {
  Sb sb;
  St s;
  GDEFSTOR_Result rc;
  GDEFSSQL_Datum v = dint(tno);
  int row = 0;
  const uint8_t * p = NULL;
  size_t n = 0;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "name");
  from(&sb, "dss_type");
  where_eq(&sb, " WHERE ", "tno", &v);
  rc = gdefssql_st_open(c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK && !row) {
    rc = GDEFSTOR_ERR_CORRUPT;
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
  }
  if (rc == GDEFSTOR_OK) {
    *out = dup(c->b->alloc, p, n);
    *out_len = n;
    if (*out == NULL) {
      rc = GDEFSTOR_ERR_OOM;
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

/* ---- entities ------------------------------------------------------------- */

/* "SELECT e.rid, e.pid, e.creator, e.created, e.rev, e.last_item, e.srclang,
 * n.pub, n.del FROM tN_e a0 JOIN tN_n a1 ON a1.rid = a0.rid" */
static void entity_select(Sb * sb, uint32_t tno) {
  static const char * const e_cols[] = {"rid", "pid", "creator", "created",
      "rev", "last_item", "srclang"};
  char t[GDEFSSQL_NAME_CAP];
  size_t i;
  gdefssql_sb_kw(sb, "SELECT ");
  for (i = 0; i < 7; i++) {
    gdefssql_sb_col(sb, "a0", e_cols[i]);
    gdefssql_sb_kw(sb, ", ");
  }
  gdefssql_sb_col(sb, "a1", "pub");
  gdefssql_sb_kw(sb, ", ");
  gdefssql_sb_col(sb, "a1", "del");
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_ENTITY, 0);
  from(sb, t);
  gdefssql_sb_kw(sb, " JOIN ");
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_NOW, 0);
  gdefssql_sb_table(sb, t);
  gdefssql_sb_kw(sb, " ");
  gdefssql_sb_ident(sb, "a1");
  gdefssql_sb_kw(sb, " ON ");
  gdefssql_sb_col(sb, "a1", "rid");
  gdefssql_sb_kw(sb, " = ");
  gdefssql_sb_col(sb, "a0", "rid");
}

/* Read the current row of an entity_select() into @p e (bytes borrowed). */
static GDEFSTOR_Result entity_read(St * s, const char * type, size_t type_len,
    GDEFSTOR_ModelEntity * e) {
  int64_t v[6];
  int nul = 0;
  const uint8_t * p = NULL;
  size_t n = 0;
  GDEFSTOR_Result rc;
  memset(e, 0, sizeof *e);
  e->type = type;
  e->type_len = type_len;
  rc = gdefssql_st_int(s, 0, &v[0], NULL);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_bytes(s, 1, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
    e->public_id = (const char *)p;
    e->public_id_len = n;
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_bytes(s, 2, GDEFSSQL_DATUM_TEXT, &p, &n, &nul);
    /* The system created it: stored as no value, read as empty. */
    e->creator = nul ? "" : (const char *)p;
    e->creator_len = nul ? 0 : n;
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(s, 3, &v[3], NULL);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(s, 4, &v[4], NULL);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(s, 5, &v[5], NULL);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_bytes(s, 6, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
    e->source_language = p == NULL ? "" : (const char *)p;
    e->source_language_len = n;
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(s, 7, &v[1], NULL);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(s, 8, &v[2], NULL);
  }
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (v[0] <= 0 || v[4] < 0 || v[5] < 0) {
    return GDEFSTOR_ERR_CORRUPT;
  }
  if (e->public_id == NULL) {
    e->public_id = "";
  }
  if (e->creator == NULL) {
    e->creator = "";
  }
  e->row = (uint64_t)v[0];
  e->created_ms = v[3];
  e->revision = (uint64_t)v[4];
  e->last_item = (uint64_t)v[5];
  e->published = v[1] != 0;
  e->deleted = v[2] != 0;
  return GDEFSTOR_OK;
}

/* Visit the entities of type @p tno: one row (@p rid non-zero) or all. */
static GDEFSTOR_Result visit_entities(Cx * c, uint32_t tno, uint64_t rid,
    const GDEFSTOR_ModelVisitor * visitor) {
  char * type = NULL;
  size_t type_len = 0;
  Sb sb;
  St s;
  GDEFSTOR_Result rc = type_name(c, tno, &type, &type_len);
  int row = 0;
  int seen = 0;
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  sb_open(&sb, c);
  entity_select(&sb, tno);
  if (rid != 0) {
    GDEFSSQL_Datum v = dint((int64_t)rid);
    where_eq(&sb, " WHERE ", "rid", &v);
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "rid");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelEntity e;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = entity_read(&s, type, type_len, &e);
    if (rc == GDEFSTOR_OK && visitor->entity != NULL) {
      rc = visitor->entity(visitor->ctx, &e);
    }
    seen = 1;
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  gcu_allocator_free(c->b->alloc, type);
  if (rc == GDEFSTOR_OK && rid != 0 && !seen) {
    /* dss_entity names a row its type's table does not hold. */
    rc = GDEFSTOR_ERR_CORRUPT;
  }
  return rc;
}

/* ---- items ---------------------------------------------------------------- */

/* ` AND a0.lang IN (?, ?)`: the rows of language @p lang and the '' rows,
 * which are every language's. */
static void own_rows(Sb * sb, const char * lang, size_t lang_len) {
  GDEFSSQL_Datum l = dbytes(GDEFSSQL_DATUM_TEXT, lang, lang_len);
  GDEFSSQL_Datum none = dbytes(GDEFSSQL_DATUM_TEXT, "", 0);
  gdefssql_sb_kw(sb, " AND ");
  gdefssql_sb_col(sb, "a0", "lang");
  gdefssql_sb_kw(sb, " IN (");
  gdefssql_sb_param(sb, &l);
  gdefssql_sb_kw(sb, ", ");
  gdefssql_sb_param(sb, &none);
  gdefssql_sb_kw(sb, ")");
}

/* Visit item versions of group @p g: from the truth (@p truth) or the current
 * table; of entity @p rid or (0) all; with @p as_of, those valid in it; the
 * '' rows and those of language @p lang, or (@p lang_len 0) every row. */
static GDEFSTOR_Result visit_items(Cx * c, uint32_t tno,
    const GDEFSSQL_CatGroup * g, int truth, uint64_t rid, uint64_t as_of,
    const char * lang, size_t lang_len, int open_only,
    const GDEFSTOR_ModelVisitor * visitor) {
  char t[GDEFSSQL_NAME_CAP];
  char col[GDEFSSQL_NAME_CAP];
  Sb sb;
  St s;
  GDEFSTOR_Value * vals = NULL;
  size_t nvals = 0;
  size_t i;
  unsigned base = truth ? 8 : 7;
  int row = 0;
  GDEFSTOR_Result rc;
  if (visitor->item == NULL) {
    return GDEFSTOR_OK;
  }
  if (g->ncols > 0) {
    nvals = (size_t)g->cols[g->ncols - 1].col + 1;
    vals = (GDEFSTOR_Value *)gdefssql_mem0(c->b->alloc, nvals * sizeof *vals);
    if (vals == NULL) {
      return GDEFSTOR_ERR_OOM;
    }
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "ent");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "item");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "vfrom");
  if (truth) {
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "vto");
  }
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "parent");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "ord");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "srev");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "lang");
  for (i = 0; i < g->ncols; i++) {
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_name_column(col, g->cols[i].col, 0);
    gdefssql_sb_col(&sb, "a0", col);
    if (g->cols[i].personal) {
      gdefssql_sb_kw(&sb, ", ");
      gdefssql_name_column(col, g->cols[i].col, 1);
      gdefssql_sb_col(&sb, "a0", col);
    }
  }
  gdefssql_name_table(t, tno,
      truth ? GDEFSSQL_ROLE_GROUP : GDEFSSQL_ROLE_CURRENT, g->grp);
  from(&sb, t);
  if (rid != 0) {
    GDEFSSQL_Datum v = dint((int64_t)rid);
    where_eq(&sb, " WHERE ", "ent", &v);
    if (lang_len != 0) {
      own_rows(&sb, lang, lang_len);
    }
    if (as_of != 0) {
      GDEFSSQL_Datum a = dint((int64_t)as_of);
      gdefssql_sb_kw(&sb, " AND ");
      gdefssql_sb_col(&sb, "a0", "vfrom");
      gdefssql_sb_kw(&sb, " <= ");
      gdefssql_sb_param(&sb, &a);
      gdefssql_sb_kw(&sb, " AND (");
      gdefssql_sb_col(&sb, "a0", "vto");
      gdefssql_sb_kw(&sb, " IS NULL OR ");
      gdefssql_sb_col(&sb, "a0", "vto");
      gdefssql_sb_kw(&sb, " > ");
      gdefssql_sb_param(&sb, &a);
      gdefssql_sb_kw(&sb, ")");
    }
    if (open_only) {
      gdefssql_sb_kw(&sb, " AND ");
      gdefssql_sb_col(&sb, "a0", "vto");
      gdefssql_sb_kw(&sb, " IS NULL");
    }
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "ent");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "lang");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "item");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "vfrom");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelItem it;
    int64_t ent = 0;
    int64_t v = 0;
    int nul = 0;
    unsigned at = 0;
    size_t used = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    memset(&it, 0, sizeof it);
    it.group = g->grp;
    rc = gdefssql_st_int(&s, at++, &ent, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, at++, &v, NULL);
      it.item = (uint64_t)v;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, at++, &v, NULL);
      it.valid_from = (uint64_t)v;
    }
    if (rc == GDEFSTOR_OK && truth) {
      rc = gdefssql_st_int(&s, at++, &v, &nul);
      it.valid_to = nul ? 0 : (uint64_t)v;
      if (rc == GDEFSTOR_OK && !nul && v <= 0) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, at++, &v, NULL);
      it.parent = (uint64_t)v;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_real(&s, at++, &it.order, NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, at++, &v, NULL);
      it.source_revision = (uint64_t)v;
      if (rc == GDEFSTOR_OK && v < 0) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
    }
    if (rc == GDEFSTOR_OK) {
      const uint8_t * p = NULL;
      size_t n = 0;
      rc = gdefssql_st_bytes(&s, at++, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      it.language = (const char *)p;
      it.language_len = n;
    }
    if (rc == GDEFSTOR_OK && at != base) {
      rc = GDEFSTOR_ERR_INTERNAL;
    }
    for (i = 0; rc == GDEFSTOR_OK && i < g->ncols; i++) {
      const GDEFSSQL_CatCol * cc = &g->cols[i];
      GDEFSTOR_Value * out = &vals[cc->col];
      memset(out, 0, sizeof *out);
      if (cc->personal) {
        const uint8_t * p = NULL;
        size_t n = 0;
        rc = gdefssql_st_bytes(&s, at++, GDEFSSQL_DATUM_BYTES, &p, &n, &nul);
        if (rc == GDEFSTOR_OK && !nul) {
          out->type = cc->type;
          out->bytes = p;
          out->len = n;
        }
        if (rc == GDEFSTOR_OK) {
          rc = gdefssql_st_bytes(&s, at++, GDEFSSQL_DATUM_TEXT, &p, &n, &nul);
          if (rc == GDEFSTOR_OK && !nul && out->type != 0) {
            out->subject = p;
            out->subject_len = n;
          }
        }
      } else if (cc->type == GDEFSTOR_FIELD_FLOAT) {
        rc = gdefssql_st_real(&s, at++, &out->real, &nul);
        out->type = nul ? 0 : cc->type;
      } else if (cc->type == GDEFSTOR_FIELD_TEXT ||
                 cc->type == GDEFSTOR_FIELD_REFERENCE) {
        const uint8_t * p = NULL;
        size_t n = 0;
        rc = gdefssql_st_bytes(&s, at++, GDEFSSQL_DATUM_TEXT, &p, &n, &nul);
        if (rc == GDEFSTOR_OK && !nul) {
          out->type = cc->type;
          out->bytes = p;
          out->len = n;
        }
      } else {
        rc = gdefssql_st_int(&s, at++, &out->integer, &nul);
        out->type = nul ? 0 : cc->type;
      }
      if (rc == GDEFSTOR_OK && out->type != 0 && cc->col + 1 > used) {
        used = cc->col + 1;
      }
    }
    if (rc != GDEFSTOR_OK) {
      break;
    }
    if (ent <= 0 || it.item == 0) {
      rc = GDEFSTOR_ERR_CORRUPT;
      break;
    }
    /* Trailing columns with no value are not stored differences. */
    it.values = vals;
    it.value_count = used;
    rc = visitor->item(visitor->ctx, (uint64_t)ent, &it);
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  gcu_allocator_free(c->b->alloc, vals);
  return rc;
}

static GDEFSTOR_Result visit_all_items(Cx * c, uint32_t tno, int truth,
    uint64_t rid, uint64_t as_of, const char * lang, size_t lang_len,
    const GDEFSTOR_ModelVisitor * visitor) {
  GDEFSSQL_Cat cat;
  size_t i;
  GDEFSTOR_Result rc = gdefssql_cat_load(c, tno, &cat);
  for (i = 0; rc == GDEFSTOR_OK && i < cat.ngroups; i++) {
    rc = visit_items(c, tno, &cat.groups[i], truth, rid, as_of, lang,
        lang_len, 0, visitor);
  }
  gdefssql_cat_free(&cat);
  return rc;
}

/* ---- history -------------------------------------------------------------- */

static GDEFSTOR_Result visit_revisions(Cx * c, uint32_t tno, uint64_t rid,
    const GDEFSTOR_ModelVisitor * visitor) {
  static const char * const cols[] = {"rid", "rev", "cseq", "who", "at",
      "why", "langs", "stamp"};
  char t[GDEFSSQL_NAME_CAP];
  Sb sb;
  St s;
  size_t i;
  int row = 0;
  GDEFSTOR_Result rc;
  if (visitor->revision == NULL) {
    return GDEFSTOR_OK;
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  for (i = 0; i < 8; i++) {
    gdefssql_sb_kw(&sb, i == 0 ? "" : ", ");
    gdefssql_sb_col(&sb, "a0", cols[i]);
  }
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_REVISION, 0);
  from(&sb, t);
  if (rid != 0) {
    GDEFSSQL_Datum v = dint((int64_t)rid);
    where_eq(&sb, " WHERE ", "rid", &v);
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "rid");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "rev");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelRevision r;
    int64_t v[3];
    const uint8_t * p = NULL;
    size_t n = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    memset(&r, 0, sizeof r);
    for (i = 0; rc == GDEFSTOR_OK && i < 3; i++) {
      rc = gdefssql_st_int(&s, (unsigned)i, &v[i], NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 3, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      r.who = p == NULL ? "" : (const char *)p;
      r.who_len = n;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 4, &r.when_ms, NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 5, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      r.why = p == NULL ? "" : (const char *)p;
      r.why_len = n;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 6, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      r.languages = p == NULL ? "" : (const char *)p;
      r.languages_len = n;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 7, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      r.schema = p == NULL ? "" : (const char *)p;
      r.schema_len = n;
    }
    if (rc == GDEFSTOR_OK && (v[0] <= 0 || v[1] <= 0 || v[2] <= 0)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    if (rc != GDEFSTOR_OK) {
      break;
    }
    r.revision = (uint64_t)v[1];
    r.commit_seq = (uint64_t)v[2];
    rc = visitor->revision(visitor->ctx, (uint64_t)v[0], &r);
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result visit_states(Cx * c, uint32_t tno, uint64_t rid,
    const GDEFSTOR_ModelVisitor * visitor) {
  static const char * const cols[] = {"rid", "seq", "pub", "del", "actor",
      "at"};
  char t[GDEFSSQL_NAME_CAP];
  Sb sb;
  St s;
  size_t i;
  int row = 0;
  GDEFSTOR_Result rc;
  if (visitor->state == NULL) {
    return GDEFSTOR_OK;
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  for (i = 0; i < 6; i++) {
    gdefssql_sb_kw(&sb, i == 0 ? "" : ", ");
    gdefssql_sb_col(&sb, "a0", cols[i]);
  }
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_STATE, 0);
  from(&sb, t);
  if (rid != 0) {
    GDEFSSQL_Datum v = dint((int64_t)rid);
    where_eq(&sb, " WHERE ", "rid", &v);
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "rid");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "seq");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelState st;
    int64_t v[4];
    const uint8_t * p = NULL;
    size_t n = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    memset(&st, 0, sizeof st);
    for (i = 0; rc == GDEFSTOR_OK && i < 4; i++) {
      rc = gdefssql_st_int(&s, (unsigned)i, &v[i], NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 4, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      st.actor = p == NULL ? "" : (const char *)p;
      st.actor_len = n;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 5, &st.when_ms, NULL);
    }
    if (rc == GDEFSTOR_OK && (v[0] <= 0 || v[1] <= 0)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    if (rc != GDEFSTOR_OK) {
      break;
    }
    st.seq = (uint64_t)v[1];
    st.published = v[2] != 0;
    st.deleted = v[3] != 0;
    rc = visitor->state(visitor->ctx, (uint64_t)v[0], &st);
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

/* ---- the blind table ----------------------------------------------------- */

/* Whether type @p cat's catalog records its blind table. */
static int cat_blind(const GDEFSSQL_Cat * cat) {
  size_t i;
  for (i = 0; i < cat->nrows; i++) {
    if (cat->rows[i].role == GDEFSSQL_ROLE_BLIND) {
      return 1;
    }
  }
  return 0;
}

/* Whether type @p tno has a blind table. */
static GDEFSTOR_Result has_blind(Cx * c, uint32_t tno, int * out) {
  GDEFSSQL_Cat cat;
  GDEFSTOR_Result rc = gdefssql_cat_load(c, tno, &cat);
  *out = rc == GDEFSTOR_OK && cat_blind(&cat);
  gdefssql_cat_free(&cat);
  return rc;
}

/* Visit (`blind`) the blind rows of type @p tno: of entity @p rid, or (0) all;
 * of the '' rows and language @p lang, or (@p lang_len 0) all. The caller has seen
 * that the table exists. */
static GDEFSTOR_Result visit_blinds(Cx * c, uint32_t tno, uint64_t rid,
    const char * lang, size_t lang_len, const GDEFSTOR_ModelVisitor * visitor) {
  static const char * const cols[] = {"ent", "item", "vfrom", "fld",
      "subject", "mac", "kid", "norm", "lang"};
  char t[GDEFSSQL_NAME_CAP];
  Sb sb;
  St s;
  size_t i;
  int row = 0;
  GDEFSTOR_Result rc;
  if (visitor->blind == NULL) {
    return GDEFSTOR_OK;
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  for (i = 0; i < 9; i++) {
    gdefssql_sb_kw(&sb, i == 0 ? "" : ", ");
    gdefssql_sb_col(&sb, "a0", cols[i]);
  }
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_BLIND, 0);
  from(&sb, t);
  if (rid != 0) {
    GDEFSSQL_Datum v = dint((int64_t)rid);
    where_eq(&sb, " WHERE ", "ent", &v);
    if (lang_len != 0) {
      own_rows(&sb, lang, lang_len);
    }
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  for (i = 0; i < 4; i++) {
    gdefssql_sb_kw(&sb, i == 0 ? "" : ", ");
    gdefssql_sb_col(&sb, "a0", cols[i]);
  }
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelBlind b;
    int64_t v[4];
    int64_t kid = 0;
    int64_t norm = 0;
    const uint8_t * p = NULL;
    size_t n = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    memset(&b, 0, sizeof b);
    for (i = 0; rc == GDEFSTOR_OK && i < 4; i++) {
      rc = gdefssql_st_int(&s, (unsigned)i, &v[i], NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 4, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      b.subject = p;
      b.subject_len = n;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 5, GDEFSSQL_DATUM_BYTES, &p, &n, NULL);
      b.mac = p;
      if (rc == GDEFSTOR_OK && (p == NULL || n != GDEFSTOR_BLIND_MAC_BYTES)) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 6, &kid, NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 7, &norm, NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 8, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      b.language = (const char *)p;
      b.language_len = n;
    }
    if (rc == GDEFSTOR_OK &&
        (v[0] <= 0 || v[1] <= 0 || v[2] <= 0 || v[3] < 0 ||
            v[3] > (int64_t)UINT32_MAX || kid < 0 || kid > (int64_t)UINT32_MAX ||
            norm < 0 || norm > (int64_t)UINT32_MAX)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    if (rc != GDEFSTOR_OK) {
      break;
    }
    b.item = (uint64_t)v[1];
    b.valid_from = (uint64_t)v[2];
    b.field = (uint32_t)v[3];
    b.key_id = (uint32_t)kid;
    b.version = (uint32_t)norm;
    rc = visitor->blind(visitor->ctx, (uint64_t)v[0], &b);
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

/* One row of blind table @p t: entity @p row, version (item, @p vfrom). */
static GDEFSTOR_Result insert_blind(Cx * c, const char * t, uint64_t row,
    const GDEFSTOR_ModelBlind * b, uint64_t vfrom) {
  Kv kv[9];
  kv[0].col = "ent";
  kv[0].v = dint((int64_t)row);
  kv[1].col = "item";
  kv[1].v = dint((int64_t)b->item);
  kv[2].col = "vfrom";
  kv[2].v = dint((int64_t)vfrom);
  kv[3].col = "fld";
  kv[3].v = dint(b->field);
  kv[4].col = "subject";
  kv[4].v = dbytes(GDEFSSQL_DATUM_TEXT, b->subject, b->subject_len);
  kv[5].col = "mac";
  kv[5].v = dbytes(GDEFSSQL_DATUM_BYTES, b->mac, GDEFSTOR_BLIND_MAC_BYTES);
  kv[6].col = "kid";
  kv[6].v = dint(b->key_id);
  kv[7].col = "norm";
  kv[7].v = dint(b->version);
  kv[8].col = "lang";
  kv[8].v = dbytes(GDEFSSQL_DATUM_TEXT, b->language, b->language_len);
  return insert(c, t, kv, 9);
}

/* Insert the blind rows of one apply, each for a version it inserted. */
static GDEFSTOR_Result insert_blinds(Cx * c, uint32_t tno,
    const GDEFSSQL_Cat * cat, const GDEFSTOR_ModelApply * a, uint64_t rev) {
  char t[GDEFSSQL_NAME_CAP];
  size_t i;
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  if (a->blind_count == 0) {
    return GDEFSTOR_OK;
  }
  if (a->blinds == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  if (!cat_blind(cat)) {
    /* A type declared before the blind table existed: it gets one when its
     * declaration next changes. */
    return GDEFSTOR_ERR_UNSUPPORTED;
  }
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_BLIND, 0);
  for (i = 0; rc == GDEFSTOR_OK && i < a->blind_count; i++) {
    const GDEFSTOR_ModelBlind * b = &a->blinds[i];
    size_t k;
    int indexed = 0;
    for (k = 0; k < a->insert_count; k++) {
      indexed |= a->inserts[k].item == b->item;
    }
    /* A blind row without the version it indexes is the port's invariant
     * broken: nothing is written. */
    if (!indexed || b->valid_from != rev || b->mac == NULL ||
        !fits(b->item) || (b->subject == NULL && b->subject_len != 0) ||
        b->language == NULL) {
      return GDEFSTOR_ERR_INTERNAL;
    }
    rc = insert_blind(c, t, a->row, b, rev);
  }
  return rc;
}

/* The type numbers whose catalog records @p role at group 0, column 0 (the
 * blind table), or the (tno, grp, col) of every @p role row (the subject
 * columns), ascending. */
typedef struct CatHit {
  uint32_t tno;
  uint32_t grp;
  uint32_t col;
} CatHit;

static GDEFSTOR_Result cat_rows(Cx * c, int role, CatHit ** out,
    size_t * out_n) {
  Sb sb;
  St s;
  GDEFSSQL_Datum r = dint(role);
  CatHit * v = NULL;
  size_t n = 0;
  size_t cap = 0;
  int row = 0;
  GDEFSTOR_Result rc;
  *out = NULL;
  *out_n = 0;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "tno");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "grp");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "col");
  from(&sb, "dss_name");
  where_eq(&sb, " WHERE ", "role", &r);
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "tno");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "grp");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "col");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    int64_t k[3];
    unsigned i;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    for (i = 0; rc == GDEFSTOR_OK && i < 3; i++) {
      rc = gdefssql_st_int(&s, i, &k[i], NULL);
    }
    if (rc == GDEFSTOR_OK && (k[0] <= 0 || k[0] > (int64_t)UINT32_MAX ||
                                 k[1] < 0 || k[1] > (int64_t)UINT32_MAX ||
                                 k[2] < 0 || k[2] > (int64_t)UINT32_MAX)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    if (rc == GDEFSTOR_OK && n == cap) {
      size_t grown = cap == 0 ? 8 : cap * 2;
      CatHit * next = (CatHit *)gcu_allocator_realloc(c->b->alloc, v,
          grown * sizeof *next);
      if (next == NULL) {
        rc = GDEFSTOR_ERR_OOM;
      } else {
        v = next;
        cap = grown;
      }
    }
    if (rc == GDEFSTOR_OK) {
      v[n].tno = (uint32_t)k[0];
      v[n].grp = (uint32_t)k[1];
      v[n].col = (uint32_t)k[2];
      n += 1;
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  if (rc != GDEFSTOR_OK) {
    gcu_allocator_free(c->b->alloc, v);
    return rc;
  }
  *out = v;
  *out_n = n;
  return GDEFSTOR_OK;
}

/* ---- the members ---------------------------------------------------------- */

static Ready * ready_find(Back * b, const char * t, size_t n) {
  Ready * r;
  for (r = b->ready; r != NULL; r = r->next) {
    if (same(r->tenant, r->len, t, n)) {
      return r;
    }
  }
  return NULL;
}

static void txn_free(Back * b, Txn * x) {
  Txn ** pp = &b->open;
  while (*pp != NULL) {
    if (*pp == x) {
      *pp = x->next;
      break;
    }
    pp = &(*pp)->next;
  }
  {
    size_t i;
    for (i = 0; i < x->ntaken; i++) {
      gcu_allocator_free(b->alloc, x->taken[i].name);
    }
    gcu_allocator_free(b->alloc, x->taken);
  }
  gcu_allocator_free(b->alloc, x->tenant);
  gcu_allocator_free(b->alloc, x);
}

static GDEFSTOR_Result keep_or_rollback(Txn * x);
static void keep_fresh(Txn * x);
static GDEFSTOR_Result sys_dump(Cx * c, const GDEFSTOR_ModelVisitor * v);

static GDEFSTOR_Result m_begin(void * ctx, const char * tenant,
    size_t tenant_len, void ** out_txn) {
  Back * b = (Back *)ctx;
  Txn * x;
  Cx c;
  const char * qual = NULL;
  GDEFSTOR_Result rc;
  if (out_txn == NULL || (tenant == NULL && tenant_len != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  for (x = b->open; x != NULL; x = x->next) {
    if (same(x->tenant, x->tenant_len, tenant, tenant_len)) {
      return GDEFSTOR_ERR_INTERNAL;
    }
  }
  memset(&c, 0, sizeof c);
  c.b = b;
  rc = b->x.open(b->x.ctx, tenant, tenant_len, 1, &c.conn, &qual);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (c.conn == NULL) {
    return GDEFSTOR_ERR_INTERNAL;
  }
  c.qual = qual;
  rc = checked_qualifier(b, qual);
  if (rc == GDEFSTOR_OK && ready_find(b, tenant, tenant_len) == NULL) {
    size_t left = 0;
    /* The tenant tables, in a transaction of their own before any data. */
    rc = txn_sql(&c, b->d.begin_write);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_tenant_init(&c);
      if (rc == GDEFSTOR_OK) {
        rc = txn_sql(&c, b->d.commit);
      } else {
        txn_sql(&c, b->d.rollback);
      }
    }
    if (rc == GDEFSTOR_OK) {
      /* Then every index still to build, the tenant tables' own and any a
       * build that failed in an earlier life of a backend left (AD-15).
       * A failed build is not this write's failure: it stays pending. */
      GDEFSTOR_Result built = gdefssql_index_sweep(&c, &left);
      if (built != GDEFSTOR_OK) {
        left = left > 0 ? left : 1;
      }
      if (c.failed) {
        /* An error, even in a build, ends the connection (AD-14). */
        b->x.close(b->x.ctx, c.conn, 1);
        c.conn = NULL;
        c.failed = 0;
        qual = NULL;
        rc = b->x.open(b->x.ctx, tenant, tenant_len, 1, &c.conn, &qual);
        if (rc == GDEFSTOR_OK && c.conn == NULL) {
          rc = GDEFSTOR_ERR_INTERNAL;
        }
        if (rc != GDEFSTOR_OK) {
          return rc;
        }
        c.qual = qual;
        rc = checked_qualifier(b, qual);
      }
    }
    if (rc == GDEFSTOR_OK) {
      Ready * r = (Ready *)gdefssql_mem0(b->alloc, sizeof *r);
      if (r != NULL) {
        r->tenant = dup(b->alloc, tenant, tenant_len);
        r->len = tenant_len;
        r->pending = left > 0;
        if (r->tenant == NULL) {
          gcu_allocator_free(b->alloc, r);
        } else {
          r->next = b->ready;
          b->ready = r;
        }
      }
      /* Not remembering it costs only doing it again next time. */
    }
  }
  if (rc == GDEFSTOR_OK) {
    rc = txn_sql(&c, b->d.begin_write);
    if (rc == GDEFSTOR_OK) {
      /* Everything the write does is inside this savepoint, so that an
       * abort can undo it all and still keep the counters it advanced
       * (keep_or_rollback below). */
      rc = txn_sql(&c, b->sp_set);
      if (rc != GDEFSTOR_OK) {
        txn_sql(&c, b->d.rollback);
      }
    }
  }
  x = NULL;
  if (rc == GDEFSTOR_OK) {
    x = (Txn *)gdefssql_mem0(b->alloc, sizeof *x);
    if (x != NULL) {
      x->tenant = dup(b->alloc, tenant, tenant_len);
    }
    if (x == NULL || x->tenant == NULL) {
      gcu_allocator_free(b->alloc, x);
      x = NULL;
      txn_sql(&c, b->d.rollback);
      rc = GDEFSTOR_ERR_OOM;
    }
  }
  if (rc != GDEFSTOR_OK) {
    b->x.close(b->x.ctx, c.conn, 1);
    return rc;
  }
  x->b = b;
  x->tenant_len = tenant_len;
  x->cx = c;
  x->next = b->open;
  b->open = x;
  *out_txn = x;
  return GDEFSTOR_OK;
}

static GDEFSTOR_Result m_commit(void * ctx, void * txn) {
  Back * b = (Back *)ctx;
  Txn * x = (Txn *)txn;
  GDEFSTOR_Result rc;
  if (x == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  if (x->cx.failed) {
    /* A statement of this write failed: what it left is not the write that
     * was asked for (an engine may even report a commit of an aborted
     * transaction as success), so it is rolled back, never committed. */
    keep_or_rollback(x);
    rc = GDEFSTOR_ERR_IO;
  } else {
    rc = txn_sql(&x->cx, b->d.commit);
    if (rc != GDEFSTOR_OK) {
      txn_sql(&x->cx, b->d.rollback);
      /* The engine ended the transaction: keep the floors in one of their
       * own, as well as it can. */
      keep_fresh(x);
    }
  }
  if (rc == GDEFSTOR_OK) {
    Ready * r = ready_find(b, x->tenant, x->tenant_len);
    if (x->cx.pending || (r != NULL && r->pending)) {
      /* The indexes this write's steps recorded, built now that the steps
       * have committed, outside any transaction (AD-15), on the connection
       * that wrote them. The write itself is committed whatever the builds
       * do; one that fails stays pending for the next commit. */
      size_t left = 0;
      GDEFSTOR_Result built = gdefssql_index_sweep(&x->cx, &left);
      if (r != NULL) {
        r->pending = built != GDEFSTOR_OK || left > 0;
      }
    }
  }
  b->x.close(b->x.ctx, x->cx.conn, x->cx.failed);
  txn_free(b, x);
  return rc;
}

static GDEFSTOR_Result m_abort(void * ctx, void * txn) {
  Back * b = (Back *)ctx;
  Txn * x = (Txn *)txn;
  GDEFSTOR_Result rc;
  if (x == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = keep_or_rollback(x);
  /* A write that met an error, or whose rollback did, leaves a connection
   * that is not trusted again (AD-14). */
  b->x.close(b->x.ctx, x->cx.conn, x->cx.failed);
  txn_free(b, x);
  return rc;
}

static GDEFSTOR_Result m_type_load(void * ctx, void * txn, const char * tenant,
    size_t tenant_len, const char * type, size_t type_len, uint8_t ** out_text,
    size_t * out_len) {
  Back * b = (Back *)ctx;
  Rd r;
  Sb sb;
  St s;
  GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, type, type_len);
  int row = 0;
  uint8_t * text = NULL;
  size_t n = 0;
  GDEFSTOR_Result rc;
  if (out_text == NULL || out_len == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (r.empty) {
    return GDEFSTOR_ERR_INVALID;
  }
  sb_open(&sb, r.c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "decl");
  from(&sb, "dss_type");
  where_eq(&sb, " WHERE ", "name", &v);
  rc = gdefssql_st_open(r.c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK && !row) {
    rc = GDEFSTOR_ERR_INVALID;
  }
  if (rc == GDEFSTOR_OK) {
    const uint8_t * p = NULL;
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_BYTES, &p, &n, NULL);
    if (rc == GDEFSTOR_OK) {
      text = (uint8_t *)dup(b->alloc, p, n);
      if (text == NULL) {
        rc = GDEFSTOR_ERR_OOM;
      }
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  /* A missing type is an answer, not a failed read. */
  if (rc == GDEFSTOR_ERR_INVALID) {
    GDEFSTOR_Result end = rd_close(&r, GDEFSTOR_OK);
    return end == GDEFSTOR_OK ? GDEFSTOR_ERR_INVALID : end;
  }
  rc = rd_close(&r, rc);
  if (rc != GDEFSTOR_OK) {
    /* Written only on success: a read whose end failed hands back nothing. */
    gcu_allocator_free(b->alloc, text);
    return rc;
  }
  *out_text = text;
  *out_len = n;
  return GDEFSTOR_OK;
}

static GDEFSTOR_Result m_type_store(void * ctx, void * txn,
    const GDEFSTOR_Type * decl, const uint8_t * text, size_t text_len) {
  Back * b = (Back *)ctx;
  Txn * x = (Txn *)txn;
  const char * name = NULL;
  size_t name_len = 0;
  uint32_t tno = 0;
  GDEFSTOR_Result rc;
  (void)b;
  if (x == NULL || decl == NULL || (text == NULL && text_len != 0) ||
      gdefstor_type_name(decl, &name, &name_len) != GDEFSTOR_OK) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = gdefssql_type_number(&x->cx, name, name_len, &tno);
  if (rc == GDEFSTOR_OK && tno == 0) {
    uint64_t next = 0;
    rc = gdefssql_cx_counter(&x->cx, GDEFSSQL_COUNTER_TYPE, &next);
    if (rc == GDEFSTOR_OK && next > UINT32_MAX) {
      rc = GDEFSTOR_ERR_LIMIT;
    }
    tno = (uint32_t)next;
  }
  if (rc == GDEFSTOR_OK) {
    Kv kv[3];
    kv[0].col = "name";
    kv[0].v = dbytes(GDEFSSQL_DATUM_TEXT, name, name_len);
    kv[1].col = "tno";
    kv[1].v = dint(tno);
    kv[2].col = "decl";
    kv[2].v = dbytes(GDEFSSQL_DATUM_BYTES, text, text_len);
    rc = upsert(&x->cx, "dss_type", kv, 3, 1);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_type_steps(&x->cx, tno, decl);
  }
  return rc;
}

static GDEFSTOR_Result m_entity_find(void * ctx, void * txn,
    const char * tenant, size_t tenant_len, const char * public_id,
    size_t public_id_len, const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  Sb sb;
  St s;
  GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, public_id, public_id_len);
  int row = 0;
  int64_t rid = 0;
  int64_t tno = 0;
  GDEFSTOR_Result rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (r.empty) {
    return GDEFSTOR_ERR_INVALID;
  }
  sb_open(&sb, r.c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "rid");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "tno");
  from(&sb, "dss_entity");
  where_eq(&sb, " WHERE ", "pid", &v);
  rc = gdefssql_st_open(r.c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK && row) {
    rc = gdefssql_st_int(&s, 0, &rid, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 1, &tno, NULL);
    }
    if (rc == GDEFSTOR_OK &&
        (rid <= 0 || tno <= 0 || tno > (int64_t)UINT32_MAX)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  if (rc == GDEFSTOR_OK && row) {
    rc = visit_entities(r.c, (uint32_t)tno, (uint64_t)rid, visitor);
  }
  rc = rd_close(&r, rc);
  if (rc == GDEFSTOR_OK && !row) {
    return GDEFSTOR_ERR_INVALID;
  }
  return rc;
}

static GDEFSTOR_Result m_entity_insert(void * ctx, void * txn,
    const GDEFSTOR_ModelEntity * e, uint64_t * out_row) {
  Back * b = (Back *)ctx;
  Txn * x = (Txn *)txn;
  uint32_t tno = 0;
  uint64_t rid = 0;
  char t[GDEFSSQL_NAME_CAP];
  GDEFSTOR_Result rc;
  (void)b;
  if (x == NULL || e == NULL || out_row == NULL || e->type == NULL ||
      e->public_id == NULL || (e->creator == NULL && e->creator_len != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = gdefssql_type_number(&x->cx, e->type, e->type_len, &tno);
  if (rc == GDEFSTOR_OK && tno == 0) {
    rc = GDEFSTOR_ERR_INVALID;
  }
  if (rc == GDEFSTOR_OK) {
    /* Rows increase and are never reused: a counter in the write. */
    rc = gdefssql_cx_counter(&x->cx, GDEFSSQL_COUNTER_ROW, &rid);
  }
  if (rc == GDEFSTOR_OK) {
    Kv kv[7];
    size_t n = 0;
    kv[n].col = "rid";
    kv[n++].v = dint((int64_t)rid);
    kv[n].col = "pid";
    kv[n++].v = dbytes(GDEFSSQL_DATUM_TEXT, e->public_id, e->public_id_len);
    if (e->creator_len > 0) {
      kv[n].col = "creator";
      kv[n++].v = dbytes(GDEFSSQL_DATUM_TEXT, e->creator, e->creator_len);
    }
    kv[n].col = "created";
    kv[n++].v = dint(e->created_ms);
    kv[n].col = "rev";
    kv[n++].v = dint(0);
    kv[n].col = "last_item";
    kv[n++].v = dint(0);
    /* None until revision 1 writes it. */
    kv[n].col = "srclang";
    kv[n++].v = dbytes(GDEFSSQL_DATUM_TEXT, "", 0);
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_ENTITY, 0);
    rc = insert(&x->cx, t, kv, n);
  }
  if (rc == GDEFSTOR_OK) {
    Kv kv[3];
    kv[0].col = "rid";
    kv[0].v = dint((int64_t)rid);
    kv[1].col = "pub";
    kv[1].v = dint(0);
    kv[2].col = "del";
    kv[2].v = dint(0);
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_NOW, 0);
    rc = insert(&x->cx, t, kv, 3);
  }
  if (rc == GDEFSTOR_OK) {
    Kv kv[3];
    kv[0].col = "pid";
    kv[0].v = dbytes(GDEFSSQL_DATUM_TEXT, e->public_id, e->public_id_len);
    kv[1].col = "rid";
    kv[1].v = dint((int64_t)rid);
    kv[2].col = "tno";
    kv[2].v = dint(tno);
    rc = insert(&x->cx, "dss_entity", kv, 3);
  }
  if (rc == GDEFSTOR_OK) {
    *out_row = rid;
  }
  return rc;
}

static GDEFSTOR_Result m_state_append(void * ctx, void * txn, uint64_t row,
    const GDEFSTOR_ModelState * st) {
  Back * b = (Back *)ctx;
  Txn * x = (Txn *)txn;
  uint32_t tno = 0;
  int64_t seq = 0;
  char t[GDEFSSQL_NAME_CAP];
  GDEFSTOR_Result rc;
  (void)b;
  if (x == NULL || st == NULL || (st->actor == NULL && st->actor_len != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = entity_tno(&x->cx, row, &tno);
  if (rc == GDEFSTOR_ERR_INVALID) {
    rc = GDEFSTOR_ERR_INTERNAL;
  }
  if (rc == GDEFSTOR_OK) {
    /* The entity's last state number: the newest row, by the key. */
    Sb sb;
    St s;
    GDEFSSQL_Datum v = dint((int64_t)row);
    int got = 0;
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "seq");
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_STATE, 0);
    from(&sb, t);
    where_eq(&sb, " WHERE ", "rid", &v);
    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "seq");
    gdefssql_sb_kw(&sb, " DESC LIMIT ");
    gdefssql_sb_int(&sb, 1);
    gdefssql_sb_kw(&sb, " OFFSET ");
    gdefssql_sb_int(&sb, 0);
    rc = gdefssql_st_open(&x->cx, &sb, &s);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_step(&s, &got);
    }
    if (rc == GDEFSTOR_OK && got) {
      rc = gdefssql_st_int(&s, 0, &seq, NULL);
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
    if (rc == GDEFSTOR_OK && (seq < 0 || seq == INT64_MAX)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
  }
  if (rc == GDEFSTOR_OK) {
    Kv kv[6];
    kv[0].col = "rid";
    kv[0].v = dint((int64_t)row);
    kv[1].col = "seq";
    kv[1].v = dint(seq + 1);
    kv[2].col = "pub";
    kv[2].v = dint(st->published != 0);
    kv[3].col = "del";
    kv[3].v = dint(st->deleted != 0);
    kv[4].col = "actor";
    kv[4].v = dbytes(GDEFSSQL_DATUM_TEXT, st->actor, st->actor_len);
    kv[5].col = "at";
    kv[5].v = dint(st->when_ms);
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_STATE, 0);
    rc = insert(&x->cx, t, kv, 6);
  }
  if (rc == GDEFSTOR_OK) {
    /* The newest state follows it (derived). */
    Sb sb;
    GDEFSSQL_Datum pub = dint(st->published != 0);
    GDEFSSQL_Datum del = dint(st->deleted != 0);
    GDEFSSQL_Datum v = dint((int64_t)row);
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "UPDATE ");
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_NOW, 0);
    gdefssql_sb_table(&sb, t);
    bare_eq(&sb, " SET ", "pub", &pub);
    bare_eq(&sb, ", ", "del", &del);
    bare_eq(&sb, " WHERE ", "rid", &v);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  return rc;
}

/* Close one open version: valid_to from NULL to @p rev, once. */
static GDEFSTOR_Result close_version(Cx * c, uint32_t tno,
    const GDEFSTOR_ModelClose * cl, uint64_t row, uint64_t rev) {
  char t[GDEFSSQL_NAME_CAP];
  Sb sb;
  St s;
  GDEFSSQL_Datum ent = dint((int64_t)row);
  GDEFSSQL_Datum item = dint((int64_t)cl->item);
  GDEFSSQL_Datum from_rev = dint((int64_t)cl->valid_from);
  GDEFSSQL_Datum to = dint((int64_t)rev);
  GDEFSSQL_Datum lang = dbytes(GDEFSSQL_DATUM_TEXT, cl->language,
      cl->language_len);
  int got = 0;
  int nul = 0;
  int64_t vto = 0;
  GDEFSTOR_Result rc;
  if (!fits(cl->item) || !fits(cl->valid_from) || cl->language == NULL) {
    return GDEFSTOR_ERR_INTERNAL;
  }
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_GROUP, cl->group);
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "vto");
  from(&sb, t);
  where_eq(&sb, " WHERE ", "ent", &ent);
  where_eq(&sb, " AND ", "lang", &lang);
  where_eq(&sb, " AND ", "item", &item);
  where_eq(&sb, " AND ", "vfrom", &from_rev);
  rc = gdefssql_st_open(c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &got);
  }
  if (rc == GDEFSTOR_OK && got) {
    rc = gdefssql_st_int(&s, 0, &vto, &nul);
  }
  gdefssql_st_close(&s);
  /* valid_to is written once: a version that is not there, or not open, is
   * the port's invariant broken, and nothing is changed. */
  if (rc == GDEFSTOR_OK && (!got || !nul)) {
    rc = GDEFSTOR_ERR_INTERNAL;
  }
  if (rc == GDEFSTOR_OK) {
    gdefssql_sb_reset(&sb);
    gdefssql_sb_kw(&sb, "UPDATE ");
    gdefssql_sb_table(&sb, t);
    bare_eq(&sb, " SET ", "vto", &to);
    bare_eq(&sb, " WHERE ", "ent", &ent);
    bare_eq(&sb, " AND ", "lang", &lang);
    bare_eq(&sb, " AND ", "item", &item);
    bare_eq(&sb, " AND ", "vfrom", &from_rev);
    rc = gdefssql_cx_run(c, &sb);
  }
  if (rc == GDEFSTOR_OK) {
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_CURRENT, cl->group);
    gdefssql_sb_reset(&sb);
    gdefssql_sb_kw(&sb, "DELETE FROM ");
    gdefssql_sb_table(&sb, t);
    bare_eq(&sb, " WHERE ", "ent", &ent);
    bare_eq(&sb, " AND ", "lang", &lang);
    bare_eq(&sb, " AND ", "item", &item);
    rc = gdefssql_cx_run(c, &sb);
  }
  gdefssql_sb_free(&sb);
  return rc;
}

/* Insert a new version into the group's current table, and with @p truth
 * into its truth table. The current table holds, besides, a folded copy of
 * each text (gdefstor_text_fold()). */
static GDEFSTOR_Result insert_version(Cx * c, uint32_t tno,
    const GDEFSSQL_Cat * cat, const GDEFSTOR_ModelItem * it, uint64_t row,
    uint64_t rev, int truth) {
  const GDEFSSQL_CatGroup * g = gdefssql_cat_group(cat, it->group);
  /* Fixed columns, then up to two per value: the names live in @p names. */
  Kv * kv;
  char (*names)[GDEFSSQL_NAME_CAP];
  size_t n = 0;
  size_t n_truth;
  size_t k;
  uint8_t ** folds = NULL;
  int pass;
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  if (g == NULL || !fits(it->item) || !fits(it->parent) || it->item == 0 ||
      (it->values == NULL && it->value_count != 0) ||
      !fits(it->source_revision) ||
      !(it->order == it->order) || it->order - it->order != 0.0 ||
      it->language == NULL) {
    return GDEFSTOR_ERR_INTERNAL;
  }
  kv = (Kv *)gdefssql_mem0(c->b->alloc, (7 + 2 * it->value_count) * sizeof *kv);
  names = (char (*)[GDEFSSQL_NAME_CAP])gdefssql_mem0(c->b->alloc,
      (2 * it->value_count + 1) * sizeof *names);
  folds = (uint8_t **)gdefssql_mem0(c->b->alloc,
      (it->value_count + 1) * sizeof *folds);
  if (kv == NULL || names == NULL || folds == NULL) {
    gcu_allocator_free(c->b->alloc, kv);
    gcu_allocator_free(c->b->alloc, names);
    gcu_allocator_free(c->b->alloc, folds);
    return GDEFSTOR_ERR_OOM;
  }
  kv[n].col = "ent";
  kv[n++].v = dint((int64_t)row);
  kv[n].col = "lang";
  kv[n++].v = dbytes(GDEFSSQL_DATUM_TEXT, it->language, it->language_len);
  kv[n].col = "item";
  kv[n++].v = dint((int64_t)it->item);
  kv[n].col = "vfrom";
  kv[n++].v = dint((int64_t)rev);
  kv[n].col = "parent";
  kv[n++].v = dint((int64_t)it->parent);
  kv[n].col = "ord";
  kv[n++].v = dreal(it->order == 0.0 ? 0.0 : it->order);
  kv[n].col = "srev";
  kv[n++].v = dint((int64_t)it->source_revision);
  for (k = 0; rc == GDEFSTOR_OK && k < it->value_count; k++) {
    const GDEFSTOR_Value * v = &it->values[k];
    const GDEFSSQL_CatCol * cc = NULL;
    size_t q;
    if (v->type == 0) {
      /* No value: the column is left out, and is NULL. */
      continue;
    }
    for (q = 0; q < g->ncols; q++) {
      if (g->cols[q].col == k) {
        cc = &g->cols[q];
      }
    }
    if (cc == NULL || cc->type != v->type ||
        (v->bytes == NULL && v->len != 0) ||
        (v->subject == NULL && v->subject_len != 0)) {
      rc = GDEFSTOR_ERR_INTERNAL;
      break;
    }
    gdefssql_name_column(names[2 * k], (uint32_t)k, 0);
    kv[n].col = names[2 * k];
    if (cc->personal) {
      kv[n++].v = dbytes(GDEFSSQL_DATUM_BYTES, v->bytes, v->len);
      if (v->subject_len > 0) {
        gdefssql_name_column(names[2 * k + 1], (uint32_t)k, 1);
        kv[n].col = names[2 * k + 1];
        kv[n++].v = dbytes(GDEFSSQL_DATUM_TEXT, v->subject, v->subject_len);
      }
    } else {
      gdefssql_value_datum(v, &kv[n++].v);
    }
  }
  /* The folded copies follow every column the truth table has. */
  n_truth = n;
  for (k = 0; rc == GDEFSTOR_OK && k < it->value_count; k++) {
    const GDEFSTOR_Value * v = &it->values[k];
    size_t len = 0;
    size_t q;
    int folded = 0;
    for (q = 0; q < g->ncols; q++) {
      if (g->cols[q].col == k) {
        folded = gdefssql_has_folded(g->cols[q].type, g->cols[q].personal);
      }
    }
    if (v->type == 0 || !folded) {
      continue;
    }
    rc = gdefstor_text_fold(c->b->alloc, v->bytes, v->len, &folds[k], &len);
    if (rc == GDEFSTOR_OK) {
      /* The subject's slot of the names: a folded column has no subject. */
      gdefssql_name_column(names[2 * k + 1], (uint32_t)k,
          GDEFSSQL_COLUMN_FOLDED);
      kv[n].col = names[2 * k + 1];
      kv[n++].v = dbytes(GDEFSSQL_DATUM_TEXT, folds[k], len);
    }
  }
  for (pass = truth ? 0 : 1; rc == GDEFSTOR_OK && pass < 2; pass++) {
    char t[GDEFSSQL_NAME_CAP];
    gdefssql_name_table(t, tno,
        pass == 0 ? GDEFSSQL_ROLE_GROUP : GDEFSSQL_ROLE_CURRENT, it->group);
    rc = insert(c, t, kv, pass == 0 ? n_truth : n);
  }
  for (k = 0; k < it->value_count; k++) {
    gcu_allocator_free(c->b->alloc, folds[k]);
  }
  gcu_allocator_free(c->b->alloc, folds);
  gcu_allocator_free(c->b->alloc, kv);
  gcu_allocator_free(c->b->alloc, names);
  return rc;
}

/* `apply`, or with @p restore an import's revision (model_backend.h), whose
 * row keeps the commit sequence it is given and raises the tenant's
 * counter to it, instead of taking the write's. */
static GDEFSTOR_Result apply_revision(void * ctx, void * txn,
    const GDEFSTOR_ModelApply * a, int restore) {
  Back * b = (Back *)ctx;
  Txn * x = (Txn *)txn;
  uint64_t cseq = 0;
  const GDEFSTOR_ModelRevision * r;
  GDEFSSQL_Cat cat;
  uint32_t tno = 0;
  size_t i;
  char t[GDEFSSQL_NAME_CAP];
  GDEFSTOR_Result rc;
  (void)b;
  if (x == NULL || a == NULL || a->revision == NULL ||
      (a->closes == NULL && a->close_count != 0) ||
      (a->inserts == NULL && a->insert_count != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  r = a->revision;
  if (!fits(r->revision) || r->revision == 0 || !fits(a->last_item) ||
      (r->who == NULL && r->who_len != 0) ||
      (r->why == NULL && r->why_len != 0) || r->languages == NULL ||
      r->languages_len == 0 ||
      (a->source_language == NULL && a->source_language_len != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = entity_tno(&x->cx, a->row, &tno);
  if (rc == GDEFSTOR_ERR_INVALID) {
    rc = GDEFSTOR_ERR_INTERNAL;
  }
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  rc = gdefssql_cat_load(&x->cx, tno, &cat);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (restore) {
    cseq = r->commit_seq;
    if (cseq == 0 || !fits(cseq)) {
      rc = GDEFSTOR_ERR_INVALID;
    } else {
      rc = gdefssql_cx_counter_raise(&x->cx, GDEFSSQL_COUNTER_CSEQ, cseq);
    }
  } else {
    if (x->cseq == 0) {
      /* One commit sequence for every revision this write makes. */
      rc = gdefssql_cx_counter(&x->cx, GDEFSSQL_COUNTER_CSEQ, &x->cseq);
      if (rc != GDEFSTOR_OK) {
        x->cseq = 0;
      }
    }
    cseq = x->cseq;
  }
  for (i = 0; rc == GDEFSTOR_OK && i < a->close_count; i++) {
    if (gdefssql_cat_group(&cat, a->closes[i].group) == NULL) {
      rc = GDEFSTOR_ERR_INTERNAL;
      break;
    }
    rc = close_version(&x->cx, tno, &a->closes[i], a->row, r->revision);
  }
  for (i = 0; rc == GDEFSTOR_OK && i < a->insert_count; i++) {
    rc = insert_version(&x->cx, tno, &cat, &a->inserts[i], a->row,
        r->revision, 1);
  }
  if (rc == GDEFSTOR_OK) {
    /* The MACs go to the blind table only, in this same transaction. */
    rc = insert_blinds(&x->cx, tno, &cat, a, r->revision);
  }
  gdefssql_cat_free(&cat);
  if (rc == GDEFSTOR_OK) {
    Kv kv[8];
    kv[0].col = "rid";
    kv[0].v = dint((int64_t)a->row);
    kv[1].col = "rev";
    kv[1].v = dint((int64_t)r->revision);
    kv[2].col = "cseq";
    kv[2].v = dint((int64_t)cseq);
    kv[3].col = "who";
    kv[3].v = dbytes(GDEFSSQL_DATUM_TEXT, r->who, r->who_len);
    kv[4].col = "at";
    kv[4].v = dint(r->when_ms);
    kv[5].col = "why";
    kv[5].v = dbytes(GDEFSSQL_DATUM_TEXT, r->why, r->why_len);
    kv[6].col = "langs";
    kv[6].v = dbytes(GDEFSSQL_DATUM_TEXT, r->languages, r->languages_len);
    kv[7].col = "stamp";
    kv[7].v = dbytes(GDEFSSQL_DATUM_TEXT, r->schema, r->schema_len);
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_REVISION, 0);
    rc = insert(&x->cx, t, kv, 8);
  }
  if (rc == GDEFSTOR_OK) {
    Sb sb;
    GDEFSSQL_Datum rev = dint((int64_t)r->revision);
    GDEFSSQL_Datum last = dint((int64_t)a->last_item);
    GDEFSSQL_Datum rid = dint((int64_t)a->row);
    GDEFSSQL_Datum source = dbytes(GDEFSSQL_DATUM_TEXT, a->source_language,
        a->source_language_len);
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "UPDATE ");
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_ENTITY, 0);
    gdefssql_sb_table(&sb, t);
    bare_eq(&sb, " SET ", "rev", &rev);
    bare_eq(&sb, ", ", "last_item", &last);
    if (a->source_language_len != 0) {
      bare_eq(&sb, ", ", "srclang", &source);
    }
    bare_eq(&sb, " WHERE ", "rid", &rid);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  return rc;
}

static GDEFSTOR_Result m_apply(void * ctx, void * txn,
    const GDEFSTOR_ModelApply * a) {
  return apply_revision(ctx, txn, a, 0);
}

static GDEFSTOR_Result m_restore_revision(void * ctx, void * txn,
    const GDEFSTOR_ModelApply * a) {
  return apply_revision(ctx, txn, a, 1);
}

static GDEFSTOR_Result m_history(void * ctx, void * txn, const char * tenant,
    size_t tenant_len, uint64_t row, const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  uint32_t tno = 0;
  GDEFSTOR_Result rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (r.empty) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = entity_tno(r.c, row, &tno);
  if (rc == GDEFSTOR_OK) {
    rc = visit_revisions(r.c, tno, row, visitor);
  }
  if (rc == GDEFSTOR_OK) {
    rc = visit_states(r.c, tno, row, visitor);
  }
  if (rc == GDEFSTOR_ERR_INVALID) {
    GDEFSTOR_Result end = rd_close(&r, GDEFSTOR_OK);
    return end == GDEFSTOR_OK ? GDEFSTOR_ERR_INVALID : end;
  }
  return rd_close(&r, rc);
}

static GDEFSTOR_Result m_items(void * ctx, void * txn, const char * tenant,
    size_t tenant_len, uint64_t row, uint64_t as_of, const char * lang,
    size_t lang_len, const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  uint32_t tno = 0;
  GDEFSTOR_Result rc;
  if (!fits(as_of)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (r.empty) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = entity_tno(r.c, row, &tno);
  if (rc == GDEFSTOR_OK) {
    rc = visit_all_items(r.c, tno, as_of != 0, row, as_of, lang, lang_len,
        visitor);
  }
  if (rc == GDEFSTOR_OK && visitor->blind != NULL) {
    /* Every blind row of the entity in the language: the port picks those
     * of the versions it read. */
    int blind = 0;
    rc = has_blind(r.c, tno, &blind);
    if (rc == GDEFSTOR_OK && blind) {
      rc = visit_blinds(r.c, tno, row, lang, lang_len, visitor);
    }
  }
  if (rc == GDEFSTOR_ERR_INVALID) {
    GDEFSTOR_Result end = rd_close(&r, GDEFSTOR_OK);
    return end == GDEFSTOR_OK ? GDEFSTOR_ERR_INVALID : end;
  }
  return rd_close(&r, rc);
}

/* The languages an entity has a tree in: its root rows (group 0, one per
 * language, '' the source's), current or valid at @p as_of, by the root group's key. */
static GDEFSTOR_Result m_languages(void * ctx, void * txn, const char * tenant,
    size_t tenant_len, uint64_t row, uint64_t as_of,
    const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  uint32_t tno = 0;
  GDEFSTOR_Result rc;
  if (!fits(as_of) || visitor == NULL || visitor->language == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (r.empty) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = entity_tno(r.c, row, &tno);
  if (rc == GDEFSTOR_OK) {
    char t[GDEFSSQL_NAME_CAP];
    Sb sb;
    St s;
    GDEFSSQL_Datum ent = dint((int64_t)row);
    int got = 0;
    sb_open(&sb, r.c);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "lang");
    gdefssql_name_table(t, tno,
        as_of == 0 ? GDEFSSQL_ROLE_CURRENT : GDEFSSQL_ROLE_GROUP, 0);
    from(&sb, t);
    where_eq(&sb, " WHERE ", "ent", &ent);
    if (as_of != 0) {
      GDEFSSQL_Datum a = dint((int64_t)as_of);
      gdefssql_sb_kw(&sb, " AND ");
      gdefssql_sb_col(&sb, "a0", "vfrom");
      gdefssql_sb_kw(&sb, " <= ");
      gdefssql_sb_param(&sb, &a);
      gdefssql_sb_kw(&sb, " AND (");
      gdefssql_sb_col(&sb, "a0", "vto");
      gdefssql_sb_kw(&sb, " IS NULL OR ");
      gdefssql_sb_col(&sb, "a0", "vto");
      gdefssql_sb_kw(&sb, " > ");
      gdefssql_sb_param(&sb, &a);
      gdefssql_sb_kw(&sb, ")");
    }
    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "lang");
    rc = gdefssql_st_open(r.c, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      const uint8_t * p = NULL;
      size_t n = 0;
      rc = gdefssql_st_step(&s, &got);
      if (rc != GDEFSTOR_OK || !got) {
        break;
      }
      rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      if (rc == GDEFSTOR_OK) {
        rc = visitor->language(visitor->ctx, row, (const char *)p, n);
      }
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_ERR_INVALID) {
    GDEFSTOR_Result end = rd_close(&r, GDEFSTOR_OK);
    return end == GDEFSTOR_OK ? GDEFSTOR_ERR_INVALID : end;
  }
  return rd_close(&r, rc);
}

static GDEFSTOR_Result m_draft_put(void * ctx, void * txn,
    const GDEFSTOR_ModelDraft * d) {
  Txn * x = (Txn *)txn;
  Kv kv[5];
  (void)ctx;
  if (x == NULL || d == NULL || d->public_id == NULL || d->type == NULL ||
      (d->json == NULL && d->json_len != 0) || !fits(d->base_revision)) {
    return GDEFSTOR_ERR_INVALID;
  }
  kv[0].col = "pid";
  kv[0].v = dbytes(GDEFSSQL_DATUM_TEXT, d->public_id, d->public_id_len);
  kv[1].col = "type";
  kv[1].v = dbytes(GDEFSSQL_DATUM_TEXT, d->type, d->type_len);
  kv[2].col = "base";
  kv[2].v = dint((int64_t)d->base_revision);
  kv[3].col = "body";
  kv[3].v = dbytes(GDEFSSQL_DATUM_BYTES, d->json, d->json_len);
  kv[4].col = "stamp";
  kv[4].v = dbytes(GDEFSSQL_DATUM_TEXT, d->schema, d->schema_len);
  return upsert(&x->cx, "dss_draft", kv, 5, 1);
}

/* Visit drafts: one public id, one type's (@p pid NULL and @p type set), or
 * (both NULL) all. *out_seen counts them. */
static GDEFSTOR_Result visit_drafts(Cx * c, const char * pid, size_t pid_len,
    const char * type, size_t type_len, const GDEFSTOR_ModelVisitor * visitor,
    int * out_seen) {
  Sb sb;
  St s;
  int row = 0;
  GDEFSTOR_Result rc;
  *out_seen = 0;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "pid");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "type");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "base");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "body");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "stamp");
  from(&sb, "dss_draft");
  if (pid != NULL) {
    GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, pid, pid_len);
    where_eq(&sb, " WHERE ", "pid", &v);
  } else if (type != NULL) {
    GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, type, type_len);
    where_eq(&sb, " WHERE ", "type", &v);
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "pid");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelDraft d;
    const uint8_t * p = NULL;
    size_t n = 0;
    int64_t base = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    memset(&d, 0, sizeof d);
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
    d.public_id = p == NULL ? "" : (const char *)p;
    d.public_id_len = n;
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      d.type = p == NULL ? "" : (const char *)p;
      d.type_len = n;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 2, &base, NULL);
      d.base_revision = (uint64_t)base;
      if (rc == GDEFSTOR_OK && base < 0) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 3, GDEFSSQL_DATUM_BYTES, &d.json, &d.json_len,
          NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 4, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      d.schema = p == NULL ? "" : (const char *)p;
      d.schema_len = n;
    }
    if (rc == GDEFSTOR_OK && visitor->draft != NULL) {
      rc = visitor->draft(visitor->ctx, &d);
    }
    *out_seen += 1;
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result m_draft_get(void * ctx, void * txn, const char * tenant,
    size_t tenant_len, const char * public_id, size_t public_id_len,
    const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  int seen = 0;
  GDEFSTOR_Result rc;
  if (public_id == NULL || visitor == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (r.empty) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = visit_drafts(r.c, public_id, public_id_len, NULL, 0, visitor, &seen);
  rc = rd_close(&r, rc);
  if (rc == GDEFSTOR_OK && seen == 0) {
    return GDEFSTOR_ERR_INVALID;
  }
  return rc;
}

static GDEFSTOR_Result m_draft_delete(void * ctx, void * txn,
    const char * public_id, size_t public_id_len) {
  Txn * x = (Txn *)txn;
  GDEFSTOR_ModelVisitor none;
  GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, public_id, public_id_len);
  int seen = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || public_id == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  memset(&none, 0, sizeof none);
  rc = visit_drafts(&x->cx, public_id, public_id_len, NULL, 0, &none, &seen);
  if (rc == GDEFSTOR_OK && seen == 0) {
    return GDEFSTOR_ERR_INVALID;
  }
  if (rc == GDEFSTOR_OK) {
    Sb sb;
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "DELETE FROM ");
    gdefssql_sb_table(&sb, "dss_draft");
    bare_eq(&sb, " WHERE ", "pid", &v);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  return rc;
}

/* ---- queries -------------------------------------------------------------- */

static GDEFSTOR_Result tno_of(Cx * c, const GDEFSTOR_Type * t, uint32_t * out) {
  const char * name = NULL;
  size_t len = 0;
  GDEFSTOR_Result rc;
  if (gdefstor_type_name(t, &name, &len) != GDEFSTOR_OK) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = gdefssql_type_number(c, name, len, out);
  if (rc == GDEFSTOR_OK && *out == 0) {
    rc = GDEFSTOR_ERR_INVALID;
  }
  return rc;
}

typedef struct CopyHit {
  uint32_t tno;
  GDEFSTOR_ModelCopy m; /* its strings from the backend's allocator */
} CopyHit;

/* The catalog's readers, with the copies below. */
static void copy_hits_free(const GDEFSTOR_Allocator * alloc, CopyHit * v,
    size_t n);
static GDEFSTOR_Result load_copies(Cx * c, uint32_t tno, CopyHit ** out,
    size_t * out_n);
static GDEFSTOR_Result visit_tags(Cx * c, uint32_t tno,
    const GDEFSTOR_ModelCopyVisitor * visitor);

/* Whether a saved language copy would hold some field of @p t. */
static int has_copied(const GDEFSTOR_Type * t) {
  size_t i;
  size_t n = gdefstor_type_field_count(t);
  for (i = 0; i < n; i++) {
    GDEFSTOR_FieldInfo f;
    memset(&f, 0, sizeof f);
    f.size = sizeof f;
    if (gdefstor_type_field(t, i, &f) == GDEFSTOR_OK &&
        f.type != GDEFSTOR_FIELD_GROUP && !f.retired &&
        (f.flags & (GDEFSTOR_FIELD_TRANSLATABLE | GDEFSTOR_FIELD_INDEXED |
                       GDEFSTOR_FIELD_PERSONAL)) ==
            (GDEFSTOR_FIELD_TRANSLATABLE | GDEFSTOR_FIELD_INDEXED)) {
      return 1;
    }
  }
  return 0;
}

/* The languages of a query's order that a type has. */
typedef struct Spoken {
  const GDEFSTOR_QueryLanguage * order;
  size_t count;
  GDEFSTOR_ModelCopyTag tags[GDEFSTOR_QUERY_MAX_LANGUAGES];
  size_t ntags;
} Spoken;

static GDEFSTOR_Result spoken_tag(void * ctx, const char * type,
    size_t type_len, const GDEFSTOR_ModelCopyTag * tag) {
  Spoken * s = (Spoken *)ctx;
  size_t i;
  (void)type;
  (void)type_len;
  for (i = 0; i < s->count && s->ntags < GDEFSTOR_QUERY_MAX_LANGUAGES; i++) {
    if (s->order[i].len == tag->language_len &&
        memcmp(s->order[i].tag, tag->language, tag->language_len) == 0) {
      s->tags[s->ntags] = *tag;
      s->tags[s->ntags].language = s->order[i].tag;
      s->ntags += 1;
      break;
    }
  }
  return GDEFSTOR_OK;
}

/* Whether @p chain, tags joined by commas, is exactly @p order. */
static int chain_is(const char * chain, size_t len,
    const GDEFSTOR_QueryLanguage * order, size_t count) {
  size_t at = 0;
  size_t i;
  for (i = 0; i < count; i++) {
    if (i > 0) {
      if (at >= len || chain[at] != ',') {
        return 0;
      }
      at += 1;
    }
    if (len - at < order[i].len ||
        memcmp(chain + at, order[i].tag, order[i].len) != 0) {
      return 0;
    }
    at += order[i].len;
  }
  return at == len;
}

/*
 * What a query of @p order reads for type number @p tno: chosen from the
 * catalog as the statement's own transaction sees it, so a copy that is ready
 * here holds every record the statement sees. @p fields receives SAVED's text,
 * to free with the backend's allocator once the statement is compiled.
 */
static GDEFSTOR_Result copy_choice(Cx * c, const GDEFSTOR_Type * type,
    uint32_t tno, const GDEFSTOR_QueryLanguage * order, size_t count,
    GDEFSSQL_CopyUse * use, char ** fields) {
  GDEFSTOR_QueryLanguage chain[GDEFSTOR_QUERY_MAX_LANGUAGES];
  GDEFSTOR_ModelCopyVisitor v;
  Spoken spoken;
  CopyHit * hits = NULL;
  size_t n = 0;
  size_t i;
  size_t m;
  GDEFSTOR_Result rc;
  if (count == 0 || count > GDEFSTOR_QUERY_MAX_LANGUAGES || !has_copied(type)) {
    return GDEFSTOR_OK;
  }
  memset(&spoken, 0, sizeof spoken);
  spoken.order = order;
  spoken.count = count;
  memset(&v, 0, sizeof v);
  v.ctx = &spoken;
  v.tag = spoken_tag;
  rc = visit_tags(c, tno, &v);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  m = gdefstor_model_copy_chain(order, count, spoken.tags, spoken.ntags,
      chain);
  if (m == 0) {
    use->read = GDEFSSQL_COPY_SHARED;
    return GDEFSTOR_OK;
  }
  rc = load_copies(c, tno, &hits, &n);
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    const GDEFSTOR_ModelCopy * h = &hits[i].m;
    if (h->ready && !h->dropped && chain_is(h->chain, h->chain_len, chain, m)) {
      *fields = dup(c->b->alloc, (const uint8_t *)h->fields, h->fields_len);
      if (*fields == NULL) {
        rc = GDEFSTOR_ERR_OOM;
        break;
      }
      use->read = GDEFSSQL_COPY_SAVED;
      use->number = h->number;
      use->fields = *fields;
      use->fields_len = h->fields_len;
      break;
    }
  }
  copy_hits_free(c->b->alloc, hits, n);
  return rc;
}

/* The choice for each of @p n types numbered @p tnos, and their texts. */
typedef struct Choices {
  GDEFSSQL_CopyUse * use;
  char ** fields;
  size_t n;
} Choices;

static void choices_free(Cx * c, Choices * ch) {
  size_t i;
  for (i = 0; ch->fields != NULL && i < ch->n; i++) {
    gcu_allocator_free(c->b->alloc, ch->fields[i]);
  }
  gcu_allocator_free(c->b->alloc, ch->fields);
  gcu_allocator_free(c->b->alloc, ch->use);
}

static GDEFSTOR_Result choices_load(Cx * c,
    const GDEFSTOR_Type * const * types, const uint32_t * tnos, size_t n,
    const GDEFSTOR_QueryLanguage * order, size_t count, Choices * ch) {
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  size_t i;
  memset(ch, 0, sizeof *ch);
  ch->n = n;
  ch->use = (GDEFSSQL_CopyUse *)gdefssql_mem0(c->b->alloc,
      n * sizeof *ch->use);
  ch->fields = (char **)gdefssql_mem0(c->b->alloc, n * sizeof *ch->fields);
  if (ch->use == NULL || ch->fields == NULL) {
    return GDEFSTOR_ERR_OOM;
  }
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    rc = copy_choice(c, types[i], tnos[i], order, count, &ch->use[i],
        &ch->fields[i]);
  }
  return rc;
}

static GDEFSTOR_Result run_query(Cx * c, const GDEFSTOR_ModelPlan * plan,
    GDEFSTOR_ModelHits * out) {
  const GDEFSTOR_Allocator * alloc =
      plan->alloc != NULL ? plan->alloc : gcu_allocator_default();
  uint32_t * tnos;
  size_t ntnos = 1 + plan->exists_count;
  size_t i;
  Sb total;
  Sb page;
  St s;
  int row = 0;
  int64_t n = 0;
  size_t cap = 0;
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  Choices choices;
  const GDEFSTOR_Type ** types;
  memset(&choices, 0, sizeof choices);
  tnos = (uint32_t *)gdefssql_mem0(c->b->alloc, ntnos * sizeof *tnos);
  types = (const GDEFSTOR_Type **)gdefssql_mem0(c->b->alloc,
      ntnos * sizeof *types);
  if (tnos == NULL || types == NULL) {
    gcu_allocator_free(c->b->alloc, tnos);
    gcu_allocator_free(c->b->alloc, (void *)types);
    return GDEFSTOR_ERR_OOM;
  }
  types[0] = plan->type;
  for (i = 0; i < plan->exists_count; i++) {
    types[i + 1] = plan->exists_types[i];
  }
  rc = tno_of(c, plan->type, &tnos[0]);
  for (i = 0; rc == GDEFSTOR_OK && i < plan->exists_count; i++) {
    rc = tno_of(c, plan->exists_types[i], &tnos[i + 1]);
  }
  sb_open(&total, c);
  sb_open(&page, c);
  if (rc == GDEFSTOR_OK) {
    rc = choices_load(c, types, tnos, ntnos, plan->query->languages,
        plan->query->language_count, &choices);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_compile_plan(&c->b->d, c->qual, plan, tnos, ntnos,
        choices.use, &total, &page);
  }
  /* The total, over the same snapshot as the page. */
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_open(c, &total, &s);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_step(&s, &row);
    }
    if (rc == GDEFSTOR_OK && !row) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 0, &n, NULL);
    }
    gdefssql_st_close(&s);
    if (rc == GDEFSTOR_OK && n < 0) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    out->total = (uint64_t)n;
  }
  if (rc == GDEFSTOR_OK && !plan->count_only) {
    rc = gdefssql_st_open(c, &page, &s);
    while (rc == GDEFSTOR_OK) {
      int64_t rid = 0;
      const uint8_t * p = NULL;
      size_t len = 0;
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      if ((uint64_t)out->count >= plan->limit) {
        /* More rows than the page: the engine ignored the LIMIT. */
        rc = GDEFSTOR_ERR_INTERNAL;
        break;
      }
      rc = gdefssql_st_int(&s, 0, &rid, NULL);
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
      }
      if (rc == GDEFSTOR_OK && rid <= 0) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
      if (rc == GDEFSTOR_OK && out->count == cap) {
        size_t grown = cap == 0 ? 16 : cap * 2;
        uint64_t * rows = (uint64_t *)gcu_allocator_realloc(alloc, out->rows,
            grown * sizeof *rows);
        char ** pids;
        size_t * lens;
        if (rows != NULL) {
          out->rows = rows;
        }
        pids = (char **)gcu_allocator_realloc(alloc, out->public_ids,
            grown * sizeof *pids);
        if (pids != NULL) {
          out->public_ids = pids;
        }
        lens = (size_t *)gcu_allocator_realloc(alloc, out->public_id_lens,
            grown * sizeof *lens);
        if (lens != NULL) {
          out->public_id_lens = lens;
        }
        if (rows == NULL || pids == NULL || lens == NULL) {
          rc = GDEFSTOR_ERR_OOM;
        } else {
          cap = grown;
        }
      }
      if (rc == GDEFSTOR_OK) {
        char * pid = dup(alloc, p, len);
        if (pid == NULL) {
          rc = GDEFSTOR_ERR_OOM;
        } else {
          out->rows[out->count] = (uint64_t)rid;
          out->public_ids[out->count] = pid;
          out->public_id_lens[out->count] = len;
          out->count += 1;
        }
      }
    }
    gdefssql_st_close(&s);
  }
  gdefssql_sb_free(&total);
  gdefssql_sb_free(&page);
  choices_free(c, &choices);
  gcu_allocator_free(c->b->alloc, (void *)types);
  gcu_allocator_free(c->b->alloc, tnos);
  return rc;
}

/* ---- nested queries ------------------------------------------------------- */

/* The columns before a nested statement's values (compile_internal.h). */
enum {
  NESTED_POS = 0,
  NESTED_PAIRS = 1, /* n1, i1, ... */
  NESTED_LIST_TOTAL = NESTED_PAIRS + 2 * GDEFSTOR_NESTED_MAX_DEPTH,
  NESTED_BASE_TOTAL
};

/* Column @p at as a value of @p slot, its bytes borrowed until the next step;
 * type 0 for NULL. */
static GDEFSTOR_Result nested_value(St * s, unsigned at,
    const GDEFSSQL_NestedSlot * slot, GDEFSTOR_Value * out) {
  GDEFSTOR_Result rc;
  int nul = 0;
  memset(out, 0, sizeof *out);
  if (slot->personal || slot->type == GDEFSTOR_FIELD_TEXT ||
      slot->type == GDEFSTOR_FIELD_REFERENCE) {
    rc = gdefssql_st_bytes(s, at,
        slot->personal ? GDEFSSQL_DATUM_BYTES : GDEFSSQL_DATUM_TEXT,
        &out->bytes, &out->len, &nul);
  } else if (slot->type == GDEFSTOR_FIELD_FLOAT) {
    rc = gdefssql_st_real(s, at, &out->real, &nul);
  } else {
    rc = gdefssql_st_int(s, at, &out->integer, &nul);
  }
  if (rc == GDEFSTOR_OK && !nul) {
    out->type = slot->type;
  }
  return rc;
}

/* The query column of @p slot in the statement's current row, into @p out. */
static GDEFSTOR_Result nested_cell(const GDEFSTOR_Allocator * alloc, St * s,
    const GDEFSSQL_NestedSlot * slot, GDEFSTOR_ModelNestedValue * out) {
  GDEFSTOR_Value v;
  const uint8_t * p = NULL;
  size_t len = 0;
  int nul = 0;
  GDEFSTOR_Result rc =
      nested_value(s, GDEFSSQL_NESTED_FIXED + slot->value_at, slot, &v);
  if (rc == GDEFSTOR_OK) {
    /* Copied now: reading another column may move the bytes. */
    out->value = v;
    out->value.bytes = NULL;
    if (v.len != 0) {
      out->value.bytes = (const uint8_t *)dup(alloc, v.bytes, v.len);
      if (out->value.bytes == NULL) {
        return GDEFSTOR_ERR_OOM;
      }
    }
    if (v.type == GDEFSTOR_FIELD_FLOAT && v.real == 0.0) {
      out->value.real = 0.0; /* -0.0 reads as 0.0, as the reference has it */
    }
  }
  if (slot->language) {
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(s, GDEFSSQL_NESTED_FIXED + slot->language_at,
          GDEFSSQL_DATUM_TEXT, &p, &len, &nul);
    }
    if (rc == GDEFSTOR_OK && !nul && len != 0 && out->value.type != 0) {
      out->language = dup(alloc, p, len);
      if (out->language == NULL) {
        return GDEFSTOR_ERR_OOM;
      }
      out->language_len = len;
    }
  }
  if (slot->personal) {
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(s, GDEFSSQL_NESTED_FIXED + slot->subject_at,
          GDEFSSQL_DATUM_TEXT, &p, &len, &nul);
    }
    if (rc == GDEFSTOR_OK && !nul && out->value.type != 0) {
      out->value.subject = (const uint8_t *)dup(alloc, p, len);
      if (out->value.subject == NULL) {
        return GDEFSTOR_ERR_OOM;
      }
      out->value.subject_len = len;
    }
  }
  return rc;
}

/* The statement's current row: a result row appended to @p out, or the one
 * that only carries a total. */
static GDEFSTOR_Result nested_row(const GDEFSTOR_Allocator * alloc, St * s,
    const GDEFSTOR_NestedQuery * q, const GDEFSSQL_NestedSlot * slots,
    GDEFSTOR_ModelNestedHits * out, size_t * cap) {
  GDEFSTOR_ModelNestedRow row;
  int64_t v = 0;
  int64_t total = 0;
  int nul = 0;
  size_t k;
  GDEFSTOR_Result rc;
  memset(&row, 0, sizeof row);
  rc = gdefssql_st_int(s, NESTED_POS, &v, NULL);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (v < 0) {
    return GDEFSTOR_ERR_CORRUPT;
  }
  row.position = (uint64_t)v;
  for (k = 0; rc == GDEFSTOR_OK && k < GDEFSTOR_NESTED_MAX_DEPTH; k++) {
    int64_t node = 0;
    int64_t item = 0;
    rc = gdefssql_st_int(s, (unsigned)(NESTED_PAIRS + 2 * k), &node, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(s, (unsigned)(NESTED_PAIRS + 2 * k + 1), &item,
          NULL);
    }
    if (rc == GDEFSTOR_OK && node != 0) {
      row.node = (size_t)node;
      row.list_node[k] = (size_t)node;
      row.item[k] = (uint64_t)item;
      row.pair_count = k + 1;
    }
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(s, NESTED_LIST_TOTAL, &v, &nul);
    row.list_total = rc == GDEFSTOR_OK && !nul ? (uint64_t)v : 0;
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(s, NESTED_BASE_TOTAL, &total, &nul);
    if (rc == GDEFSTOR_OK && !nul) {
      if (total < 0) {
        return GDEFSTOR_ERR_CORRUPT;
      }
      out->total = (uint64_t)total;
    }
  }
  if (rc != GDEFSTOR_OK || row.position == 0) {
    return rc;
  }
  if (q->row_budget != 0 && out->count >= q->row_budget) {
    return GDEFSTOR_ERR_BUDGET;
  }
  if (out->count == *cap) {
    size_t grown = *cap == 0 ? 16 : *cap * 2;
    GDEFSTOR_ModelNestedRow * rows =
        (GDEFSTOR_ModelNestedRow *)gcu_allocator_realloc(alloc, out->rows,
            grown * sizeof *rows);
    if (rows == NULL) {
      return GDEFSTOR_ERR_OOM;
    }
    out->rows = rows;
    *cap = grown;
  }
  if (out->column_count != 0) {
    row.values = (GDEFSTOR_ModelNestedValue *)gdefssql_mem0(alloc,
        out->column_count * sizeof *row.values);
    if (row.values == NULL) {
      return GDEFSTOR_ERR_OOM;
    }
  }
  out->rows[out->count] = row;
  out->count += 1;
  for (k = 0; rc == GDEFSTOR_OK && k < out->column_count; k++) {
    /* A column of another list's rows is absent from this one, whatever the
     * result column holds. */
    if (slots[k].home == row.node) {
      rc = nested_cell(alloc, s, &slots[k], &row.values[k]);
    }
  }
  return rc;
}

/* The one data statement of @p plan, over the read @p c holds. */
static GDEFSTOR_Result run_nested(Cx * c, const GDEFSTOR_ModelNestedPlan * plan,
    GDEFSTOR_ModelNestedHits * out) {
  Choices choices = {NULL, NULL, 0};
  const GDEFSTOR_Allocator * alloc =
      plan->alloc != NULL ? plan->alloc : gcu_allocator_default();
  GDEFSSQL_NestedSlot * slots = NULL;
  uint32_t * tnos;
  size_t i;
  size_t cap = 0;
  Sb sb;
  St s;
  int row = 0;
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  tnos = (uint32_t *)gdefssql_mem0(c->b->alloc,
      (plan->type_count + 1) * sizeof *tnos);
  if (tnos == NULL) {
    return GDEFSTOR_ERR_OOM;
  }
  for (i = 0; rc == GDEFSTOR_OK && i < plan->type_count; i++) {
    rc = tno_of(c, plan->types[i], &tnos[i]);
  }
  sb_open(&sb, c);
  if (rc == GDEFSTOR_OK) {
    rc = choices_load(c, plan->types, tnos, plan->type_count,
        plan->query->languages, plan->query->language_count, &choices);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_compile_nested(&c->b->d, c->qual, plan, tnos,
        plan->type_count, choices.use, &sb, &slots);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_open(c, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      rc = nested_row(alloc, &s, plan->query, slots, out, &cap);
    }
    gdefssql_st_close(&s);
  }
  gcu_allocator_free(sb.alloc, slots);
  gdefssql_sb_free(&sb);
  choices_free(c, &choices);
  gcu_allocator_free(c->b->alloc, tnos);
  return rc;
}

static GDEFSTOR_Result m_nested_query(void * ctx, const char * tenant,
    size_t tenant_len, const GDEFSTOR_ModelNestedPlan * plan,
    GDEFSTOR_ModelNestedHits * out) {
  Back * b = (Back *)ctx;
  Rd r;
  GDEFSTOR_Result rc;
  if (plan == NULL || plan->query == NULL || out == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  memset(out, 0, sizeof *out);
  out->column_count = plan->query->column_count;
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = run_nested(r.c, plan, out);
  rc = rd_close(&r, rc);
  if (rc != GDEFSTOR_OK) {
    gdefstor_model_nested_hits_release(plan->alloc != NULL
            ? plan->alloc
            : gcu_allocator_default(),
        out);
  }
  return rc;
}

/* A check of a nested query inside the write @p txn: compiled as a run
 * compiles it, without the copies (which a compiler over a limit drops), and
 * prepared, so a limit the engine finds at prepare is the same answer. */
static GDEFSTOR_Result m_nested_check(void * ctx, void * txn,
    const GDEFSTOR_ModelNestedPlan * plan) {
  Txn * x = (Txn *)txn;
  Back * b = (Back *)ctx;
  Cx * c;
  GDEFSSQL_NestedSlot * slots = NULL;
  uint32_t * tnos;
  size_t i;
  Sb sb;
  St s;
  int failed;
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  if (x == NULL || plan == NULL || plan->query == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  c = &x->cx;
  tnos = (uint32_t *)gdefssql_mem0(b->alloc,
      (plan->type_count + 1) * sizeof *tnos);
  if (tnos == NULL) {
    return GDEFSTOR_ERR_OOM;
  }
  for (i = 0; rc == GDEFSTOR_OK && i < plan->type_count; i++) {
    rc = tno_of(c, plan->types[i], &tnos[i]);
  }
  sb_open(&sb, c);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_compile_nested(&b->d, c->qual, plan, tnos, plan->type_count,
        NULL, &sb, &slots);
  }
  if (rc == GDEFSTOR_OK) {
    /* A refused prepare may end the engine's transaction: in a savepoint of
     * its own it does not. */
    failed = c->failed;
    rc = txn_sql(c, b->check_set);
    if (rc == GDEFSTOR_OK) {
      GDEFSTOR_Result undone;
      rc = gdefssql_st_open(c, &sb, &s);
      if (rc == GDEFSTOR_OK) {
        gdefssql_st_close(&s);
      }
      undone = txn_sql(c, b->check_undo);
      if (undone == GDEFSTOR_OK) {
        undone = txn_sql(c, b->check_drop);
      }
      if (undone != GDEFSTOR_OK) {
        rc = undone;
      } else if (rc == GDEFSTOR_ERR_LIMIT) {
        c->failed = failed;
      }
    }
  }
  gcu_allocator_free(sb.alloc, slots);
  gdefssql_sb_free(&sb);
  gcu_allocator_free(b->alloc, tnos);
  return rc;
}

static GDEFSTOR_Result m_query(void * ctx, const char * tenant,
    size_t tenant_len, const GDEFSTOR_ModelPlan * plan,
    GDEFSTOR_ModelHits * out) {
  Back * b = (Back *)ctx;
  Rd r;
  GDEFSTOR_Result rc;
  if (plan == NULL || out == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  memset(out, 0, sizeof *out);
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = run_query(r.c, plan, out);
  rc = rd_close(&r, rc);
  if (rc != GDEFSTOR_OK) {
    gdefstor_model_hits_release(plan->alloc != NULL ? plan->alloc
                                                    : gcu_allocator_default(),
        out);
  }
  return rc;
}

/* ---- rebuild and dump ----------------------------------------------------- */

/* Every type number, ascending. */
static GDEFSTOR_Result type_numbers(Cx * c, uint32_t ** out, size_t * out_n) {
  Sb sb;
  St s;
  size_t cap = 0;
  int row = 0;
  GDEFSTOR_Result rc;
  *out = NULL;
  *out_n = 0;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "tno");
  from(&sb, "dss_type");
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "tno");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    int64_t v = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = gdefssql_st_int(&s, 0, &v, NULL);
    if (rc == GDEFSTOR_OK && (v <= 0 || v > (int64_t)UINT32_MAX)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    if (rc == GDEFSTOR_OK && *out_n == cap) {
      size_t grown = cap == 0 ? 8 : cap * 2;
      uint32_t * next = (uint32_t *)gcu_allocator_realloc(c->b->alloc, *out,
          grown * sizeof *next);
      if (next == NULL) {
        rc = GDEFSTOR_ERR_OOM;
      } else {
        *out = next;
        cap = grown;
      }
    }
    if (rc == GDEFSTOR_OK) {
      (*out)[(*out_n)++] = (uint32_t)v;
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  if (rc != GDEFSTOR_OK) {
    gcu_allocator_free(c->b->alloc, *out);
    *out = NULL;
    *out_n = 0;
  }
  return rc;
}

static GDEFSTOR_Result delete_all(Cx * c, const char * table) {
  Sb sb;
  GDEFSTOR_Result rc;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "DELETE FROM ");
  gdefssql_sb_table(&sb, table);
  rc = gdefssql_cx_run(c, &sb);
  gdefssql_sb_free(&sb);
  return rc;
}

/* ---- saved language copies ----------------------------------------------- */

/* dss_copy, a row read: a copy and its type. */
static void copy_hits_free(const GDEFSTOR_Allocator * alloc, CopyHit * v,
    size_t n) {
  size_t i;
  for (i = 0; i < n; i++) {
    gcu_allocator_free(alloc, (char *)v[i].m.type);
    gcu_allocator_free(alloc, (char *)v[i].m.chain);
    gcu_allocator_free(alloc, (char *)v[i].m.fields);
  }
  gcu_allocator_free(alloc, v);
}

/* " FROM <table> a0 JOIN dss_type a1 ON a1.tno = a0.tno" */
static void from_typed(Sb * sb, const char * table) {
  from(sb, table);
  gdefssql_sb_kw(sb, " JOIN ");
  gdefssql_sb_table(sb, "dss_type");
  gdefssql_sb_kw(sb, " ");
  gdefssql_sb_ident(sb, "a1");
  gdefssql_sb_kw(sb, " ON ");
  gdefssql_sb_col(sb, "a1", "tno");
  gdefssql_sb_kw(sb, " = ");
  gdefssql_sb_col(sb, "a0", "tno");
}

/* A TEXT column of the statement's row, duplicated. */
static GDEFSTOR_Result st_dup(Cx * c, St * s, unsigned at, const char ** out,
    size_t * out_len) {
  const uint8_t * p = NULL;
  size_t n = 0;
  GDEFSTOR_Result rc = gdefssql_st_bytes(s, at, GDEFSSQL_DATUM_TEXT, &p, &n,
      NULL);
  if (rc == GDEFSTOR_OK) {
    *out = dup(c->b->alloc, p, n);
    *out_len = n;
    rc = *out == NULL ? GDEFSTOR_ERR_OOM : GDEFSTOR_OK;
  }
  return rc;
}

/* The copies of type @p tno, of every type when it is 0, by (tno, cno). */
static GDEFSTOR_Result load_copies(Cx * c, uint32_t tno, CopyHit ** out,
    size_t * out_n) {
  Sb sb;
  St s;
  GDEFSSQL_Datum t = dint(tno);
  CopyHit * v = NULL;
  size_t n = 0;
  size_t cap = 0;
  int row = 0;
  GDEFSTOR_Result rc;
  *out = NULL;
  *out_n = 0;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a1", "name");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "tno");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "cno");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "chain");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "cols");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "cursor");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "ready");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "dropped");
  from_typed(&sb, "dss_copy");
  if (tno != 0) {
    where_eq(&sb, " WHERE ", "tno", &t);
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "tno");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "cno");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    int64_t k[5];
    static const unsigned at[5] = {1, 2, 5, 6, 7};
    CopyHit * h;
    unsigned i;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    if (n == cap) {
      size_t grown = cap == 0 ? 8 : cap * 2;
      CopyHit * next = (CopyHit *)gcu_allocator_realloc(c->b->alloc, v,
          grown * sizeof *next);
      if (next == NULL) {
        rc = GDEFSTOR_ERR_OOM;
        break;
      }
      v = next;
      cap = grown;
    }
    h = &v[n];
    memset(h, 0, sizeof *h);
    n += 1;
    for (i = 0; rc == GDEFSTOR_OK && i < 5; i++) {
      rc = gdefssql_st_int(&s, at[i], &k[i], NULL);
    }
    if (rc == GDEFSTOR_OK && (k[0] <= 0 || k[0] > (int64_t)UINT32_MAX ||
                                 k[1] <= 0 || k[2] < 0)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    if (rc == GDEFSTOR_OK) {
      h->tno = (uint32_t)k[0];
      h->m.number = (uint64_t)k[1];
      h->m.cursor = (uint64_t)k[2];
      h->m.ready = k[3] != 0;
      h->m.dropped = k[4] != 0;
      rc = st_dup(c, &s, 0, &h->m.type, &h->m.type_len);
    }
    if (rc == GDEFSTOR_OK) {
      rc = st_dup(c, &s, 3, &h->m.chain, &h->m.chain_len);
    }
    if (rc == GDEFSTOR_OK) {
      rc = st_dup(c, &s, 4, &h->m.fields, &h->m.fields_len);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  if (rc != GDEFSTOR_OK) {
    copy_hits_free(c->b->alloc, v, n);
    return rc;
  }
  *out = v;
  *out_n = n;
  return GDEFSTOR_OK;
}

static GDEFSTOR_Result visit_wanted(Cx * c,
    const GDEFSTOR_ModelCopyVisitor * visitor) {
  Sb sb;
  St s;
  int row = 0;
  GDEFSTOR_Result rc;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "chain");
  from(&sb, "dss_copywant");
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "chain");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    const uint8_t * p = NULL;
    size_t n = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = visitor->wanted(visitor->ctx, p == NULL ? "" : (const char *)p, n);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

/* The languages of type @p tno, of every type when it is 0. */
static GDEFSTOR_Result visit_tags(Cx * c, uint32_t tno,
    const GDEFSTOR_ModelCopyVisitor * visitor) {
  Sb sb;
  St s;
  GDEFSSQL_Datum t = dint(tno);
  int row = 0;
  GDEFSTOR_Result rc;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a1", "name");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "lang");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "translated");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "source");
  from_typed(&sb, "dss_copylang");
  if (tno != 0) {
    where_eq(&sb, " WHERE ", "tno", &t);
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "tno");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "lang");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    const uint8_t * name = NULL;
    const uint8_t * lang = NULL;
    size_t name_len = 0;
    size_t lang_len = 0;
    int64_t translated = 0;
    int64_t source = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &name, &name_len, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 2, &translated, NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 3, &source, NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &lang, &lang_len,
          NULL);
    }
    if (rc == GDEFSTOR_OK) {
      GDEFSTOR_ModelCopyTag tag;
      memset(&tag, 0, sizeof tag);
      tag.language = lang == NULL ? "" : (const char *)lang;
      tag.language_len = lang_len;
      tag.translated = translated != 0;
      tag.source = source != 0;
      rc = visitor->tag(visitor->ctx,
          name == NULL ? "" : (const char *)name, name_len, &tag);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result m_copy_load(void * ctx, void * txn, const char * tenant,
    size_t tenant_len, const char * type, size_t type_len,
    const GDEFSTOR_ModelCopyVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  CopyHit * v = NULL;
  size_t n = 0;
  size_t i;
  uint32_t tno = 0;
  GDEFSTOR_Result rc;
  if (visitor == NULL || visitor->wanted == NULL || visitor->tag == NULL ||
      visitor->copy == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = visit_wanted(r.c, visitor);
  if (rc == GDEFSTOR_OK && type_len != 0) {
    rc = gdefssql_type_number(r.c, type, type_len, &tno);
  }
  /* A type never declared has no language and no copy. */
  if (rc == GDEFSTOR_OK && (type_len == 0 || tno != 0)) {
    rc = visit_tags(r.c, tno, visitor);
    if (rc == GDEFSTOR_OK) {
      rc = load_copies(r.c, tno, &v, &n);
    }
    for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
      rc = visitor->copy(visitor->ctx, &v[i].m);
    }
    copy_hits_free(b->alloc, v, n);
  }
  return rd_close(&r, rc);
}

static GDEFSTOR_Result m_copy_want(void * ctx, void * txn,
    const GDEFSTOR_ModelText * chains, size_t count) {
  Txn * x = (Txn *)txn;
  size_t i;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || (chains == NULL && count != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = delete_all(&x->cx, "dss_copywant");
  for (i = 0; rc == GDEFSTOR_OK && i < count; i++) {
    Kv kv[1];
    kv[0].col = "chain";
    kv[0].v = dbytes(GDEFSSQL_DATUM_TEXT, chains[i].text, chains[i].len);
    rc = insert(&x->cx, "dss_copywant", kv, 1);
  }
  return rc;
}

/* Set the flags given on language @p lang of type @p tno: never clear one. */
static GDEFSTOR_Result tag_row(Cx * c, uint32_t tno, const char * lang,
    size_t lang_len, int translated, int source) {
  Sb sb;
  St s;
  GDEFSSQL_Datum t = dint(tno);
  GDEFSSQL_Datum l = dbytes(GDEFSSQL_DATUM_TEXT, lang, lang_len);
  int row = 0;
  int64_t had_translated = 0;
  int64_t had_source = 0;
  GDEFSTOR_Result rc;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "translated");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "source");
  from(&sb, "dss_copylang");
  where_eq(&sb, " WHERE ", "tno", &t);
  where_eq(&sb, " AND ", "lang", &l);
  rc = gdefssql_st_open(c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK && row) {
    rc = gdefssql_st_int(&s, 0, &had_translated, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 1, &had_source, NULL);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  if (rc == GDEFSTOR_OK && (!row || (translated && had_translated == 0) ||
                              (source && had_source == 0))) {
    Kv kv[4];
    kv[0].col = "tno";
    kv[0].v = t;
    kv[1].col = "lang";
    kv[1].v = l;
    kv[2].col = "translated";
    kv[2].v = dint(translated || had_translated != 0);
    kv[3].col = "source";
    kv[3].v = dint(source || had_source != 0);
    rc = upsert(c, "dss_copylang", kv, 4, 2);
  }
  return rc;
}

/* The number of a type a copy operation names, which was declared. */
static GDEFSTOR_Result copy_tno(Cx * c, const char * type, size_t type_len,
    uint32_t * out) {
  GDEFSTOR_Result rc = gdefssql_type_number(c, type, type_len, out);
  if (rc == GDEFSTOR_OK && *out == 0) {
    rc = GDEFSTOR_ERR_INTERNAL;
  }
  return rc;
}

static GDEFSTOR_Result m_copy_tag(void * ctx, void * txn, const char * type,
    size_t type_len, const GDEFSTOR_ModelCopyTag * tag) {
  Txn * x = (Txn *)txn;
  uint32_t tno = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || tag == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = copy_tno(&x->cx, type, type_len, &tno);
  if (rc == GDEFSTOR_OK) {
    rc = tag_row(&x->cx, tno, tag->language, tag->language_len,
        tag->translated != 0, tag->source != 0);
  }
  return rc;
}

static GDEFSTOR_Result m_copy_number(void * ctx, void * txn,
    uint64_t * out_number) {
  Txn * x = (Txn *)txn;
  (void)ctx;
  if (x == NULL || out_number == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  return gdefssql_cx_counter(&x->cx, GDEFSSQL_COUNTER_COPY, out_number);
}

static GDEFSTOR_Result m_copy_put(void * ctx, void * txn,
    const GDEFSTOR_ModelCopy * copy) {
  Txn * x = (Txn *)txn;
  uint32_t tno = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || copy == NULL || !fits(copy->number) ||
      !fits(copy->cursor)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = copy_tno(&x->cx, copy->type, copy->type_len, &tno);
  if (rc == GDEFSTOR_OK) {
    Kv kv[7];
    kv[0].col = "tno";
    kv[0].v = dint(tno);
    kv[1].col = "cno";
    kv[1].v = dint((int64_t)copy->number);
    kv[2].col = "chain";
    kv[2].v = dbytes(GDEFSSQL_DATUM_TEXT, copy->chain, copy->chain_len);
    kv[3].col = "cols";
    kv[3].v = dbytes(GDEFSSQL_DATUM_TEXT, copy->fields, copy->fields_len);
    kv[4].col = "cursor";
    kv[4].v = dint((int64_t)copy->cursor);
    kv[5].col = "ready";
    kv[5].v = dint(copy->ready != 0);
    kv[6].col = "dropped";
    kv[6].v = dint(copy->dropped != 0);
    rc = upsert(&x->cx, "dss_copy", kv, 7, 2);
  }
  return rc;
}

/* DELETE FROM <table> WHERE cno = ? AND ent <op> ? */
static GDEFSTOR_Result delete_rows(Cx * c, const char * table, uint64_t number,
    const char * op, uint64_t ent) {
  Sb sb;
  GDEFSSQL_Datum n = dint((int64_t)number);
  GDEFSSQL_Datum e = dint((int64_t)ent);
  GDEFSTOR_Result rc;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "DELETE FROM ");
  gdefssql_sb_table(&sb, table);
  bare_eq(&sb, " WHERE ", "cno", &n);
  gdefssql_sb_kw(&sb, " AND ");
  gdefssql_sb_ident(&sb, "ent");
  gdefssql_sb_kw(&sb, op);
  gdefssql_sb_param(&sb, &e);
  rc = gdefssql_cx_run(c, &sb);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result m_copy_remove(void * ctx, void * txn, const char * type,
    size_t type_len, uint64_t number) {
  Txn * x = (Txn *)txn;
  uint32_t tno = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || !fits(number)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = copy_tno(&x->cx, type, type_len, &tno);
  if (rc == GDEFSTOR_OK) {
    Sb sb;
    GDEFSSQL_Datum t = dint(tno);
    GDEFSSQL_Datum n = dint((int64_t)number);
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "DELETE FROM ");
    gdefssql_sb_table(&sb, "dss_copy");
    bare_eq(&sb, " WHERE ", "tno", &t);
    bare_eq(&sb, " AND ", "cno", &n);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  return rc;
}

/* A growing array of row numbers. */
typedef struct Rids {
  uint64_t * v;
  size_t n;
  size_t cap;
} Rids;

static GDEFSTOR_Result rids_add(Cx * c, Rids * r, uint64_t rid) {
  if (r->n == r->cap) {
    size_t grown = r->cap == 0 ? 64 : r->cap * 2;
    uint64_t * next = (uint64_t *)gcu_allocator_realloc(c->b->alloc, r->v,
        grown * sizeof *next);
    if (next == NULL) {
      return GDEFSTOR_ERR_OOM;
    }
    r->v = next;
    r->cap = grown;
  }
  r->v[r->n++] = rid;
  return GDEFSTOR_OK;
}

static GDEFSTOR_Result m_copy_records(void * ctx, void * txn,
    const char * type, size_t type_len, uint64_t after, size_t max,
    const GDEFSTOR_ModelVisitor * visitor) {
  Txn * x = (Txn *)txn;
  Rids r;
  uint32_t tno = 0;
  size_t i;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || visitor == NULL || !fits(after)) {
    return GDEFSTOR_ERR_INVALID;
  }
  memset(&r, 0, sizeof r);
  rc = copy_tno(&x->cx, type, type_len, &tno);
  if (rc == GDEFSTOR_OK) {
    Sb sb;
    St s;
    char t[GDEFSSQL_NAME_CAP];
    GDEFSSQL_Datum zero = dint(0);
    GDEFSSQL_Datum from_rid = dint((int64_t)after);
    int row = 0;
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "rid");
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_ENTITY, 0);
    from(&sb, t);
    gdefssql_sb_kw(&sb, " WHERE ");
    gdefssql_sb_col(&sb, "a0", "rev");
    gdefssql_sb_kw(&sb, " > ");
    gdefssql_sb_param(&sb, &zero);
    gdefssql_sb_kw(&sb, " AND ");
    gdefssql_sb_col(&sb, "a0", "rid");
    gdefssql_sb_kw(&sb, " > ");
    gdefssql_sb_param(&sb, &from_rid);
    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "rid");
    gdefssql_sb_kw(&sb, " LIMIT ");
    gdefssql_sb_int(&sb, fits(max) ? (int64_t)max : INT64_MAX);
    gdefssql_sb_kw(&sb, " OFFSET ");
    gdefssql_sb_int(&sb, 0);
    rc = gdefssql_st_open(&x->cx, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      int64_t rid = 0;
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      rc = gdefssql_st_int(&s, 0, &rid, NULL);
      if (rc == GDEFSTOR_OK) {
        rc = rids_add(&x->cx, &r, (uint64_t)rid);
      }
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
  }
  for (i = 0; rc == GDEFSTOR_OK && i < r.n; i++) {
    rc = visit_entities(&x->cx, tno, r.v[i], visitor);
  }
  gcu_allocator_free(x->b->alloc, r.v);
  return rc;
}

/* Whether column @p col of group @p grp has a copy column, of type
 * *out_type. */
static int copy_column(const GDEFSSQL_Cat * cat, uint32_t grp, uint32_t col,
    int * out_type) {
  size_t i;
  for (i = 0; i < cat->nrows; i++) {
    const GDEFSSQL_CatRow * r = &cat->rows[i];
    if (r->role == GDEFSSQL_ROLE_COPY_VALUE && r->grp == grp &&
        r->col == col) {
      *out_type = r->kind;
      return 1;
    }
  }
  return 0;
}

/* Insert one row of a copy into its group's copy table. */
static GDEFSTOR_Result insert_copy_row(Cx * c, uint32_t tno,
    const GDEFSSQL_Cat * cat, uint64_t row, const GDEFSTOR_ModelCopyRow * r) {
  size_t cap = 3 + 2 * r->value_count;
  Kv * kv;
  char (*names)[GDEFSSQL_NAME_CAP];
  uint8_t ** folds;
  size_t n = 0;
  size_t k;
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  char t[GDEFSSQL_NAME_CAP];
  if (!fits(r->number) || !fits(r->item) || r->item == 0 ||
      (r->values == NULL && r->value_count != 0)) {
    return GDEFSTOR_ERR_INTERNAL;
  }
  kv = (Kv *)gdefssql_mem0(c->b->alloc, cap * sizeof *kv);
  names = (char (*)[GDEFSSQL_NAME_CAP])gdefssql_mem0(c->b->alloc,
      cap * sizeof *names);
  folds = (uint8_t **)gdefssql_mem0(c->b->alloc,
      (r->value_count + 1) * sizeof *folds);
  if (kv == NULL || names == NULL || folds == NULL) {
    rc = GDEFSTOR_ERR_OOM;
  } else {
    kv[n].col = "cno";
    kv[n++].v = dint((int64_t)r->number);
    kv[n].col = "ent";
    kv[n++].v = dint((int64_t)row);
    kv[n].col = "item";
    kv[n++].v = dint((int64_t)r->item);
  }
  for (k = 0; rc == GDEFSTOR_OK && k < r->value_count; k++) {
    const GDEFSTOR_Value * v = &r->values[k];
    int type = 0;
    if (v->type == 0) {
      continue;
    }
    if (!copy_column(cat, r->group, (uint32_t)k, &type) || type != v->type ||
        (v->bytes == NULL && v->len != 0)) {
      rc = GDEFSTOR_ERR_INTERNAL;
      break;
    }
    gdefssql_name_column(names[n], (uint32_t)k, GDEFSSQL_COLUMN_VALUE);
    kv[n].col = names[n];
    gdefssql_value_datum(v, &kv[n].v);
    n += 1;
    if (gdefssql_has_folded(type, 0)) {
      size_t len = 0;
      rc = gdefstor_text_fold(c->b->alloc, v->bytes, v->len, &folds[k], &len);
      if (rc == GDEFSTOR_OK) {
        gdefssql_name_column(names[n], (uint32_t)k, GDEFSSQL_COLUMN_FOLDED);
        kv[n].col = names[n];
        kv[n].v = dbytes(GDEFSSQL_DATUM_TEXT, folds[k], len);
        n += 1;
      }
    }
  }
  if (rc == GDEFSTOR_OK) {
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_COPY, r->group);
    rc = insert(c, t, kv, n);
  }
  for (k = 0; folds != NULL && k < r->value_count; k++) {
    gcu_allocator_free(c->b->alloc, folds[k]);
  }
  gcu_allocator_free(c->b->alloc, folds);
  gcu_allocator_free(c->b->alloc, names);
  gcu_allocator_free(c->b->alloc, kv);
  return rc;
}

static GDEFSTOR_Result m_copy_write(void * ctx, void * txn,
    const GDEFSTOR_Type * type, uint64_t row, const uint64_t * numbers,
    size_t number_count, const GDEFSTOR_ModelCopyRow * rows,
    size_t row_count) {
  Txn * x = (Txn *)txn;
  const char * name = NULL;
  size_t name_len = 0;
  uint32_t tno = 0;
  GDEFSSQL_Cat cat;
  size_t i;
  size_t k;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || type == NULL || !fits(row) ||
      (numbers == NULL && number_count != 0) ||
      (rows == NULL && row_count != 0) ||
      gdefstor_type_name(type, &name, &name_len) != GDEFSTOR_OK) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = copy_tno(&x->cx, name, name_len, &tno);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_cat_load(&x->cx, tno, &cat);
  }
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  for (i = 0; rc == GDEFSTOR_OK && i < cat.nrows; i++) {
    char t[GDEFSSQL_NAME_CAP];
    if (cat.rows[i].role != GDEFSSQL_ROLE_COPY) {
      continue;
    }
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_COPY, cat.rows[i].grp);
    for (k = 0; rc == GDEFSTOR_OK && k < number_count; k++) {
      rc = delete_rows(&x->cx, t, numbers[k], " = ", row);
    }
  }
  for (i = 0; rc == GDEFSTOR_OK && i < row_count; i++) {
    rc = insert_copy_row(&x->cx, tno, &cat, row, &rows[i]);
  }
  gdefssql_cat_free(&cat);
  return rc;
}

/* The entity rows copy table @p table holds of copy @p number, the first
 * @p max + 1 of them by row, added to @p out (an entity's rows are together). */
static GDEFSTOR_Result copy_entities(Cx * c, const char * table,
    uint64_t number, size_t max, Rids * out) {
  Sb sb;
  St s;
  GDEFSSQL_Datum n = dint((int64_t)number);
  int row = 0;
  GDEFSTOR_Result rc;
  sb_open(&sb, c);
  /* Limited in the statement: a client may hold a whole result, and a copy
   * has a row for every item of every record. */
  gdefssql_sb_kw(&sb, "SELECT DISTINCT ");
  gdefssql_sb_col(&sb, "a0", "ent");
  from(&sb, table);
  where_eq(&sb, " WHERE ", "cno", &n);
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "ent");
  gdefssql_sb_kw(&sb, " LIMIT ");
  gdefssql_sb_int(&sb, max < INT64_MAX ? (int64_t)max + 1 : INT64_MAX);
  gdefssql_sb_kw(&sb, " OFFSET ");
  gdefssql_sb_int(&sb, 0);
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    int64_t ent = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = gdefssql_st_int(&s, 0, &ent, NULL);
    if (rc == GDEFSTOR_OK && ent <= 0) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    if (rc == GDEFSTOR_OK) {
      rc = rids_add(c, out, (uint64_t)ent);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static int rid_cmp(const void * a, const void * b) {
  uint64_t x = *(const uint64_t *)a;
  uint64_t y = *(const uint64_t *)b;
  return x < y ? -1 : (x > y ? 1 : 0);
}

static GDEFSTOR_Result m_copy_purge(void * ctx, void * txn,
    const GDEFSTOR_Type * type, uint64_t number, size_t max,
    size_t * out_purged, int * out_more) {
  Txn * x = (Txn *)txn;
  const char * name = NULL;
  size_t name_len = 0;
  uint32_t tno = 0;
  GDEFSSQL_Cat cat;
  Rids r;
  size_t i;
  size_t n = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || type == NULL || out_purged == NULL || out_more == NULL ||
      !fits(number) || max == 0 ||
      gdefstor_type_name(type, &name, &name_len) != GDEFSTOR_OK) {
    return GDEFSTOR_ERR_INVALID;
  }
  *out_purged = 0;
  *out_more = 0;
  memset(&r, 0, sizeof r);
  rc = copy_tno(&x->cx, name, name_len, &tno);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_cat_load(&x->cx, tno, &cat);
  }
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  for (i = 0; rc == GDEFSTOR_OK && i < cat.nrows; i++) {
    char t[GDEFSSQL_NAME_CAP];
    if (cat.rows[i].role != GDEFSSQL_ROLE_COPY) {
      continue;
    }
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_COPY, cat.rows[i].grp);
    rc = copy_entities(&x->cx, t, number, max, &r);
  }
  if (rc == GDEFSTOR_OK && r.n > 0) {
    qsort(r.v, r.n, sizeof *r.v, rid_cmp);
    for (i = 0; i < r.n; i++) {
      if (n == 0 || r.v[n - 1] != r.v[i]) {
        r.v[n++] = r.v[i];
      }
    }
    *out_more = n > max;
    *out_purged = n > max ? max : n;
    for (i = 0; rc == GDEFSTOR_OK && i < cat.nrows; i++) {
      char t[GDEFSSQL_NAME_CAP];
      if (cat.rows[i].role != GDEFSSQL_ROLE_COPY) {
        continue;
      }
      gdefssql_name_table(t, tno, GDEFSSQL_ROLE_COPY, cat.rows[i].grp);
      rc = delete_rows(&x->cx, t, number, " <= ", r.v[*out_purged - 1]);
    }
  }
  gdefssql_cat_free(&cat);
  gcu_allocator_free(x->b->alloc, r.v);
  return rc;
}

/* One column of a copy table. */
typedef struct CopyCol {
  uint32_t col;
  int type;
} CopyCol;

/* The rows group @p grp's table holds of copy @p hit. */
static GDEFSTOR_Result dump_copy_group(Cx * c, const CopyHit * hit,
    const GDEFSSQL_Cat * cat, uint32_t grp,
    const GDEFSTOR_ModelVisitor * visitor) {
  Sb sb;
  St s;
  GDEFSSQL_Datum n = dint((int64_t)hit->m.number);
  char t[GDEFSSQL_NAME_CAP];
  CopyCol * cols;
  GDEFSTOR_Value * vals;
  size_t ncols = 0;
  size_t width = 0;
  size_t i;
  int row = 0;
  GDEFSTOR_Result rc;
  cols = (CopyCol *)gdefssql_mem0(c->b->alloc, cat->nrows * sizeof *cols);
  if (cols == NULL) {
    return GDEFSTOR_ERR_OOM;
  }
  for (i = 0; i < cat->nrows; i++) {
    const GDEFSSQL_CatRow * r = &cat->rows[i];
    if (r->role == GDEFSSQL_ROLE_COPY_VALUE && r->grp == grp) {
      cols[ncols].col = r->col;
      cols[ncols++].type = r->kind;
      if ((size_t)r->col + 1 > width) {
        width = (size_t)r->col + 1;
      }
    }
  }
  vals = (GDEFSTOR_Value *)gdefssql_mem0(c->b->alloc, width * sizeof *vals);
  if (vals == NULL) {
    gcu_allocator_free(c->b->alloc, cols);
    return GDEFSTOR_ERR_OOM;
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "ent");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "item");
  for (i = 0; i < ncols; i++) {
    char name[GDEFSSQL_NAME_CAP];
    gdefssql_name_column(name, cols[i].col, GDEFSSQL_COLUMN_VALUE);
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", name);
  }
  gdefssql_name_table(t, hit->tno, GDEFSSQL_ROLE_COPY, grp);
  from(&sb, t);
  where_eq(&sb, " WHERE ", "cno", &n);
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "ent");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "item");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelCopyRow out;
    int64_t ent = 0;
    int64_t item = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = gdefssql_st_int(&s, 0, &ent, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 1, &item, NULL);
    }
    for (i = 0; rc == GDEFSTOR_OK && i < ncols; i++) {
      GDEFSSQL_NestedSlot slot;
      memset(&slot, 0, sizeof slot);
      slot.type = cols[i].type;
      rc = nested_value(&s, (unsigned)(2 + i), &slot, &vals[cols[i].col]);
    }
    if (rc == GDEFSTOR_OK) {
      memset(&out, 0, sizeof out);
      out.number = hit->m.number;
      out.group = grp;
      out.item = (uint64_t)item;
      out.values = vals;
      out.value_count = width;
      rc = visitor->copy_row(visitor->ctx, &hit->m, (uint64_t)ent, &out);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  gcu_allocator_free(c->b->alloc, vals);
  gcu_allocator_free(c->b->alloc, cols);
  return rc;
}

/* Every copy that is not dropped, each before its rows. */
static GDEFSTOR_Result dump_copies(Cx * c,
    const GDEFSTOR_ModelVisitor * visitor) {
  CopyHit * v = NULL;
  size_t n = 0;
  size_t i;
  size_t k;
  GDEFSTOR_Result rc = load_copies(c, 0, &v, &n);
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    GDEFSSQL_Cat cat;
    if (v[i].m.dropped) {
      continue;
    }
    if (visitor->copy != NULL) {
      rc = visitor->copy(visitor->ctx, &v[i].m);
    }
    if (rc == GDEFSTOR_OK && visitor->copy_row != NULL) {
      rc = gdefssql_cat_load(c, v[i].tno, &cat);
      for (k = 0; rc == GDEFSTOR_OK && k < cat.nrows; k++) {
        if (cat.rows[k].role == GDEFSSQL_ROLE_COPY) {
          rc = dump_copy_group(c, &v[i], &cat, cat.rows[k].grp, visitor);
        }
      }
      gdefssql_cat_free(&cat);
    }
  }
  copy_hits_free(c->b->alloc, v, n);
  return rc;
}

/* The languages of type @p tno again, from its revisions and each entity's
 * source: a rebuild's. */
static GDEFSTOR_Result rebuild_tags(Cx * c, uint32_t tno) {
  typedef struct Tag {
    char * lang;
    size_t len;
    int translated;
    int source;
  } Tag;
  Tag * v = NULL;
  size_t n = 0;
  size_t cap = 0;
  size_t i;
  Sb sb;
  St s;
  char e[GDEFSSQL_NAME_CAP];
  char r[GDEFSSQL_NAME_CAP];
  int row = 0;
  GDEFSTOR_Result rc;
  gdefssql_name_table(e, tno, GDEFSSQL_ROLE_ENTITY, 0);
  gdefssql_name_table(r, tno, GDEFSSQL_ROLE_REVISION, 0);
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "langs");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a1", "srclang");
  from(&sb, r);
  gdefssql_sb_kw(&sb, " JOIN ");
  gdefssql_sb_table(&sb, e);
  gdefssql_sb_kw(&sb, " ");
  gdefssql_sb_ident(&sb, "a1");
  gdefssql_sb_kw(&sb, " ON ");
  gdefssql_sb_col(&sb, "a1", "rid");
  gdefssql_sb_kw(&sb, " = ");
  gdefssql_sb_col(&sb, "a0", "rid");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    const uint8_t * langs = NULL;
    const uint8_t * source = NULL;
    size_t langs_len = 0;
    size_t source_len = 0;
    char * held = NULL;
    size_t at = 0;
    size_t k;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &langs, &langs_len,
        NULL);
    if (rc == GDEFSTOR_OK) {
      held = dup(c->b->alloc, langs, langs_len);
      rc = held == NULL ? GDEFSTOR_ERR_OOM : GDEFSTOR_OK;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &source, &source_len,
          NULL);
    }
    /* The source, then every language of the revision's list. */
    for (k = 0; rc == GDEFSTOR_OK && k <= langs_len + 1; k++) {
      const char * lang;
      size_t len;
      int is_source = k == 0;
      if (is_source) {
        lang = (const char *)source;
        len = source_len;
      } else {
        size_t end = k - 1;
        if (end != langs_len && held[end] != ',') {
          continue;
        }
        lang = held + at;
        len = end - at;
        at = end + 1;
        if (same(lang, len, (const char *)source, source_len)) {
          continue;
        }
      }
      if (len == 0) {
        continue;
      }
      for (i = 0; i < n && !same(v[i].lang, v[i].len, lang, len); i++) {
      }
      if (i == n) {
        if (n == cap) {
          size_t grown = cap == 0 ? 8 : cap * 2;
          Tag * next = (Tag *)gcu_allocator_realloc(c->b->alloc, v,
              grown * sizeof *next);
          if (next == NULL) {
            rc = GDEFSTOR_ERR_OOM;
            break;
          }
          v = next;
          cap = grown;
        }
        memset(&v[n], 0, sizeof v[n]);
        v[n].lang = dup(c->b->alloc, lang, len);
        v[n].len = len;
        if (v[n].lang == NULL) {
          rc = GDEFSTOR_ERR_OOM;
          break;
        }
        n += 1;
      }
      v[i].translated |= !is_source;
      v[i].source |= is_source;
    }
    gcu_allocator_free(c->b->alloc, held);
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  for (i = 0; i < n; i++) {
    if (rc == GDEFSTOR_OK) {
      rc = tag_row(c, tno, v[i].lang, v[i].len, v[i].translated, v[i].source);
    }
    gcu_allocator_free(c->b->alloc, v[i].lang);
  }
  gcu_allocator_free(c->b->alloc, v);
  return rc;
}

/* What a rebuild collects of each entity: its row, public id and newest
 * state. */
typedef struct REnt {
  uint64_t rid;
  char * pid;
  size_t pid_len;
  int pub;
  int del;
} REnt;

typedef struct RCollect {
  const GDEFSTOR_Allocator * alloc;
  REnt * v;
  size_t n;
  size_t cap;
  GDEFSTOR_Result rc;
} RCollect;

static GDEFSTOR_Result r_entity(void * ctx, const GDEFSTOR_ModelEntity * e) {
  RCollect * r = (RCollect *)ctx;
  if (r->n == r->cap) {
    size_t grown = r->cap == 0 ? 16 : r->cap * 2;
    REnt * next = (REnt *)gcu_allocator_realloc(r->alloc, r->v,
        grown * sizeof *next);
    if (next == NULL) {
      return GDEFSTOR_ERR_OOM;
    }
    r->v = next;
    r->cap = grown;
  }
  memset(&r->v[r->n], 0, sizeof r->v[r->n]);
  r->v[r->n].rid = e->row;
  r->v[r->n].pid = dup(r->alloc, e->public_id, e->public_id_len);
  if (r->v[r->n].pid == NULL) {
    return GDEFSTOR_ERR_OOM;
  }
  r->v[r->n].pid_len = e->public_id_len;
  r->n += 1;
  return GDEFSTOR_OK;
}

static GDEFSTOR_Result r_state(void * ctx, uint64_t row,
    const GDEFSTOR_ModelState * s) {
  RCollect * r = (RCollect *)ctx;
  size_t lo = 0;
  size_t hi = r->n;
  /* Entities ascend by row, and states arrive by (row, seq): the last one
   * written for a row is its newest. */
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (r->v[mid].rid < row) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo == r->n || r->v[lo].rid != row) {
    return GDEFSTOR_ERR_CORRUPT;
  }
  r->v[lo].pub = s->published != 0;
  r->v[lo].del = s->deleted != 0;
  return GDEFSTOR_OK;
}

static void collect_free(RCollect * r) {
  size_t i;
  for (i = 0; i < r->n; i++) {
    gcu_allocator_free(r->alloc, r->v[i].pid);
  }
  gcu_allocator_free(r->alloc, r->v);
  memset(r, 0, sizeof *r);
}

/* The open versions of one entity's group, copied: an insert may not be made
 * while the statement that reads them is open (executor.h). */
typedef struct RItem {
  GDEFSTOR_ModelItem it; /* its values and language point into `bytes` */
  GDEFSTOR_Value * values;
  uint8_t * bytes;
} RItem;

typedef struct RItems {
  const GDEFSTOR_Allocator * alloc;
  RItem * v;
  size_t n;
  size_t cap;
} RItems;

static void items_free(RItems * r) {
  size_t i;
  for (i = 0; i < r->n; i++) {
    gcu_allocator_free(r->alloc, r->v[i].values);
    gcu_allocator_free(r->alloc, r->v[i].bytes);
  }
  gcu_allocator_free(r->alloc, r->v);
  memset(r, 0, sizeof *r);
}

/* Copy @p n bytes of @p p to @p at, and point @p p at the copy. */
static uint8_t * keep(uint8_t * at, const uint8_t ** p, size_t n) {
  if (n > 0) {
    memcpy(at, *p, n);
  }
  *p = at;
  return at + n;
}

static GDEFSTOR_Result r_item(void * ctx, uint64_t row,
    const GDEFSTOR_ModelItem * it) {
  RItems * r = (RItems *)ctx;
  RItem * out;
  size_t need = it->language_len;
  size_t k;
  uint8_t * at;
  const uint8_t * lang = (const uint8_t *)it->language;
  (void)row;
  if (r->n == r->cap) {
    size_t grown = r->cap == 0 ? 8 : r->cap * 2;
    RItem * next = (RItem *)gcu_allocator_realloc(r->alloc, r->v,
        grown * sizeof *next);
    if (next == NULL) {
      return GDEFSTOR_ERR_OOM;
    }
    r->v = next;
    r->cap = grown;
  }
  for (k = 0; k < it->value_count; k++) {
    need += it->values[k].len + it->values[k].subject_len;
  }
  out = &r->v[r->n];
  out->it = *it;
  out->values = (GDEFSTOR_Value *)gdefssql_mem0(r->alloc,
      (it->value_count + 1) * sizeof *out->values);
  out->bytes = (uint8_t *)gdefssql_mem0(r->alloc, need + 1);
  if (out->values == NULL || out->bytes == NULL) {
    gcu_allocator_free(r->alloc, out->values);
    gcu_allocator_free(r->alloc, out->bytes);
    return GDEFSTOR_ERR_OOM;
  }
  at = keep(out->bytes, &lang, it->language_len);
  out->it.language = (const char *)lang;
  for (k = 0; k < it->value_count; k++) {
    out->values[k] = it->values[k];
    at = keep(at, &out->values[k].bytes, out->values[k].len);
    at = keep(at, &out->values[k].subject, out->values[k].subject_len);
  }
  out->it.values = out->values;
  r->n += 1;
  return GDEFSTOR_OK;
}

/* Rebuild tN_cG from tN_gG's open versions, an entity at a time: the rows are
 * read here and written back with their texts folded, which SQL cannot do. */
static GDEFSTOR_Result rebuild_group(Cx * c, uint32_t tno,
    const GDEFSSQL_Cat * cat, const GDEFSSQL_CatGroup * g,
    const RCollect * ents) {
  char t[GDEFSSQL_NAME_CAP];
  size_t i;
  size_t k;
  GDEFSTOR_Result rc;
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_CURRENT, g->grp);
  rc = delete_all(c, t);
  for (i = 0; rc == GDEFSTOR_OK && i < ents->n; i++) {
    RItems items;
    GDEFSTOR_ModelVisitor v;
    memset(&items, 0, sizeof items);
    items.alloc = c->b->alloc;
    memset(&v, 0, sizeof v);
    v.ctx = &items;
    v.item = r_item;
    rc = visit_items(c, tno, g, 1, ents->v[i].rid, 0, "", 0, 1, &v);
    for (k = 0; rc == GDEFSTOR_OK && k < items.n; k++) {
      rc = insert_version(c, tno, cat, &items.v[k].it, ents->v[i].rid,
          items.v[k].it.valid_from, 0);
    }
    items_free(&items);
  }
  return rc;
}

static GDEFSTOR_Result rebuild_type(Cx * c, uint32_t tno) {
  RCollect col;
  GDEFSTOR_ModelVisitor v;
  GDEFSSQL_Cat cat;
  char t[GDEFSSQL_NAME_CAP];
  size_t i;
  GDEFSTOR_Result rc;
  memset(&col, 0, sizeof col);
  col.alloc = c->b->alloc;
  memset(&v, 0, sizeof v);
  v.ctx = &col;
  v.entity = r_entity;
  v.state = r_state;
  /* What the truth says, read before anything derived is touched: the
   * entity rows (their newest state is not read from tN_n) and states. */
  {
    Sb sb;
    St s;
    int row = 0;
    sb_open(&sb, c);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "rid");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "pid");
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_ENTITY, 0);
    from(&sb, t);
    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "rid");
    rc = gdefssql_st_open(c, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      GDEFSTOR_ModelEntity e;
      int64_t rid = 0;
      const uint8_t * p = NULL;
      size_t n = 0;
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      rc = gdefssql_st_int(&s, 0, &rid, NULL);
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      }
      if (rc == GDEFSTOR_OK && rid <= 0) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
      if (rc == GDEFSTOR_OK) {
        memset(&e, 0, sizeof e);
        e.row = (uint64_t)rid;
        e.public_id = p == NULL ? "" : (const char *)p;
        e.public_id_len = n;
        rc = r_entity(&col, &e);
      }
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_OK) {
    rc = visit_states(c, tno, 0, &v);
  }
  if (rc == GDEFSTOR_OK) {
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_NOW, 0);
    rc = delete_all(c, t);
  }
  for (i = 0; rc == GDEFSTOR_OK && i < col.n; i++) {
    Kv kv[3];
    kv[0].col = "rid";
    kv[0].v = dint((int64_t)col.v[i].rid);
    kv[1].col = "pub";
    kv[1].v = dint(col.v[i].pub);
    kv[2].col = "del";
    kv[2].v = dint(col.v[i].del);
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_NOW, 0);
    rc = insert(c, t, kv, 3);
    if (rc == GDEFSTOR_OK) {
      kv[0].col = "pid";
      kv[0].v = dbytes(GDEFSSQL_DATUM_TEXT, col.v[i].pid, col.v[i].pid_len);
      kv[1].col = "rid";
      kv[1].v = dint((int64_t)col.v[i].rid);
      kv[2].col = "tno";
      kv[2].v = dint(tno);
      rc = insert(c, "dss_entity", kv, 3);
    }
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_cat_load(c, tno, &cat);
    for (i = 0; rc == GDEFSTOR_OK && i < cat.ngroups; i++) {
      rc = rebuild_group(c, tno, &cat, &cat.groups[i], &col);
    }
    gdefssql_cat_free(&cat);
  }
  collect_free(&col);
  return rc;
}

static GDEFSTOR_Result m_rebuild(void * ctx, void * txn) {
  Txn * x = (Txn *)txn;
  uint32_t * tnos = NULL;
  size_t n = 0;
  size_t i;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = type_numbers(&x->cx, &tnos, &n);
  if (rc == GDEFSTOR_OK) {
    rc = delete_all(&x->cx, "dss_entity");
  }
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    rc = rebuild_type(&x->cx, tnos[i]);
  }
  if (rc == GDEFSTOR_OK) {
    rc = delete_all(&x->cx, "dss_copylang");
  }
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    rc = rebuild_tags(&x->cx, tnos[i]);
  }
  gcu_allocator_free(x->b->alloc, tnos);
  return rc;
}

static GDEFSTOR_Result dump_types(Cx * c, const GDEFSTOR_ModelVisitor * v) {
  Sb sb;
  St s;
  int row = 0;
  GDEFSTOR_Result rc;
  if (v->type == NULL) {
    return GDEFSTOR_OK;
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "name");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "decl");
  from(&sb, "dss_type");
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "tno");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    const uint8_t * name = NULL;
    size_t name_len = 0;
    const uint8_t * text = NULL;
    size_t text_len = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &name, &name_len, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_BYTES, &text, &text_len,
          NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = v->type(v->ctx, name == NULL ? "" : (const char *)name, name_len,
          text == NULL ? (const uint8_t *)"" : text, text_len);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result m_dump(void * ctx, const char * tenant,
    size_t tenant_len, int which, const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  uint32_t * tnos = NULL;
  size_t n = 0;
  size_t i;
  int truth = which == GDEFSTOR_MODEL_TRUTH;
  GDEFSTOR_Result rc;
  if (visitor == NULL ||
      (which != GDEFSTOR_MODEL_TRUTH && which != GDEFSTOR_MODEL_CURRENT &&
          which != GDEFSTOR_MODEL_COPIES)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  if (which == GDEFSTOR_MODEL_COPIES) {
    return rd_close(&r, dump_copies(r.c, visitor));
  }
  if (truth) {
    int seen = 0;
    rc = dump_types(r.c, visitor);
    if (rc == GDEFSTOR_OK && visitor->draft != NULL) {
      rc = visit_drafts(r.c, NULL, 0, NULL, 0, visitor, &seen);
    }
    if (rc == GDEFSTOR_OK) {
      rc = sys_dump(r.c, visitor);
    }
  }
  if (rc == GDEFSTOR_OK) {
    rc = type_numbers(r.c, &tnos, &n);
  }
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    rc = visit_entities(r.c, tnos[i], 0, visitor);
    if (rc == GDEFSTOR_OK && truth) {
      rc = visit_revisions(r.c, tnos[i], 0, visitor);
    }
    if (rc == GDEFSTOR_OK && truth) {
      rc = visit_states(r.c, tnos[i], 0, visitor);
    }
    if (rc == GDEFSTOR_OK) {
      rc = visit_all_items(r.c, tnos[i], truth, 0, 0, NULL, 0, visitor);
    }
    if (rc == GDEFSTOR_OK && truth && visitor->blind != NULL) {
      int blind = 0;
      rc = has_blind(r.c, tnos[i], &blind);
      if (rc == GDEFSTOR_OK && blind) {
        rc = visit_blinds(r.c, tnos[i], 0, NULL, 0, visitor);
      }
    }
  }
  gcu_allocator_free(b->alloc, tnos);
  return rd_close(&r, rc);
}

/* ---- what the port checks a write against ---------------------------------- */

static GDEFSTOR_Result m_type_list(void * ctx, void * txn, const char * tenant,
    size_t tenant_len, const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  GDEFSTOR_Result rc;
  if (visitor == NULL || visitor->type == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  return rd_close(&r, dump_types(r.c, visitor));
}

static GDEFSTOR_Result m_draft_list(void * ctx, void * txn,
    const char * tenant, size_t tenant_len, const char * type, size_t type_len,
    const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  int seen = 0;
  GDEFSTOR_Result rc;
  if (type == NULL || visitor == NULL || visitor->draft == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = visit_drafts(r.c, NULL, 0, type, type_len, visitor, &seen);
  return rd_close(&r, rc);
}

/* The values of column @p column in the current table of group @p grp of type
 * @p tno, with the entity holding each and whether it is deleted. */
static GDEFSTOR_Result visit_references(Cx * c, uint32_t tno, uint32_t grp,
    uint32_t column, GDEFSTOR_ModelReferenceFn fn, void * fn_ctx) {
  char t[GDEFSSQL_NAME_CAP];
  char col[GDEFSSQL_NAME_CAP];
  Sb sb;
  St s;
  int row = 0;
  GDEFSTOR_Result rc;
  gdefssql_name_column(col, column, 0);
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a1", "pid");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a2", "del");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", col);
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_CURRENT, grp);
  from(&sb, t);
  gdefssql_sb_kw(&sb, " JOIN ");
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_ENTITY, 0);
  gdefssql_sb_table(&sb, t);
  gdefssql_sb_kw(&sb, " ");
  gdefssql_sb_ident(&sb, "a1");
  gdefssql_sb_kw(&sb, " ON ");
  gdefssql_sb_col(&sb, "a1", "rid");
  gdefssql_sb_kw(&sb, " = ");
  gdefssql_sb_col(&sb, "a0", "ent");
  gdefssql_sb_kw(&sb, " JOIN ");
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_NOW, 0);
  gdefssql_sb_table(&sb, t);
  gdefssql_sb_kw(&sb, " ");
  gdefssql_sb_ident(&sb, "a2");
  gdefssql_sb_kw(&sb, " ON ");
  gdefssql_sb_col(&sb, "a2", "rid");
  gdefssql_sb_kw(&sb, " = ");
  gdefssql_sb_col(&sb, "a0", "ent");
  gdefssql_sb_kw(&sb, " WHERE ");
  gdefssql_sb_col(&sb, "a0", col);
  gdefssql_sb_kw(&sb, " IS NOT NULL");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelReference ref;
    const uint8_t * p = NULL;
    size_t n = 0;
    int64_t del = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    memset(&ref, 0, sizeof ref);
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
    ref.public_id = p == NULL ? "" : (const char *)p;
    ref.public_id_len = n;
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 1, &del, NULL);
      ref.deleted = del != 0;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 2, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
      ref.value = p == NULL ? "" : (const char *)p;
      ref.value_len = n;
    }
    if (rc == GDEFSTOR_OK) {
      rc = fn(fn_ctx, &ref);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result m_reference_values(void * ctx, void * txn,
    const char * tenant, size_t tenant_len, const GDEFSTOR_Type * type,
    size_t field, GDEFSTOR_ModelReferenceFn fn, void * fn_ctx) {
  Back * b = (Back *)ctx;
  GDEFSTOR_FieldInfo f;
  GDEFSSQL_Cat cat;
  const char * name = NULL;
  size_t name_len = 0;
  uint32_t tno = 0;
  uint32_t grp;
  int found = 0;
  Rd r;
  GDEFSTOR_Result rc;
  memset(&f, 0, sizeof f);
  f.size = sizeof f;
  if (type == NULL || fn == NULL ||
      gdefstor_type_name(type, &name, &name_len) != GDEFSTOR_OK ||
      gdefstor_type_field(type, field, &f) != GDEFSTOR_OK ||
      f.type != GDEFSTOR_FIELD_REFERENCE ||
      (f.flags & GDEFSTOR_FIELD_PERSONAL) != 0) {
    return GDEFSTOR_ERR_INVALID;
  }
  grp = (f.flags & GDEFSTOR_FIELD_MULTIPLE) != 0 ? f.group : f.in_group;
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = gdefssql_type_number(r.c, name, name_len, &tno);
  if (rc == GDEFSTOR_OK && tno != 0) {
    rc = gdefssql_cat_load(r.c, tno, &cat);
    if (rc == GDEFSTOR_OK) {
      const GDEFSSQL_CatGroup * g = gdefssql_cat_group(&cat, grp);
      size_t i;
      for (i = 0; g != NULL && i < g->ncols; i++) {
        found |= g->cols[i].col == f.column;
      }
    }
    gdefssql_cat_free(&cat);
  }
  if (rc == GDEFSTOR_OK && found) {
    rc = visit_references(r.c, tno, grp, f.column, fn, fn_ctx);
  }
  return rd_close(&r, rc);
}

static GDEFSTOR_Result m_index_state(void * ctx, const char * tenant,
    size_t tenant_len, const GDEFSTOR_Type * type, size_t field,
    int * out_state) {
  Back * b = (Back *)ctx;
  GDEFSTOR_FieldInfo f;
  const char * name = NULL;
  size_t name_len = 0;
  uint32_t tno = 0;
  int state = GDEFSTOR_INDEX_INDEXING;
  Rd r;
  GDEFSTOR_Result rc;
  memset(&f, 0, sizeof f);
  f.size = sizeof f;
  if (b == NULL || type == NULL || out_state == NULL ||
      gdefstor_type_name(type, &name, &name_len) != GDEFSTOR_OK ||
      gdefstor_type_field(type, field, &f) != GDEFSTOR_OK ||
      f.type == GDEFSTOR_FIELD_GROUP) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (r.empty) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = gdefssql_type_number(r.c, name, name_len, &tno);
  if (rc == GDEFSTOR_OK && tno == 0) {
    rc = GDEFSTOR_ERR_INVALID;
  }
  if (rc == GDEFSTOR_OK) {
    int multiple = (f.flags & GDEFSTOR_FIELD_MULTIPLE) != 0;
    rc = gdefssql_index_state(r.c, tno, multiple ? f.group : f.in_group,
        multiple ? 0 : f.column, &state);
  }
  if (rc == GDEFSTOR_ERR_INVALID) {
    GDEFSTOR_Result end = rd_close(&r, GDEFSTOR_OK);
    return end == GDEFSTOR_OK ? GDEFSTOR_ERR_INVALID : end;
  }
  rc = rd_close(&r, rc);
  if (rc == GDEFSTOR_OK) {
    *out_state = state;
  }
  return rc;
}

/* The history lookup: the blind table by its (fld, mac) index, each row with
 * its entity's public id and its version's vto. */
static GDEFSTOR_Result m_blind_history(void * ctx, const char * tenant,
    size_t tenant_len, const GDEFSTOR_Type * type, size_t field,
    const uint8_t * mac, GDEFSTOR_ModelBlindFn fn, void * fn_ctx) {
  Back * b = (Back *)ctx;
  GDEFSTOR_FieldInfo f;
  GDEFSSQL_Cat cat;
  uint32_t tno = 0;
  uint32_t grp;
  int found = 0;
  Rd r;
  GDEFSTOR_Result rc;
  memset(&f, 0, sizeof f);
  f.size = sizeof f;
  if (b == NULL || type == NULL || mac == NULL || fn == NULL ||
      gdefstor_type_field(type, field, &f) != GDEFSTOR_OK ||
      f.type == GDEFSTOR_FIELD_GROUP) {
    return GDEFSTOR_ERR_INVALID;
  }
  grp = (f.flags & GDEFSTOR_FIELD_MULTIPLE) != 0 ? f.group : f.in_group;
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = tno_of(r.c, type, &tno);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_cat_load(r.c, tno, &cat);
    found = rc == GDEFSTOR_OK && cat_blind(&cat) &&
            gdefssql_cat_group(&cat, grp) != NULL;
    gdefssql_cat_free(&cat);
  }
  if (rc == GDEFSTOR_OK && found) {
    char t[GDEFSSQL_NAME_CAP];
    Sb sb;
    St s;
    GDEFSSQL_Datum fld = dint(f.id);
    GDEFSSQL_Datum m = dbytes(GDEFSSQL_DATUM_BYTES, mac,
        GDEFSTOR_BLIND_MAC_BYTES);
    int row = 0;
    sb_open(&sb, r.c);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "ent");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a1", "pid");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "item");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "vfrom");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a2", "vto");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "subject");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "kid");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "norm");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "lang");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a1", "srclang");
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_BLIND, 0);
    from(&sb, t);
    gdefssql_sb_kw(&sb, " JOIN ");
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_ENTITY, 0);
    gdefssql_sb_table(&sb, t);
    gdefssql_sb_kw(&sb, " ");
    gdefssql_sb_ident(&sb, "a1");
    gdefssql_sb_kw(&sb, " ON ");
    gdefssql_sb_col(&sb, "a1", "rid");
    gdefssql_sb_kw(&sb, " = ");
    gdefssql_sb_col(&sb, "a0", "ent");
    gdefssql_sb_kw(&sb, " JOIN ");
    gdefssql_name_table(t, tno, GDEFSSQL_ROLE_GROUP, grp);
    gdefssql_sb_table(&sb, t);
    gdefssql_sb_kw(&sb, " ");
    gdefssql_sb_ident(&sb, "a2");
    gdefssql_sb_kw(&sb, " ON ");
    gdefssql_sb_col(&sb, "a2", "ent");
    gdefssql_sb_kw(&sb, " = ");
    gdefssql_sb_col(&sb, "a0", "ent");
    gdefssql_sb_kw(&sb, " AND ");
    gdefssql_sb_col(&sb, "a2", "lang");
    gdefssql_sb_kw(&sb, " = ");
    gdefssql_sb_col(&sb, "a0", "lang");
    gdefssql_sb_kw(&sb, " AND ");
    gdefssql_sb_col(&sb, "a2", "item");
    gdefssql_sb_kw(&sb, " = ");
    gdefssql_sb_col(&sb, "a0", "item");
    gdefssql_sb_kw(&sb, " AND ");
    gdefssql_sb_col(&sb, "a2", "vfrom");
    gdefssql_sb_kw(&sb, " = ");
    gdefssql_sb_col(&sb, "a0", "vfrom");
    where_eq(&sb, " WHERE ", "fld", &fld);
    where_eq(&sb, " AND ", "mac", &m);
    rc = gdefssql_st_open(r.c, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      GDEFSTOR_ModelBlindHit h;
      int64_t v[3];
      int64_t vto = 0;
      int64_t kid = 0;
      int64_t norm = 0;
      int nul = 0;
      const uint8_t * p = NULL;
      size_t n = 0;
      unsigned i;
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      memset(&h, 0, sizeof h);
      rc = gdefssql_st_int(&s, 0, &v[0], NULL);
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
        h.public_id = p == NULL ? "" : (const char *)p;
        h.public_id_len = n;
      }
      for (i = 2; rc == GDEFSTOR_OK && i < 4; i++) {
        rc = gdefssql_st_int(&s, i, &v[i - 1], NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 4, &vto, &nul);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 5, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
        h.subject = p;
        h.subject_len = n;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 6, &kid, NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 7, &norm, NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 8, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
        h.language = (const char *)p;
        h.language_len = n;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 9, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
        h.source_language = (const char *)p;
        h.source_language_len = n;
      }
      if (rc == GDEFSTOR_OK &&
          (v[0] <= 0 || v[1] <= 0 || v[2] <= 0 || (!nul && vto <= 0) ||
              kid < 0 || kid > (int64_t)UINT32_MAX || norm < 0 ||
              norm > (int64_t)UINT32_MAX)) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
      if (rc != GDEFSTOR_OK) {
        break;
      }
      h.row = (uint64_t)v[0];
      h.item = (uint64_t)v[1];
      h.valid_from = (uint64_t)v[2];
      h.valid_to = nul ? 0 : (uint64_t)vto;
      h.key_id = (uint32_t)kid;
      h.version = (uint32_t)norm;
      rc = fn(fn_ctx, &h);
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_ERR_INVALID) {
    GDEFSTOR_Result end = rd_close(&r, GDEFSTOR_OK);
    return end == GDEFSTOR_OK ? GDEFSTOR_ERR_INVALID : end;
  }
  return rd_close(&r, rc);
}

/* The subject lookup: every subject column the catalog records (role
 * SUBJECT), each read through its index tN_jG_C on the truth table. The
 * blind table is not read. */
static GDEFSTOR_Result m_subject_lookup(void * ctx, const char * tenant,
    size_t tenant_len, const uint8_t * subject, size_t subject_len,
    GDEFSTOR_ModelSubjectFn fn, void * fn_ctx) {
  Back * b = (Back *)ctx;
  CatHit * cols = NULL;
  size_t ncols = 0;
  size_t i;
  char * type = NULL;
  size_t type_len = 0;
  uint32_t type_tno = 0;
  Rd r;
  GDEFSTOR_Result rc;
  if (b == NULL || fn == NULL || (subject == NULL && subject_len != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = cat_rows(r.c, GDEFSSQL_ROLE_SUBJECT, &cols, &ncols);
  for (i = 0; rc == GDEFSTOR_OK && i < ncols; i++) {
    char t[GDEFSSQL_NAME_CAP];
    char col[GDEFSSQL_NAME_CAP];
    Sb sb;
    St s;
    GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, subject, subject_len);
    int row = 0;
    if (type == NULL || type_tno != cols[i].tno) {
      gcu_allocator_free(b->alloc, type);
      type = NULL;
      rc = type_name(r.c, cols[i].tno, &type, &type_len);
      type_tno = cols[i].tno;
      if (rc != GDEFSTOR_OK) {
        break;
      }
    }
    sb_open(&sb, r.c);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "ent");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a1", "pid");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "item");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "vfrom");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "vto");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "lang");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a1", "srclang");
    gdefssql_name_table(t, cols[i].tno, GDEFSSQL_ROLE_GROUP, cols[i].grp);
    from(&sb, t);
    gdefssql_sb_kw(&sb, " JOIN ");
    gdefssql_name_table(t, cols[i].tno, GDEFSSQL_ROLE_ENTITY, 0);
    gdefssql_sb_table(&sb, t);
    gdefssql_sb_kw(&sb, " ");
    gdefssql_sb_ident(&sb, "a1");
    gdefssql_sb_kw(&sb, " ON ");
    gdefssql_sb_col(&sb, "a1", "rid");
    gdefssql_sb_kw(&sb, " = ");
    gdefssql_sb_col(&sb, "a0", "ent");
    gdefssql_name_column(col, cols[i].col, 1);
    where_eq(&sb, " WHERE ", col, &v);
    rc = gdefssql_st_open(r.c, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      GDEFSTOR_ModelSubjectHit h;
      int64_t k[3];
      int64_t vto = 0;
      int nul = 0;
      const uint8_t * p = NULL;
      size_t n = 0;
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      memset(&h, 0, sizeof h);
      rc = gdefssql_st_int(&s, 0, &k[0], NULL);
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
        h.public_id = p == NULL ? "" : (const char *)p;
        h.public_id_len = n;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 2, &k[1], NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 3, &k[2], NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 4, &vto, &nul);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 5, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
        h.language = (const char *)p;
        h.language_len = n;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 6, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
        h.source_language = (const char *)p;
        h.source_language_len = n;
      }
      if (rc == GDEFSTOR_OK &&
          (k[0] <= 0 || k[1] <= 0 || k[2] <= 0 || (!nul && vto <= 0))) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
      if (rc != GDEFSTOR_OK) {
        break;
      }
      h.type = type;
      h.type_len = type_len;
      h.row = (uint64_t)k[0];
      h.group = cols[i].grp;
      h.column = cols[i].col;
      h.item = (uint64_t)k[1];
      h.valid_from = (uint64_t)k[2];
      h.valid_to = nul ? 0 : (uint64_t)vto;
      rc = fn(fn_ctx, &h);
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
  }
  gcu_allocator_free(b->alloc, type);
  gcu_allocator_free(b->alloc, cols);
  return rd_close(&r, rc);
}

/* Erasure's data-store step: every type's blind rows of the subject, by the
 * blind table's subject index. */
static GDEFSTOR_Result m_blind_delete(void * ctx, void * txn,
    const uint8_t * subject, size_t subject_len) {
  Txn * x = (Txn *)txn;
  CatHit * tables = NULL;
  size_t n = 0;
  size_t i;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || (subject == NULL && subject_len != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = cat_rows(&x->cx, GDEFSSQL_ROLE_BLIND, &tables, &n);
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    char t[GDEFSSQL_NAME_CAP];
    GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, subject, subject_len);
    Sb sb;
    gdefssql_name_table(t, tables[i].tno, GDEFSSQL_ROLE_BLIND, 0);
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "DELETE FROM ");
    gdefssql_sb_table(&sb, t);
    bare_eq(&sb, " WHERE ", "subject", &v);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  gcu_allocator_free(x->b->alloc, tables);
  return rc;
}

/* A blind row put back (gdefstor_blind_put(), story S6c), for a version the
 * port found: the row the version already has for the field is deleted
 * first, so a rebuild run twice leaves one. */
static GDEFSTOR_Result m_blind_put(void * ctx, void * txn,
    const GDEFSTOR_Type * type, uint64_t row, const GDEFSTOR_ModelBlind * bl) {
  Txn * x = (Txn *)txn;
  GDEFSSQL_Cat cat;
  uint32_t tno = 0;
  int blind = 0;
  char t[GDEFSSQL_NAME_CAP];
  GDEFSTOR_Result rc;
  (void)ctx;
  (void)type;
  if (x == NULL || bl == NULL || bl->mac == NULL || !fits(row) ||
      !fits(bl->item) || !fits(bl->valid_from) ||
      (bl->subject == NULL && bl->subject_len != 0) || bl->language == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = entity_tno(&x->cx, row, &tno);
  if (rc == GDEFSTOR_ERR_INVALID) {
    rc = GDEFSTOR_ERR_INTERNAL;
  }
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  rc = gdefssql_cat_load(&x->cx, tno, &cat);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  blind = cat_blind(&cat);
  gdefssql_cat_free(&cat);
  if (!blind) {
    /* A type declared before the blind table existed, as in insert_blinds. */
    return GDEFSTOR_ERR_UNSUPPORTED;
  }
  gdefssql_name_table(t, tno, GDEFSSQL_ROLE_BLIND, 0);
  {
    GDEFSSQL_Datum ent = dint((int64_t)row);
    GDEFSSQL_Datum item = dint((int64_t)bl->item);
    GDEFSSQL_Datum from_rev = dint((int64_t)bl->valid_from);
    GDEFSSQL_Datum fld = dint(bl->field);
    GDEFSSQL_Datum lang = dbytes(GDEFSSQL_DATUM_TEXT, bl->language,
        bl->language_len);
    Sb sb;
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "DELETE FROM ");
    gdefssql_sb_table(&sb, t);
    bare_eq(&sb, " WHERE ", "ent", &ent);
    bare_eq(&sb, " AND ", "item", &item);
    bare_eq(&sb, " AND ", "vfrom", &from_rev);
    bare_eq(&sb, " AND ", "lang", &lang);
    bare_eq(&sb, " AND ", "fld", &fld);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_OK) {
    rc = insert_blind(&x->cx, t, row, bl, bl->valid_from);
  }
  return rc;
}

/* ---- records, counters and the outbox (story S6a) ------------------------ */

/* The tenant tables dss_record (ns, rkey) -> body; dss_seq (kind, name) ->
 * last, kept; dss_outbox (stream, seq) -> pid, fmt, body, lease, fails,
 * parked; dss_outbox_id pid -> (stream, seq). Every one is truth: rebuild
 * never touches them. */

static GDEFSTOR_Result taken_note(Txn * x, const char * name, size_t len,
    uint64_t value) {
  size_t i;
  for (i = 0; i < x->ntaken; i++) {
    if (same(x->taken[i].name, x->taken[i].len, name, len)) {
      if (value > x->taken[i].value) {
        x->taken[i].value = value;
      }
      return GDEFSTOR_OK;
    }
  }
  if (x->ntaken == x->captaken) {
    size_t grown = x->captaken == 0 ? 4 : x->captaken * 2;
    Taken * next = (Taken *)gcu_allocator_realloc(x->b->alloc, x->taken,
        grown * sizeof *next);
    if (next == NULL) {
      return GDEFSTOR_ERR_OOM;
    }
    x->taken = next;
    x->captaken = grown;
  }
  x->taken[x->ntaken].name = dup(x->b->alloc, name, len);
  if (x->taken[x->ntaken].name == NULL) {
    return GDEFSTOR_ERR_OOM;
  }
  x->taken[x->ntaken].len = len;
  x->taken[x->ntaken].value = value;
  x->ntaken += 1;
  return GDEFSTOR_OK;
}

/* A counter's (last, kept), or *out_found 0. */
static GDEFSTOR_Result seq_read(Cx * c, int kind, const char * name,
    size_t len, int * out_found, int64_t * out_last, int64_t * out_kept) {
  Sb sb;
  St s;
  GDEFSSQL_Datum k = dint(kind);
  GDEFSSQL_Datum n = dbytes(GDEFSSQL_DATUM_TEXT, name, len);
  int row = 0;
  GDEFSTOR_Result rc;
  *out_found = 0;
  *out_last = 0;
  *out_kept = 0;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "last");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "kept");
  from(&sb, "dss_seq");
  where_eq(&sb, " WHERE ", "kind", &k);
  where_eq(&sb, " AND ", "name", &n);
  rc = gdefssql_st_open(c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK && row) {
    rc = gdefssql_st_int(&s, 0, out_last, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 1, out_kept, NULL);
    }
    if (rc == GDEFSTOR_OK && (*out_last < 0 || *out_kept < 0)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    *out_found = rc == GDEFSTOR_OK;
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

/* Set column @p col ("last" or "kept") of a counter to @p v: an UPDATE of
 * the row there is, or an INSERT of one with the other column 0. */
static GDEFSTOR_Result seq_write(Cx * c, int kind, const char * name,
    size_t len, int exists, const char * col, int64_t v) {
  GDEFSSQL_Datum k = dint(kind);
  GDEFSSQL_Datum n = dbytes(GDEFSSQL_DATUM_TEXT, name, len);
  GDEFSSQL_Datum d = dint(v);
  GDEFSTOR_Result rc;
  Sb sb;
  if (!exists) {
    Kv kv[4];
    int last = strcmp(col, "last") == 0;
    kv[0].col = "kind";
    kv[0].v = k;
    kv[1].col = "name";
    kv[1].v = n;
    kv[2].col = "last";
    kv[2].v = dint(last ? v : 0);
    kv[3].col = "kept";
    kv[3].v = dint(last ? 0 : v);
    return insert(c, "dss_seq", kv, 4);
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "UPDATE ");
  gdefssql_sb_table(&sb, "dss_seq");
  gdefssql_sb_kw(&sb, " SET ");
  gdefssql_sb_ident(&sb, col);
  gdefssql_sb_kw(&sb, " = ");
  gdefssql_sb_param(&sb, &d);
  bare_eq(&sb, " WHERE ", "kind", &k);
  bare_eq(&sb, " AND ", "name", &n);
  rc = gdefssql_cx_run(c, &sb);
  gdefssql_sb_free(&sb);
  return rc;
}

/* Every counter value the write took, as its counter's floor. */
static GDEFSTOR_Result keep_floors(Txn * x) {
  size_t i;
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  for (i = 0; rc == GDEFSTOR_OK && i < x->ntaken; i++) {
    int found = 0;
    int64_t last = 0;
    int64_t kept = 0;
    rc = seq_read(&x->cx, GDEFSTOR_MODEL_COUNTER, x->taken[i].name,
        x->taken[i].len, &found, &last, &kept);
    if (rc == GDEFSTOR_OK && (!found || (uint64_t)kept < x->taken[i].value)) {
      rc = seq_write(&x->cx, GDEFSTOR_MODEL_COUNTER, x->taken[i].name,
          x->taken[i].len, found, "kept", (int64_t)x->taken[i].value);
    }
  }
  return rc;
}

/* An abort: everything since the write's savepoint is undone, and then, when
 * the write took counter values, those are kept as floors and committed, so
 * that no value is handed out twice. With no counter taken it is a plain
 * rollback. The connection is still held throughout, so no other writer of
 * the tenant comes between the undo and the floors on an engine with one
 * writer (SQLite); documentation/sql.md says what is left on Postgres. */
static GDEFSTOR_Result keep_or_rollback(Txn * x) {
  Back * b = x->b;
  GDEFSTOR_Result rc;
  if (x->ntaken == 0) {
    return txn_sql(&x->cx, b->d.rollback);
  }
  rc = txn_sql(&x->cx, b->sp_undo);
  if (rc == GDEFSTOR_OK) {
    rc = keep_floors(x);
  }
  if (rc == GDEFSTOR_OK) {
    rc = txn_sql(&x->cx, b->d.commit);
  }
  if (rc != GDEFSTOR_OK) {
    txn_sql(&x->cx, b->d.rollback);
    x->cx.failed = 1;
  }
  return rc;
}

/* After a commit the engine refused, the transaction is gone: the floors in
 * a transaction of their own, on the same connection. */
static void keep_fresh(Txn * x) {
  Back * b = x->b;
  GDEFSTOR_Result rc;
  if (x->ntaken == 0) {
    return;
  }
  rc = txn_sql(&x->cx, b->d.begin_write);
  if (rc == GDEFSTOR_OK) {
    rc = keep_floors(x);
    if (rc == GDEFSTOR_OK) {
      rc = txn_sql(&x->cx, b->d.commit);
    }
    if (rc != GDEFSTOR_OK) {
      txn_sql(&x->cx, b->d.rollback);
    }
  }
  x->cx.failed = 1;
}

static GDEFSTOR_Result m_counter_next(void * ctx, void * txn, int kind,
    const char * name, size_t name_len, uint64_t * out_value) {
  Txn * x = (Txn *)txn;
  int found = 0;
  int64_t last = 0;
  int64_t kept = 0;
  int64_t base;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || name == NULL || out_value == NULL ||
      (kind != GDEFSTOR_MODEL_COUNTER && kind != GDEFSTOR_MODEL_STREAM)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = seq_read(&x->cx, kind, name, name_len, &found, &last, &kept);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  base = last > kept ? last : kept;
  if (base == INT64_MAX) {
    return GDEFSTOR_ERR_LIMIT;
  }
  rc = seq_write(&x->cx, kind, name, name_len, found, "last", base + 1);
  if (rc == GDEFSTOR_OK && kind == GDEFSTOR_MODEL_COUNTER) {
    /* Noted before it is handed out: an abort keeps it (keep_or_rollback). */
    rc = taken_note(x, name, name_len, (uint64_t)(base + 1));
  }
  if (rc == GDEFSTOR_OK) {
    *out_value = (uint64_t)(base + 1);
  }
  return rc;
}

static GDEFSTOR_Result m_counter_get(void * ctx, const char * tenant,
    size_t tenant_len, int kind, const char * name, size_t name_len,
    uint64_t * out_value) {
  Back * b = (Back *)ctx;
  Rd r;
  int found = 0;
  int64_t last = 0;
  int64_t kept = 0;
  GDEFSTOR_Result rc;
  if (name == NULL || out_value == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (!r.empty) {
    rc = seq_read(r.c, kind, name, name_len, &found, &last, &kept);
    rc = rd_close(&r, rc);
  }
  if (rc == GDEFSTOR_OK) {
    *out_value = (uint64_t)last;
  }
  return rc;
}

/* The `last` of the counters @p names[at, at + n) of @p kind, in one
 * statement, into @p out_values, which is left 0 for one with no row. */
static GDEFSTOR_Result seq_read_many(Cx * c, int kind,
    const char * const * names, const size_t * name_lens, size_t n,
    uint64_t * out_values) {
  Sb sb;
  St s;
  GDEFSSQL_Datum k = dint(kind);
  GDEFSTOR_Result rc;
  size_t i;
  int row = 0;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "name");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "last");
  from(&sb, "dss_seq");
  where_eq(&sb, " WHERE ", "kind", &k);
  gdefssql_sb_kw(&sb, " AND ");
  gdefssql_sb_col(&sb, "a0", "name");
  gdefssql_sb_kw(&sb, " IN (");
  for (i = 0; i < n; i++) {
    GDEFSSQL_Datum d = dbytes(GDEFSSQL_DATUM_TEXT, names[i], name_lens[i]);
    if (i != 0) {
      gdefssql_sb_kw(&sb, ", ");
    }
    gdefssql_sb_param(&sb, &d);
  }
  gdefssql_sb_kw(&sb, ")");
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    const uint8_t * p = NULL;
    size_t len = 0;
    int nul = 0;
    int64_t last = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    rc = gdefssql_st_int(&s, 1, &last, NULL);
    if (rc == GDEFSTOR_OK) {
      /* Read after the number: a later column may move these bytes. */
      rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &len, &nul);
    }
    if (rc == GDEFSTOR_OK && (nul || last < 0)) {
      rc = GDEFSTOR_ERR_CORRUPT;
    }
    for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
      if (same(names[i], name_lens[i], (const char *)p, len)) {
        out_values[i] = (uint64_t)last;
      }
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

/* Names in one statement, within what a dialect may bind. */
enum { COUNTERS_PER_STATEMENT = 500 };

static GDEFSTOR_Result m_counter_get_many(void * ctx, const char * tenant,
    size_t tenant_len, int kind, const char * const * names,
    const size_t * name_lens, size_t count, uint64_t * out_values) {
  Back * b = (Back *)ctx;
  Rd r;
  size_t at;
  size_t per = COUNTERS_PER_STATEMENT;
  GDEFSTOR_Result rc;
  if (names == NULL || name_lens == NULL || out_values == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  if (b->d.max_binds != 0 && per > b->d.max_binds - 1) {
    per = b->d.max_binds - 1;
  }
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (!r.empty) {
    for (at = 0; rc == GDEFSTOR_OK && at < count; at += per) {
      rc = seq_read_many(r.c, kind, names + at, name_lens + at,
          count - at < per ? count - at : per, out_values + at);
    }
    rc = rd_close(&r, rc);
  }
  return rc;
}

static GDEFSTOR_Result m_record_put(void * ctx, void * txn,
    const GDEFSTOR_ModelRecord * r) {
  Txn * x = (Txn *)txn;
  Kv kv[4];
  (void)ctx;
  if (x == NULL || r == NULL || r->ns == NULL || r->key == NULL ||
      (r->bytes == NULL && r->len != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  kv[0].col = "ns";
  kv[0].v = dbytes(GDEFSSQL_DATUM_TEXT, r->ns, r->ns_len);
  kv[1].col = "rkey";
  kv[1].v = dbytes(GDEFSSQL_DATUM_TEXT, r->key, r->key_len);
  kv[2].col = "body";
  kv[2].v = dbytes(GDEFSSQL_DATUM_BYTES, r->bytes, r->len);
  kv[3].col = "stamp";
  kv[3].v = dbytes(GDEFSSQL_DATUM_TEXT, r->schema, r->schema_len);
  return upsert(&x->cx, "dss_record", kv, 4, 2);
}

/* SELECT the body of record (ns, key); *out_found 0 when none, else the
 * statement is left open on its row for the caller to read and close. */
static GDEFSTOR_Result record_open(Cx * c, Sb * sb, St * s, const char * ns,
    size_t ns_len, const char * key, size_t key_len, int * out_found) {
  GDEFSSQL_Datum n = dbytes(GDEFSSQL_DATUM_TEXT, ns, ns_len);
  GDEFSSQL_Datum k = dbytes(GDEFSSQL_DATUM_TEXT, key, key_len);
  GDEFSTOR_Result rc;
  *out_found = 0;
  sb_open(sb, c);
  gdefssql_sb_kw(sb, "SELECT ");
  gdefssql_sb_col(sb, "a0", "body");
  gdefssql_sb_kw(sb, ", ");
  gdefssql_sb_col(sb, "a0", "stamp");
  from(sb, "dss_record");
  where_eq(sb, " WHERE ", "ns", &n);
  where_eq(sb, " AND ", "rkey", &k);
  rc = gdefssql_st_open(c, sb, s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(s, out_found);
  }
  return rc;
}

static GDEFSTOR_Result m_record_delete(void * ctx, void * txn, const char * ns,
    size_t ns_len, const char * key, size_t key_len, int * out_deleted) {
  Txn * x = (Txn *)txn;
  Sb sb;
  St s;
  int found = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || ns == NULL || key == NULL || out_deleted == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = record_open(&x->cx, &sb, &s, ns, ns_len, key, key_len, &found);
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  if (rc == GDEFSTOR_OK && found) {
    GDEFSSQL_Datum n = dbytes(GDEFSSQL_DATUM_TEXT, ns, ns_len);
    GDEFSSQL_Datum k = dbytes(GDEFSSQL_DATUM_TEXT, key, key_len);
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "DELETE FROM ");
    gdefssql_sb_table(&sb, "dss_record");
    bare_eq(&sb, " WHERE ", "ns", &n);
    bare_eq(&sb, " AND ", "rkey", &k);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_OK) {
    *out_deleted = found;
  }
  return rc;
}

static GDEFSTOR_Result m_record_get(void * ctx, void * txn,
    const char * tenant, size_t tenant_len, const char * ns, size_t ns_len,
    const char * key, size_t key_len, const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  Sb sb;
  St s;
  int found = 0;
  GDEFSTOR_Result rc;
  if (ns == NULL || key == NULL || visitor == NULL || visitor->record == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, (Txn *)txn, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = record_open(r.c, &sb, &s, ns, ns_len, key, key_len, &found);
  if (rc == GDEFSTOR_OK && found) {
    GDEFSTOR_ModelRecord out;
    memset(&out, 0, sizeof out);
    out.ns = ns;
    out.ns_len = ns_len;
    out.key = key;
    out.key_len = key_len;
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_BYTES, &out.bytes, &out.len,
        NULL);
    if (rc == GDEFSTOR_OK) {
      const uint8_t * p = NULL;
      rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &out.schema_len,
          NULL);
      out.schema = p == NULL ? "" : (const char *)p;
    }
    if (rc == GDEFSTOR_OK) {
      rc = visitor->record(visitor->ctx, &out);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rd_close(&r, rc);
}

/* Records in key order: of one namespace, when @p ns is set, and whose key
 * begins with @p prefix, from @p offset, at most @p limit; or (NULL) every
 * record of the tenant. The prefix is a range on the key, whose bytes are
 * all below 0x7f (model.h), so its upper bound is the prefix with its last
 * byte one higher. */
static GDEFSTOR_Result visit_records(Cx * c, const char * ns, size_t ns_len,
    const char * prefix, size_t prefix_len, uint64_t offset, size_t limit,
    const GDEFSTOR_ModelVisitor * visitor) {
  Sb sb;
  St s;
  int row = 0;
  char upper[GDEFSTOR_RECORD_MAX_KEY_BYTES];
  GDEFSSQL_Datum n = dbytes(GDEFSSQL_DATUM_TEXT, ns, ns_len);
  GDEFSSQL_Datum lo = dbytes(GDEFSSQL_DATUM_TEXT, prefix, prefix_len);
  GDEFSSQL_Datum hi = dbytes(GDEFSSQL_DATUM_TEXT, upper, prefix_len);
  GDEFSSQL_Datum lim = dint((int64_t)limit);
  GDEFSSQL_Datum off = dint((int64_t)offset);
  GDEFSTOR_Result rc;
  if (prefix_len > sizeof upper ||
      (prefix_len > 0 && (unsigned char)prefix[prefix_len - 1] >= 0x7f)) {
    return GDEFSTOR_ERR_INVALID;
  }
  if (ns != NULL && (!fits(offset) || !fits(limit))) {
    return GDEFSTOR_OK; /* past every row there can be */
  }
  if (prefix_len > 0) {
    memcpy(upper, prefix, prefix_len);
    upper[prefix_len - 1] = (char)(upper[prefix_len - 1] + 1);
  }
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "ns");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "rkey");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "body");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "stamp");
  from(&sb, "dss_record");
  if (ns != NULL) {
    where_eq(&sb, " WHERE ", "ns", &n);
    if (prefix_len > 0) {
      gdefssql_sb_kw(&sb, " AND ");
      gdefssql_sb_col(&sb, "a0", "rkey");
      gdefssql_sb_kw(&sb, " >= ");
      gdefssql_sb_param(&sb, &lo);
      gdefssql_sb_kw(&sb, " AND ");
      gdefssql_sb_col(&sb, "a0", "rkey");
      gdefssql_sb_kw(&sb, " < ");
      gdefssql_sb_param(&sb, &hi);
    }
  }
  gdefssql_sb_kw(&sb, " ORDER BY ");
  gdefssql_sb_col(&sb, "a0", "ns");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "rkey");
  if (ns != NULL) {
    gdefssql_sb_kw(&sb, " LIMIT ");
    gdefssql_sb_param(&sb, &lim);
    gdefssql_sb_kw(&sb, " OFFSET ");
    gdefssql_sb_param(&sb, &off);
  }
  rc = gdefssql_st_open(c, &sb, &s);
  while (rc == GDEFSTOR_OK) {
    GDEFSTOR_ModelRecord out;
    const uint8_t * p = NULL;
    size_t len = 0;
    rc = gdefssql_st_step(&s, &row);
    if (rc != GDEFSTOR_OK || !row) {
      break;
    }
    memset(&out, 0, sizeof out);
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
    out.ns = p == NULL ? "" : (const char *)p;
    out.ns_len = len;
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
      out.key = p == NULL ? "" : (const char *)p;
      out.key_len = len;
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 2, GDEFSSQL_DATUM_BYTES, &out.bytes,
          &out.len, NULL);
    }
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_bytes(&s, 3, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
      out.schema = p == NULL ? "" : (const char *)p;
      out.schema_len = len;
    }
    if (rc == GDEFSTOR_OK) {
      rc = visitor->record(visitor->ctx, &out);
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result m_record_list(void * ctx, const char * tenant,
    size_t tenant_len, const char * ns, size_t ns_len, const char * prefix,
    size_t prefix_len, uint64_t offset, size_t limit,
    const GDEFSTOR_ModelVisitor * visitor) {
  Back * b = (Back *)ctx;
  Rd r;
  GDEFSTOR_Result rc;
  if (ns == NULL || (prefix == NULL && prefix_len != 0) || visitor == NULL ||
      visitor->record == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK || r.empty) {
    return rc;
  }
  rc = visit_records(r.c, ns, ns_len, prefix, prefix_len, offset, limit,
      visitor);
  return rd_close(&r, rc);
}

/* The (stream, seq) of the outbox row with this public id: *out_found 0
 * when there is none. */
static GDEFSTOR_Result outbox_locate(Cx * c, const char * pid, size_t pid_len,
    int * out_found, char ** out_stream, size_t * out_stream_len,
    int64_t * out_seq) {
  Sb sb;
  St s;
  GDEFSSQL_Datum v = dbytes(GDEFSSQL_DATUM_TEXT, pid, pid_len);
  int row = 0;
  GDEFSTOR_Result rc;
  *out_found = 0;
  *out_stream = NULL;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "stream");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "seq");
  from(&sb, "dss_outbox_id");
  where_eq(&sb, " WHERE ", "pid", &v);
  rc = gdefssql_st_open(c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK && row) {
    const uint8_t * p = NULL;
    size_t n = 0;
    rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &n, NULL);
    if (rc == GDEFSTOR_OK) {
      rc = gdefssql_st_int(&s, 1, out_seq, NULL);
    }
    if (rc == GDEFSTOR_OK) {
      *out_stream = dup(c->b->alloc, p, n);
      rc = *out_stream == NULL ? GDEFSTOR_ERR_OOM : GDEFSTOR_OK;
      *out_stream_len = n;
      *out_found = rc == GDEFSTOR_OK;
    }
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

/* Insert an outbox row: as an append makes it (no lease, no failure, not
 * parked), or with @p restore as an import gives it. */
static GDEFSTOR_Result outbox_put(Txn * x, const GDEFSTOR_ModelOutbox * o,
    int restore) {
  Kv kv[8];
  int found = 0;
  char * stream = NULL;
  size_t stream_len = 0;
  int64_t seq = 0;
  GDEFSTOR_Result rc;
  if (x == NULL || o == NULL || o->stream == NULL || o->public_id == NULL ||
      o->format == NULL || (o->payload == NULL && o->payload_len != 0) ||
      !fits(o->seq)) {
    return GDEFSTOR_ERR_INVALID;
  }
  /* A public id is a row's once: refused by a lookup, not by a failed
   * statement, so the transaction is still whole. */
  rc = outbox_locate(&x->cx, o->public_id, o->public_id_len, &found, &stream,
      &stream_len, &seq);
  gcu_allocator_free(x->b->alloc, stream);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (found) {
    return GDEFSTOR_ERR_INVALID;
  }
  kv[0].col = "stream";
  kv[0].v = dbytes(GDEFSSQL_DATUM_TEXT, o->stream, o->stream_len);
  kv[1].col = "seq";
  kv[1].v = dint((int64_t)o->seq);
  kv[2].col = "pid";
  kv[2].v = dbytes(GDEFSSQL_DATUM_TEXT, o->public_id, o->public_id_len);
  kv[3].col = "fmt";
  kv[3].v = dbytes(GDEFSSQL_DATUM_TEXT, o->format, o->format_len);
  kv[4].col = "body";
  kv[4].v = dbytes(GDEFSSQL_DATUM_BYTES, o->payload, o->payload_len);
  kv[5].col = "lease";
  kv[5].v = dint(restore ? o->lease_until_ms : 0);
  kv[6].col = "fails";
  kv[6].v = dint(restore ? (int64_t)o->failures : 0);
  kv[7].col = "parked";
  kv[7].v = dint(restore && o->parked ? 1 : 0);
  rc = insert(&x->cx, "dss_outbox", kv, 8);
  if (rc == GDEFSTOR_OK) {
    Kv id[3];
    id[0] = kv[2];
    id[1] = kv[0];
    id[2] = kv[1];
    rc = insert(&x->cx, "dss_outbox_id", id, 3);
  }
  return rc;
}

static GDEFSTOR_Result m_outbox_insert(void * ctx, void * txn,
    const GDEFSTOR_ModelOutbox * o) {
  (void)ctx;
  return outbox_put((Txn *)txn, o, 0);
}

static GDEFSTOR_Result m_restore_outbox(void * ctx, void * txn,
    const GDEFSTOR_ModelOutbox * o) {
  (void)ctx;
  return outbox_put((Txn *)txn, o, 1);
}

/* An import's counter: its committed value once @p txn commits. Its floor
 * (kept) is left as it is. */
static GDEFSTOR_Result m_restore_counter(void * ctx, void * txn, int kind,
    const char * name, size_t name_len, uint64_t value) {
  Txn * x = (Txn *)txn;
  int found = 0;
  int64_t last = 0;
  int64_t kept = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || name == NULL || !fits(value) ||
      (kind != GDEFSTOR_MODEL_COUNTER && kind != GDEFSTOR_MODEL_STREAM)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = seq_read(&x->cx, kind, name, name_len, &found, &last, &kept);
  if (rc == GDEFSTOR_OK) {
    rc = seq_write(&x->cx, kind, name, name_len, found, "last",
        (int64_t)value);
  }
  return rc;
}

/* One outbox row, owned, for a claim (which visits only after its
 * statements are closed). */
typedef struct ObRow {
  int64_t seq;
  char * pid;
  size_t pid_len;
  char * fmt;
  size_t fmt_len;
  uint8_t * body;
  size_t body_len;
  int64_t fails;
} ObRow;

static void obrows_free(const GDEFSTOR_Allocator * a, ObRow * v, size_t n) {
  size_t i;
  for (i = 0; i < n; i++) {
    gcu_allocator_free(a, v[i].pid);
    gcu_allocator_free(a, v[i].fmt);
    gcu_allocator_free(a, v[i].body);
  }
  gcu_allocator_free(a, v);
}

/* SELECT COUNT(*) of outbox rows with parked = @p parked, of @p stream when
 * it is set, and with a lease past @p now when @p live. */
static GDEFSTOR_Result outbox_count(Cx * c, const char * stream,
    size_t stream_len, int parked, int live, int64_t now, int64_t * out) {
  Sb sb;
  St s;
  GDEFSSQL_Datum st = dbytes(GDEFSSQL_DATUM_TEXT, stream, stream_len);
  GDEFSSQL_Datum pk = dint(parked);
  GDEFSSQL_Datum t = dint(now);
  int row = 0;
  GDEFSTOR_Result rc;
  *out = 0;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT COUNT(*)");
  from(&sb, "dss_outbox");
  where_eq(&sb, " WHERE ", "parked", &pk);
  if (stream != NULL) {
    where_eq(&sb, " AND ", "stream", &st);
  }
  if (live) {
    gdefssql_sb_kw(&sb, " AND ");
    gdefssql_sb_col(&sb, "a0", "lease");
    gdefssql_sb_kw(&sb, " > ");
    gdefssql_sb_param(&sb, &t);
  }
  rc = gdefssql_st_open(c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK) {
    rc = row ? gdefssql_st_int(&s, 0, out, NULL) : GDEFSTOR_ERR_CORRUPT;
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result m_outbox_claim(void * ctx, void * txn,
    const char * stream, size_t stream_len, int64_t now_ms, int64_t until_ms,
    size_t max, const GDEFSTOR_ModelVisitor * visitor) {
  Txn * x = (Txn *)txn;
  const GDEFSTOR_Allocator * a;
  GDEFSSQL_Datum st = dbytes(GDEFSSQL_DATUM_TEXT, stream, stream_len);
  GDEFSSQL_Datum pk = dint(0);
  GDEFSSQL_Datum lim = dint((int64_t)max);
  GDEFSSQL_Datum off = dint(0);
  ObRow * v = NULL;
  size_t n = 0;
  size_t i;
  int64_t live = 0;
  int row = 0;
  Sb sb;
  St s;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || stream == NULL || visitor == NULL ||
      visitor->outbox == NULL || !fits(max)) {
    return GDEFSTOR_ERR_INVALID;
  }
  a = x->b->alloc;
  /* One live claim per stream: while a lease holds, nothing is taken. */
  rc = outbox_count(&x->cx, stream, stream_len, 0, 1, now_ms, &live);
  if (rc != GDEFSTOR_OK || live > 0) {
    return rc;
  }
  v = (ObRow *)gdefssql_mem0(a, (max < 64 ? max : 64) * sizeof *v);
  if (v == NULL) {
    return GDEFSTOR_ERR_OOM;
  }
  {
    size_t cap = max < 64 ? max : 64;
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "seq");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "pid");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "fmt");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "body");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "fails");
    from(&sb, "dss_outbox");
    where_eq(&sb, " WHERE ", "stream", &st);
    where_eq(&sb, " AND ", "parked", &pk);
    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "seq");
    gdefssql_sb_kw(&sb, " LIMIT ");
    gdefssql_sb_param(&sb, &lim);
    gdefssql_sb_kw(&sb, " OFFSET ");
    gdefssql_sb_param(&sb, &off);
    rc = gdefssql_st_open(&x->cx, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      const uint8_t * p = NULL;
      size_t len = 0;
      ObRow * o;
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      if (n == max) {
        rc = GDEFSTOR_ERR_CORRUPT; /* more rows than LIMIT allows */
        break;
      }
      if (n == cap) {
        size_t grown = cap * 2 < max ? cap * 2 : max;
        ObRow * next = (ObRow *)gcu_allocator_realloc(a, v, grown * sizeof *v);
        if (next == NULL) {
          rc = GDEFSTOR_ERR_OOM;
          break;
        }
        v = next;
        memset(&v[cap], 0, (grown - cap) * sizeof *v);
        cap = grown;
      }
      o = &v[n];
      n += 1;
      rc = gdefssql_st_int(&s, 0, &o->seq, NULL);
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
        o->pid = rc == GDEFSTOR_OK ? dup(a, p, len) : NULL;
        o->pid_len = len;
        rc = rc == GDEFSTOR_OK && o->pid == NULL ? GDEFSTOR_ERR_OOM : rc;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 2, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
        o->fmt = rc == GDEFSTOR_OK ? dup(a, p, len) : NULL;
        o->fmt_len = len;
        rc = rc == GDEFSTOR_OK && o->fmt == NULL ? GDEFSTOR_ERR_OOM : rc;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 3, GDEFSSQL_DATUM_BYTES, &p, &len, NULL);
        o->body = rc == GDEFSTOR_OK ? (uint8_t *)dup(a, p, len) : NULL;
        o->body_len = len;
        rc = rc == GDEFSTOR_OK && o->body == NULL ? GDEFSTOR_ERR_OOM : rc;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 4, &o->fails, NULL);
      }
      if (rc == GDEFSTOR_OK && (o->seq <= 0 || o->fails < 0 ||
                                   o->fails > (int64_t)UINT32_MAX)) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
  }
  /* Each row's lease, then the rows as they are now. */
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    GDEFSSQL_Datum u = dint(until_ms);
    GDEFSSQL_Datum q = dint(v[i].seq);
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "UPDATE ");
    gdefssql_sb_table(&sb, "dss_outbox");
    gdefssql_sb_kw(&sb, " SET ");
    gdefssql_sb_ident(&sb, "lease");
    gdefssql_sb_kw(&sb, " = ");
    gdefssql_sb_param(&sb, &u);
    bare_eq(&sb, " WHERE ", "stream", &st);
    bare_eq(&sb, " AND ", "seq", &q);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  for (i = 0; rc == GDEFSTOR_OK && i < n; i++) {
    GDEFSTOR_ModelOutbox o;
    memset(&o, 0, sizeof o);
    o.stream = stream;
    o.stream_len = stream_len;
    o.seq = (uint64_t)v[i].seq;
    o.public_id = v[i].pid;
    o.public_id_len = v[i].pid_len;
    o.format = v[i].fmt;
    o.format_len = v[i].fmt_len;
    o.payload = v[i].body_len == 0 ? NULL : v[i].body;
    o.payload_len = v[i].body_len;
    o.lease_until_ms = until_ms;
    o.failures = (uint32_t)v[i].fails;
    rc = visitor->outbox(visitor->ctx, &o);
  }
  obrows_free(a, v, n);
  return rc;
}

/* The fails and parked of row (stream, seq). */
static GDEFSTOR_Result outbox_state(Cx * c, const char * stream,
    size_t stream_len, int64_t seq, int64_t * out_fails, int64_t * out_parked) {
  Sb sb;
  St s;
  GDEFSSQL_Datum st = dbytes(GDEFSSQL_DATUM_TEXT, stream, stream_len);
  GDEFSSQL_Datum q = dint(seq);
  int row = 0;
  GDEFSTOR_Result rc;
  sb_open(&sb, c);
  gdefssql_sb_kw(&sb, "SELECT ");
  gdefssql_sb_col(&sb, "a0", "fails");
  gdefssql_sb_kw(&sb, ", ");
  gdefssql_sb_col(&sb, "a0", "parked");
  from(&sb, "dss_outbox");
  where_eq(&sb, " WHERE ", "stream", &st);
  where_eq(&sb, " AND ", "seq", &q);
  rc = gdefssql_st_open(c, &sb, &s);
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_step(&s, &row);
  }
  if (rc == GDEFSTOR_OK && !row) {
    rc = GDEFSTOR_ERR_CORRUPT; /* a public id whose row is gone */
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(&s, 0, out_fails, NULL);
  }
  if (rc == GDEFSTOR_OK) {
    rc = gdefssql_st_int(&s, 1, out_parked, NULL);
  }
  gdefssql_st_close(&s);
  gdefssql_sb_free(&sb);
  return rc;
}

static GDEFSTOR_Result m_outbox_delete(void * ctx, void * txn,
    const char * public_id, size_t public_id_len, int * out_deleted) {
  Txn * x = (Txn *)txn;
  int found = 0;
  char * stream = NULL;
  size_t stream_len = 0;
  int64_t seq = 0;
  int64_t fails = 0;
  int64_t parked = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || public_id == NULL || out_deleted == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  *out_deleted = 0;
  rc = outbox_locate(&x->cx, public_id, public_id_len, &found, &stream,
      &stream_len, &seq);
  if (rc == GDEFSTOR_OK && found) {
    rc = outbox_state(&x->cx, stream, stream_len, seq, &fails, &parked);
  }
  /* Gone already, or parked: a parked row is never deleted. */
  if (rc == GDEFSTOR_OK && found && !parked) {
    GDEFSSQL_Datum st = dbytes(GDEFSSQL_DATUM_TEXT, stream, stream_len);
    GDEFSSQL_Datum q = dint(seq);
    GDEFSSQL_Datum p = dbytes(GDEFSSQL_DATUM_TEXT, public_id, public_id_len);
    Sb sb;
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "DELETE FROM ");
    gdefssql_sb_table(&sb, "dss_outbox");
    bare_eq(&sb, " WHERE ", "stream", &st);
    bare_eq(&sb, " AND ", "seq", &q);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
    if (rc == GDEFSTOR_OK) {
      sb_open(&sb, &x->cx);
      gdefssql_sb_kw(&sb, "DELETE FROM ");
      gdefssql_sb_table(&sb, "dss_outbox_id");
      bare_eq(&sb, " WHERE ", "pid", &p);
      rc = gdefssql_cx_run(&x->cx, &sb);
      gdefssql_sb_free(&sb);
    }
    if (rc == GDEFSTOR_OK) {
      *out_deleted = 1;
    }
  }
  gcu_allocator_free(x->b->alloc, stream);
  return rc;
}

static GDEFSTOR_Result m_outbox_fail(void * ctx, void * txn,
    const char * public_id, size_t public_id_len, int64_t now_ms,
    uint32_t park_at, int * out_found, int * out_parked) {
  Txn * x = (Txn *)txn;
  int found = 0;
  char * stream = NULL;
  size_t stream_len = 0;
  int64_t seq = 0;
  int64_t fails = 0;
  int64_t parked = 0;
  GDEFSTOR_Result rc;
  (void)ctx;
  if (x == NULL || public_id == NULL || out_found == NULL ||
      out_parked == NULL) {
    return GDEFSTOR_ERR_INVALID;
  }
  *out_found = 0;
  *out_parked = 0;
  rc = outbox_locate(&x->cx, public_id, public_id_len, &found, &stream,
      &stream_len, &seq);
  if (rc == GDEFSTOR_OK && found) {
    rc = outbox_state(&x->cx, stream, stream_len, seq, &fails, &parked);
  }
  if (rc == GDEFSTOR_OK && found && !parked) {
    GDEFSSQL_Datum st = dbytes(GDEFSSQL_DATUM_TEXT, stream, stream_len);
    GDEFSSQL_Datum q = dint(seq);
    GDEFSSQL_Datum f = dint(fails + 1);
    GDEFSSQL_Datum one = dint(1);
    GDEFSSQL_Datum lease = dint(now_ms);
    GDEFSSQL_Datum zero = dint(0);
    Sb sb;
    parked = fails + 1 >= (int64_t)park_at;
    sb_open(&sb, &x->cx);
    gdefssql_sb_kw(&sb, "UPDATE ");
    gdefssql_sb_table(&sb, "dss_outbox");
    gdefssql_sb_kw(&sb, " SET ");
    gdefssql_sb_ident(&sb, "fails");
    gdefssql_sb_kw(&sb, " = ");
    gdefssql_sb_param(&sb, &f);
    if (parked) {
      /* Parked: kept, counted, never claimed again. */
      gdefssql_sb_kw(&sb, ", ");
      gdefssql_sb_ident(&sb, "parked");
      gdefssql_sb_kw(&sb, " = ");
      gdefssql_sb_param(&sb, &one);
      gdefssql_sb_kw(&sb, ", ");
      gdefssql_sb_ident(&sb, "lease");
      gdefssql_sb_kw(&sb, " = ");
      gdefssql_sb_param(&sb, &zero);
    } else {
      gdefssql_sb_kw(&sb, ", ");
      gdefssql_sb_ident(&sb, "lease");
      gdefssql_sb_kw(&sb, " = ");
      gdefssql_sb_param(&sb, &lease);
    }
    bare_eq(&sb, " WHERE ", "stream", &st);
    bare_eq(&sb, " AND ", "seq", &q);
    rc = gdefssql_cx_run(&x->cx, &sb);
    gdefssql_sb_free(&sb);
  }
  gcu_allocator_free(x->b->alloc, stream);
  if (rc == GDEFSTOR_OK) {
    *out_found = found;
    *out_parked = found && parked;
  }
  return rc;
}

static GDEFSTOR_Result m_outbox_parked(void * ctx, const char * tenant,
    size_t tenant_len, const char * stream, size_t stream_len,
    uint64_t * out_count) {
  Back * b = (Back *)ctx;
  Rd r;
  int64_t n = 0;
  GDEFSTOR_Result rc;
  if (out_count == NULL || (stream == NULL && stream_len != 0)) {
    return GDEFSTOR_ERR_INVALID;
  }
  rc = rd_open(b, NULL, tenant, tenant_len, &r);
  if (rc != GDEFSTOR_OK) {
    return rc;
  }
  if (!r.empty) {
    rc = outbox_count(r.c, stream_len == 0 ? NULL : stream, stream_len, 1, 0,
        0, &n);
    rc = rd_close(&r, rc);
  }
  if (rc == GDEFSTOR_OK && n < 0) {
    rc = GDEFSTOR_ERR_CORRUPT;
  }
  if (rc == GDEFSTOR_OK) {
    *out_count = (uint64_t)n;
  }
  return rc;
}

/* The dump's records, counters and outbox rows. */
static GDEFSTOR_Result sys_dump(Cx * c, const GDEFSTOR_ModelVisitor * v) {
  Sb sb;
  St s;
  int row = 0;
  GDEFSTOR_Result rc = GDEFSTOR_OK;
  if (v->record != NULL) {
    rc = visit_records(c, NULL, 0, NULL, 0, 0, 0, v);
  }
  if (rc == GDEFSTOR_OK && v->counter != NULL) {
    sb_open(&sb, c);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "kind");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "name");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "last");
    from(&sb, "dss_seq");
    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "kind");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "name");
    rc = gdefssql_st_open(c, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      int64_t kind = 0;
      int64_t last = 0;
      const uint8_t * p = NULL;
      size_t len = 0;
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      rc = gdefssql_st_int(&s, 0, &kind, NULL);
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 1, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 2, &last, NULL);
      }
      if (rc == GDEFSTOR_OK && (last < 0 || kind < 0 || kind > 0xffff)) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
      if (rc == GDEFSTOR_OK) {
        rc = v->counter(v->ctx, (int)kind, p == NULL ? "" : (const char *)p,
            len, (uint64_t)last);
      }
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
  }
  if (rc == GDEFSTOR_OK && v->outbox != NULL) {
    sb_open(&sb, c);
    gdefssql_sb_kw(&sb, "SELECT ");
    gdefssql_sb_col(&sb, "a0", "stream");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "seq");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "pid");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "fmt");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "body");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "lease");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "fails");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "parked");
    from(&sb, "dss_outbox");
    gdefssql_sb_kw(&sb, " ORDER BY ");
    gdefssql_sb_col(&sb, "a0", "stream");
    gdefssql_sb_kw(&sb, ", ");
    gdefssql_sb_col(&sb, "a0", "seq");
    rc = gdefssql_st_open(c, &sb, &s);
    while (rc == GDEFSTOR_OK) {
      GDEFSTOR_ModelOutbox o;
      const uint8_t * p = NULL;
      size_t len = 0;
      int64_t k[3] = {0, 0, 0};
      int64_t seq = 0;
      rc = gdefssql_st_step(&s, &row);
      if (rc != GDEFSTOR_OK || !row) {
        break;
      }
      memset(&o, 0, sizeof o);
      rc = gdefssql_st_bytes(&s, 0, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
      o.stream = p == NULL ? "" : (const char *)p;
      o.stream_len = len;
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 1, &seq, NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 2, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
        o.public_id = p == NULL ? "" : (const char *)p;
        o.public_id_len = len;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 3, GDEFSSQL_DATUM_TEXT, &p, &len, NULL);
        o.format = p == NULL ? "" : (const char *)p;
        o.format_len = len;
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_bytes(&s, 4, GDEFSSQL_DATUM_BYTES, &o.payload,
            &o.payload_len, NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 5, &k[0], NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 6, &k[1], NULL);
      }
      if (rc == GDEFSTOR_OK) {
        rc = gdefssql_st_int(&s, 7, &k[2], NULL);
      }
      if (rc == GDEFSTOR_OK && (seq <= 0 || k[1] < 0 ||
                                   k[1] > (int64_t)UINT32_MAX)) {
        rc = GDEFSTOR_ERR_CORRUPT;
      }
      if (rc == GDEFSTOR_OK) {
        o.seq = (uint64_t)seq;
        o.lease_until_ms = k[0];
        o.failures = (uint32_t)k[1];
        o.parked = k[2] != 0;
        rc = v->outbox(v->ctx, &o);
      }
    }
    gdefssql_st_close(&s);
    gdefssql_sb_free(&sb);
  }
  return rc;
}

static void m_destroy(void * ctx) {
  Back * b = (Back *)ctx;
  if (b == NULL) {
    return;
  }
  while (b->open != NULL) {
    Txn * x = b->open;
    txn_sql(&x->cx, b->d.rollback);
    b->x.close(b->x.ctx, x->cx.conn, 1);
    txn_free(b, x);
  }
  while (b->ready != NULL) {
    Ready * r = b->ready;
    b->ready = r->next;
    gcu_allocator_free(b->alloc, r->tenant);
    gcu_allocator_free(b->alloc, r);
  }
  if (b->x.destroy != NULL) {
    b->x.destroy(b->x.ctx);
  }
  gcu_allocator_free(b->alloc, b->sp_set);
  gcu_allocator_free(b->alloc, b->sp_undo);
  gcu_allocator_free(b->alloc, b->check_set);
  gcu_allocator_free(b->alloc, b->check_undo);
  gcu_allocator_free(b->alloc, b->check_drop);
  gcu_allocator_free(b->alloc, b);
}

/* "<verb> <name>" in the dialect's quoting; NULL when out of memory. */
static char * savepoint_sql(const Back * b, const char * verb,
    const char * name) {
  Sb sb;
  char * out;
  gdefssql_sb_init(&sb, b->alloc, &b->d, NULL);
  gdefssql_sb_kw(&sb, verb);
  gdefssql_sb_ident(&sb, name);
  out = sb.rc == GDEFSTOR_OK ? dup(b->alloc, sb.text, sb.len) : NULL;
  gdefssql_sb_free(&sb);
  return out;
}

GDEFSSQL_Result gdefssql_model_backend(const GDEFSSQL_Dialect * dialect,
    const GDEFSSQL_Executor * executor, const GDEFSSQL_Allocator * allocator,
    GDEFSTOR_ModelBackend * out) {
  const GDEFSTOR_Allocator * alloc =
      allocator != NULL ? allocator : gcu_allocator_default();
  GDEFSSQL_Result check;
  Back * b;
  if (executor == NULL || out == NULL) {
    return GDEFSSQL_ERR_INVALID;
  }
  check = gdefssql_dialect_check(dialect);
  if (check != GDEFSSQL_OK) {
    return check;
  }
  if (executor->size != sizeof *executor || executor->open == NULL ||
      executor->close == NULL || executor->exec == NULL ||
      executor->prepare == NULL || executor->bind == NULL ||
      executor->step == NULL || executor->column == NULL ||
      executor->finalize == NULL) {
    return GDEFSSQL_ERR_INVALID;
  }
  b = (Back *)gdefssql_mem0(alloc, sizeof *b);
  if (b == NULL) {
    return GDEFSSQL_ERR_OOM;
  }
  b->alloc = alloc;
  b->d = *dialect;
  b->x = *executor;
  /* The savepoint statements, built once (Back::sp_set, Back::check_set). */
  b->sp_set = savepoint_sql(b, "SAVEPOINT ", "dss_w");
  b->sp_undo = savepoint_sql(b, "ROLLBACK TO SAVEPOINT ", "dss_w");
  b->check_set = savepoint_sql(b, "SAVEPOINT ", "dss_c");
  b->check_undo = savepoint_sql(b, "ROLLBACK TO SAVEPOINT ", "dss_c");
  b->check_drop = savepoint_sql(b, "RELEASE SAVEPOINT ", "dss_c");
  if (b->sp_set == NULL || b->sp_undo == NULL || b->check_set == NULL ||
      b->check_undo == NULL || b->check_drop == NULL) {
    gcu_allocator_free(alloc, b->sp_set);
    gcu_allocator_free(alloc, b->sp_undo);
    gcu_allocator_free(alloc, b->check_set);
    gcu_allocator_free(alloc, b->check_undo);
    gcu_allocator_free(alloc, b->check_drop);
    gcu_allocator_free(alloc, b);
    return GDEFSSQL_ERR_OOM;
  }
  memset(out, 0, sizeof *out);
  out->size = sizeof *out;
  out->ctx = b;
  out->destroy = m_destroy;
  out->begin = m_begin;
  out->commit = m_commit;
  out->abort = m_abort;
  out->type_load = m_type_load;
  out->type_store = m_type_store;
  out->entity_find = m_entity_find;
  out->entity_insert = m_entity_insert;
  out->state_append = m_state_append;
  out->apply = m_apply;
  out->history = m_history;
  out->items = m_items;
  out->draft_put = m_draft_put;
  out->draft_get = m_draft_get;
  out->draft_delete = m_draft_delete;
  out->type_list = m_type_list;
  out->reference_values = m_reference_values;
  out->draft_list = m_draft_list;
  out->query = m_query;
  out->nested_ctx = b;
  out->nested_query = m_nested_query;
  out->nested_check = m_nested_check;
  out->rebuild = m_rebuild;
  out->dump = m_dump;
  out->index_ctx = b;
  out->index_state = m_index_state;
  out->blind_ctx = b;
  out->blind_history = m_blind_history;
  out->subject_lookup = m_subject_lookup;
  out->blind_delete = m_blind_delete;
  out->sys_ctx = b;
  out->record_put = m_record_put;
  out->record_delete = m_record_delete;
  out->record_get = m_record_get;
  out->record_list = m_record_list;
  out->counter_next = m_counter_next;
  out->counter_get = m_counter_get;
  out->counter_get_many = m_counter_get_many;
  out->outbox_insert = m_outbox_insert;
  out->outbox_claim = m_outbox_claim;
  out->outbox_delete = m_outbox_delete;
  out->outbox_fail = m_outbox_fail;
  out->outbox_parked = m_outbox_parked;
  out->lang_ctx = b;
  out->languages = m_languages;
  out->restore_ctx = b;
  out->restore_revision = m_restore_revision;
  out->restore_counter = m_restore_counter;
  out->restore_outbox = m_restore_outbox;
  out->blind_put = m_blind_put;
  out->copy_ctx = b;
  out->copy_load = m_copy_load;
  out->copy_want = m_copy_want;
  out->copy_tag = m_copy_tag;
  out->copy_number = m_copy_number;
  out->copy_put = m_copy_put;
  out->copy_remove = m_copy_remove;
  out->copy_records = m_copy_records;
  out->copy_write = m_copy_write;
  out->copy_purge = m_copy_purge;
  return GDEFSSQL_OK;
}
