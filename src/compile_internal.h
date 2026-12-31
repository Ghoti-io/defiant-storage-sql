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
 * What the query compiler (compile.c) shares with the nested query compiler
 * (nested.c): the predicate forms are one implementation.
 */

#ifndef GHOTI_IO_GDEFSSQL_SRC_COMPILE_INTERNAL_H
#define GHOTI_IO_GDEFSSQL_SRC_COMPILE_INTERNAL_H

#include "sql_internal.h"

/* Renames for symbols that are not part of the installed API. */
#define gdefssql_c_next_alias GHOTIIO_DEFSSQL(gdefssql_c_next_alias)
#define gdefssql_c_node GHOTIIO_DEFSSQL(gdefssql_c_node)
#define gdefssql_c_refuse GHOTIIO_DEFSSQL(gdefssql_c_refuse)
#define gdefssql_c_saved_copy GHOTIIO_DEFSSQL(gdefssql_c_saved_copy)
#define gdefssql_c_copy_table GHOTIIO_DEFSSQL(gdefssql_c_copy_table)
#define gdefssql_c_seek GHOTIIO_DEFSSQL(gdefssql_c_seek)
#define gdefssql_c_resolve_field GHOTIIO_DEFSSQL(gdefssql_c_resolve_field)
#define gdefssql_c_field_source GHOTIIO_DEFSSQL(gdefssql_c_field_source)
#define gdefssql_c_in_rows GHOTIIO_DEFSSQL(gdefssql_c_in_rows)
#define gdefssql_c_lang_param GHOTIIO_DEFSSQL(gdefssql_c_lang_param)
#define gdefssql_c_empty_param GHOTIIO_DEFSSQL(gdefssql_c_empty_param)
#define gdefssql_c_reaches GHOTIIO_DEFSSQL(gdefssql_c_reaches)
#define gdefssql_c_driven_open GHOTIIO_DEFSSQL(gdefssql_c_driven_open)
#define gdefssql_c_driven_close GHOTIIO_DEFSSQL(gdefssql_c_driven_close)
#define gdefssql_c_exists_close GHOTIIO_DEFSSQL(gdefssql_c_exists_close)
#define gdefssql_c_blind GHOTIIO_DEFSSQL(gdefssql_c_blind)
#define gdefssql_c_truth GHOTIIO_DEFSSQL(gdefssql_c_truth)
#define gdefssql_compile_nested GHOTIIO_DEFSSQL(gdefssql_compile_nested)
#define gdefssql_c_item_joins GHOTIIO_DEFSSQL(gdefssql_c_item_joins)
#define gdefssql_c_value_of GHOTIIO_DEFSSQL(gdefssql_c_value_of)

typedef struct Scope {
  const GDEFSTOR_Type * type;
  uint32_t tno;
  char e[GDEFSSQL_NAME_CAP]; /* the entity table's alias */
  char n[GDEFSSQL_NAME_CAP]; /* the newest state's alias */
  /* What the type's translated, indexed fields are read from in a filter or
   * sort key; NULL: the current tables. */
  const GDEFSSQL_CopyUse * use;
} Scope;

struct Qc;
struct Src;

/* What a path predicate's operands are made of (nested.c). */
typedef struct PathOps {
  /* The source of operand @p o, which names a node: kind SRC_PATH. */
  void (*resolve)(struct Qc * q, const GDEFSTOR_QueryOperand * o,
      struct Src * out);
  /* The FROM list of every instance @p at reaches, @p at naming the one. */
  void (*from)(struct Qc * q, struct Src * at);
  /* The value at the instance from() named: the empty text for none where
   * @p at is flagged. */
  void (*value)(struct Qc * q, const struct Src * at);
  /* GDEFSTOR_QUERY_MISSING: some instance has no value. */
  void (*missing)(struct Qc * q, const GDEFSTOR_QueryNode * n);
  /* GDEFSTOR_QUERY_BLIND at some instance. */
  void (*blind)(struct Qc * q, const GDEFSTOR_QueryNode * n);
} PathOps;

typedef struct Qc {
  const GDEFSSQL_Dialect * d;
  const GDEFSTOR_ModelPlan * plan;
  const uint32_t * tnos;
  size_t ntnos;
  const GDEFSSQL_CopyUse * uses; /* parallel to tnos, or NULL */
  /* What is being written is a filter or a sort key: it may read a copy. A
   * value shown, a field condition, a test column or a trim may not. */
  int reads_copies;
  GDEFSSQL_Sb * sb;
  unsigned alias;
  size_t exists_at;
  GDEFSTOR_Result rc;
  /* Inside an EXISTS whose flat fields are read from one row: that row's
   * alias and the scope it belongs to. */
  const char * row;
  const Scope * row_of;
  int in_exists; /* an EXISTS in one is outside the form */
  /* A path predicate's operands, or NULL: an entity query's form. */
  const PathOps * path;
  void * path_ctx;
} Qc;

enum { SRC_FIELD = 1, SRC_SCALAR, SRC_VALUES, SRC_PATH };

typedef struct Src {
  int kind;
  int type;  /* the class: a GDEFSTOR_FieldType, or 0 for an empty list */
  int scale; /* DECIMAL: the field's, or -1 for constants */
  /* FIELD */
  const Scope * owner;
  uint32_t grp;
  uint32_t col;
  int localized; /* in a per-language list: the rows of its language */
  int trans;     /* translatable: a translation, or the source's value */
  int multiple;  /* a MULTIPLE field: its items are rows of a group */
  size_t nlang;  /* the languages of the query it consults; SOURCE: none */
  size_t items_of; /* localized: the field whose items are in grp */
  size_t list;     /* localized: the outermost per-language field over it */
  int empty; /* EMPTY_IF_NONE: no value reads as the empty text */
  int copied;   /* a saved language copy holds the field */
  uint32_t fid; /* its id */
  /* SCALAR */
  const char * alias;
  const char * column;
  int nullable;
  const Scope * who; /* META REVISION_WHO of this scope's entity */
  /* VALUES */
  const GDEFSTOR_Value * values;
  size_t nvalues;
  /* A text predicate's operand: a FIELD reads the folded columns, VALUES are
   * folded before they are bound. */
  int folded;
  /* A flat column flagged EMPTY_IF_NONE, written COALESCE(column, ''). */
  int coalesced;
  /* PATH, and the SCALAR one instance of it is: the operand, and what
   * PathOps::from() named (NULL otherwise). */
  const GDEFSTOR_QueryOperand * operand;
  const void * at;
} Src;

/* The aliases of one item of a field: its row, a translation join per
 * language, and the row whose parent holds the item's per-language list. */
typedef struct Item {
  char a[GDEFSSQL_NAME_CAP];
  char tr[GDEFSTOR_QUERY_MAX_LANGUAGES][GDEFSSQL_NAME_CAP];
  char top[GDEFSSQL_NAME_CAP];
} Item;

/* The copy to read field @p f from where the statement may read one, or
 * NULL. */
const GDEFSSQL_CopyUse * gdefssql_c_saved_copy(const Qc * q, const Src * f);
/* The copy table of field @p f's group. */
void gdefssql_c_copy_table(const Src * f, char out[GDEFSSQL_NAME_CAP]);
/* Comparison @p n of field @p f of @p here with constants, as a set of
 * entities an index gives: `(<here>.rid IN (...))`. */
void gdefssql_c_seek(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here,
    const Src * f);
void gdefssql_c_refuse(Qc * q, GDEFSTOR_Result rc);
void gdefssql_c_next_alias(Qc * q, char out[GDEFSSQL_NAME_CAP]);
/* A `where`-form predicate (or, with Qc::path, a path one: @p here NULL). */
void gdefssql_c_node(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here);
void gdefssql_c_truth(Qc * q, int value);
/* Language @p k of the query's order, bound. */
void gdefssql_c_lang_param(Qc * q, size_t k);
void gdefssql_c_empty_param(Qc * q);
/* The source is none of L1..L(k+1). */
void gdefssql_c_reaches(Qc * q, const char * ent, size_t k);
/* The field @p path of @p type, if it is one that can be read. */
int gdefssql_c_resolve_field(const GDEFSTOR_Type * type, const char * path,
    size_t len, GDEFSTOR_FieldInfo * out);
/* Where field @p at of @p owner is read, by @p nlang languages. */
void gdefssql_c_field_source(Qc * q, const Scope * owner, size_t at,
    const GDEFSTOR_FieldInfo * f, size_t nlang, Src * out);
/* That item @p it of @p f is one of the rows shown. */
void gdefssql_c_in_rows(Qc * q, const Src * f, const Item * it);
/* The join of @p table as @p alias, driven by the FROM list before it: the
 * condition follows, then gdefssql_c_driven_close(). */
void gdefssql_c_driven_open(Qc * q, const char * table, const char * alias);
void gdefssql_c_driven_close(Qc * q, const char * alias);
void gdefssql_c_exists_close(Qc * q);
/* Blind equality over the entity of @p here, on item @p item's rows alone
 * unless it is NULL. */
void gdefssql_c_blind(Qc * q, const GDEFSTOR_QueryNode * n, const Scope * here,
    const char * item);

/* The climb of a localized item (and the translation joins of a translatable
 * one) after @p it's own table. */
void gdefssql_c_item_joins(Qc * q, const Src * f, Item * it);
/* The value shown of item @p it, its joins made by item_joins(). */
void gdefssql_c_value_of(Qc * q, const Src * f, const Item * it);

/* The columns of a nested statement before the values: pos, n1, i1, ... n4,
 * i4, list_total, base_total. */
#define GDEFSSQL_NESTED_FIXED (1 + 2 * GDEFSTOR_NESTED_MAX_DEPTH + 2)

/* Where a column of a nested query is in the statement's rows. A row holds
 * only the columns of its own list node, so columns of different list nodes
 * whose SQL types are one share a result column: what a row of another node
 * reads there is not this column. The positions count from the first value
 * column. */
typedef struct GDEFSSQL_NestedSlot {
  int type;     /* a GDEFSTOR_FieldType */
  int scale;    /* DECIMAL */
  int personal; /* sealed: the subject is read at subject_at */
  int language; /* the language is read at language_at */
  size_t home;  /* the listed node whose rows have it */
  unsigned value_at;
  unsigned language_at;
  unsigned subject_at;
} GDEFSSQL_NestedSlot;

/* The one statement of a checked nested plan into @p sb. @p tnos is the table
 * number of each of GDEFSTOR_ModelNestedPlan::types. @p out_slots, when not
 * NULL, receives one slot per column, from sb->alloc.
 *
 * Its rows: pos, n1, i1, ... n4, i4, list_total, base_total, then the value
 * columns, each query column's where its slot says. A row with pos 0 carries
 * only the total of a page past the end. */
GDEFSTOR_Result gdefssql_compile_nested(const GDEFSSQL_Dialect * d,
    const char * qual, const GDEFSTOR_ModelNestedPlan * plan,
    const uint32_t * tnos, size_t ntnos, const GDEFSSQL_CopyUse * copies,
    GDEFSSQL_Sb * sb, GDEFSSQL_NestedSlot ** out_slots);

#endif
