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
 * @file compile.h
 * @brief The query compiler: the port's query form over entities, as SQL.
 * @stability free
 *
 * The backend made by gdefssql_model_backend() compiles and runs every query
 * itself. The compiler is public so that a backend can look at what it runs:
 * an engine's own plan (`EXPLAIN`) for rows-scanned assertions, or a golden
 * test of the text.
 *
 * ## What is compiled
 *
 * Exactly the form query.h describes "Over entities", as the port has checked
 * it (GDEFSTOR_ModelPlan), and meaning exactly what gdefstor_model_scan()
 * answers:
 *
 * - a FIELD operand is the set of that field's values, as the query's
 *   fallback order shows them, on the entity's current items:
 *   `e.row IN (SELECT c.entity FROM tN_cG c WHERE c.lang = ? AND c.vC op
 *   ...)`, one such select for each language a value can come from, so a
 *   field inside a multiple or a group holds when some item matches and a
 *   hidden value never does; a comparison of two FIELD operands is an
 *   `EXISTS` over both item sets, and a sort joins the root group once for
 *   each language of the order, naming it in the `ON`;
 * - VALUES are bound parameters, a comparison against several is the `OR` of
 *   one per value, and a comparison of two VALUES lists is decided here;
 * - META and ENTITY are columns of `tN_e` and `tN_n`; a creator that is the
 *   system is no value;
 * - `and`, `or` and `not` are SQL's, and every comparison is written so that
 *   it is true or false, never unknown, so `not` is exact;
 * - EXISTS is `EXISTS (SELECT ... FROM tM_e ...)` over the other type, and an
 *   OUTER operand names the outer entity;
 * - sort keys, each with `NULLS FIRST` ascending and `NULLS LAST` descending
 *   where the engine's default differs (GDEFSSQL_Dialect::nulls_low), then
 *   the entity row ascending: the final tiebreak;
 * - the total is a `COUNT(*)` of the same predicate, with no page; the page
 *   is `LIMIT ? OFFSET ?`, every match being INT64_MAX.
 *
 * ## Saved language copies
 *
 * A comparison of a translated, indexed field with constants, and a sort key on
 * one (the entity's own root field), can read a saved language copy
 * (model.h) in place of resolving the fallback order record by record. Which
 * to read is told per type by ::GDEFSSQL_CopyUse, and the choice must have
 * been read in the snapshot the statement runs in: the backend does that.
 * Columns, value languages, field-to-field comparisons, no-value tests,
 * `SOURCE` operands, field conditions, test columns and trims always read the
 * current tables, so a copy chooses rows and order and never what is shown.
 *
 * A nested query (nested_query.h) compiles to one statement of its own,
 * gdefssql_nested_compile().
 *
 * Anything else is refused with ::GDEFSSQL_ERR_UNSUPPORTED: a CONST operand
 * outside blind equality, a personal or group field, a node or flag this
 * compiler does not know. A statement that would need more parameters than the dialect allows
 * is ::GDEFSSQL_ERR_LIMIT. Nothing is ever answered differently.
 */

#ifndef GHOTI_IO_GDEFSSQL_COMPILE_H
#define GHOTI_IO_GDEFSSQL_COMPILE_H

#include <ghoti.io/defiant-storage-sql/macros.h>
#include <ghoti.io/defiant-storage-sql/allocator.h>
#include <ghoti.io/defiant-storage-sql/core.h>
#include <ghoti.io/defiant-storage-sql/dialect.h>
#include <ghoti.io/defiant-storage-sql/executor.h>
#include <ghoti.io/defiant-storage/model_backend.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Statement 0 of a compiled query: the total. */
#define GDEFSSQL_COMPILED_TOTAL 0
/** Statement 1 of a compiled query that is not count only: the page. */
#define GDEFSSQL_COMPILED_PAGE 1

/** What a statement reads for a type's translated, indexed fields. */
typedef enum GDEFSSQL_CopyRead {
  /** The current tables, resolving the query's fallback order. */
  GDEFSSQL_COPY_NONE = 0,
  /** The current tables' shared rows: no language of the order has a
   * translation in any record of the type, so every record shows its source. */
  GDEFSSQL_COPY_SHARED,
  /** A ready copy of the order's effective chain. */
  GDEFSSQL_COPY_SAVED
} GDEFSSQL_CopyRead;

/** The choice for one type. */
typedef struct GDEFSSQL_CopyUse {
  int read;            ///< A ::GDEFSSQL_CopyRead.
  uint64_t number;     ///< SAVED: the copy.
  /** SAVED: the ids of the fields the copy holds, as
   * GDEFSTOR_ModelCopy::fields spells them. A field it does not name is read
   * from the current tables. */
  const char * fields;
  size_t fields_len;   ///< SAVED: its length.
} GDEFSSQL_CopyUse;

/** A compiled query: one or two statements, each text and parameters. Opaque. */
typedef struct GDEFSSQL_Compiled GDEFSSQL_Compiled;

/**
 * @brief Compile a checked plan.
 *
 * @param dialect Checked with gdefssql_dialect_check().
 * @param qualifier What the executor returned for the tenant, or NULL.
 * @param plan A plan the port checked (model_backend.h). Its constants are
 *   borrowed: the compiled parameters point into it, so the plan must outlive
 *   the result.
 * @param type_numbers The number `N` of the queried type's tables, then of
 *   each type in GDEFSTOR_ModelPlan::exists_types, in order.
 * @param type_number_count `1 + plan->exists_count`.
 * @param copies NULL (the current tables), or `type_number_count` choices, in
 *   the order of @p type_numbers. Borrowed until the call returns.
 * @param allocator NULL uses the default.
 * @param out Receives the result; free it with gdefssql_compiled_free().
 * @return ::GDEFSSQL_OK, ::GDEFSSQL_ERR_INVALID, ::GDEFSSQL_ERR_UNSUPPORTED,
 *   ::GDEFSSQL_ERR_LIMIT, or ::GDEFSSQL_ERR_OOM.
 */
GDEFSSQL_API GDEFSSQL_Result gdefssql_query_compile(
    const GDEFSSQL_Dialect * dialect, const char * qualifier,
    const GDEFSTOR_ModelPlan * plan, const uint32_t * type_numbers,
    size_t type_number_count, const GDEFSSQL_CopyUse * copies,
    const GDEFSSQL_Allocator * allocator, GDEFSSQL_Compiled ** out);

/**
 * @brief Compile a checked nested plan (nested_query.h) to its one statement.
 *
 * The statement returns exactly the rows gdefstor_model_nested_scan() would,
 * in order: columns `pos`, four (list node, item number) pairs (unused ones
 * 0), the row's list total, the total of matches (on base rows), then the
 * value columns: each column of the query has its value and, where it has
 * them, its language and a personal value's subject. Columns read in the rows
 * of different list nodes share a value column where their SQL types are one,
 * so which result column holds which query column depends on the row's list
 * node, and only the backend that runs the statement is told. A row whose `pos`
 * is 0 is not a result row: it carries the total of a page past the end. The
 * text does not depend on the page size, the offset or the data.
 *
 * @param plan A plan the port checked. Its constants are borrowed.
 * @param type_numbers The number `N` of the tables of each of
 *   GDEFSTOR_ModelNestedPlan::types, in order.
 * @param type_number_count Their number.
 * @param copies NULL, or one choice for each of them.
 * @return ::GDEFSSQL_OK, ::GDEFSSQL_ERR_INVALID, ::GDEFSSQL_ERR_UNSUPPORTED,
 *   ::GDEFSSQL_ERR_LIMIT (too many parameters, joined tables or result
 *   columns, or a longer text than the dialect allows), or
 *   ::GDEFSSQL_ERR_OOM.
 */
GDEFSSQL_API GDEFSSQL_Result gdefssql_nested_compile(
    const GDEFSSQL_Dialect * dialect, const char * qualifier,
    const GDEFSTOR_ModelNestedPlan * plan, const uint32_t * type_numbers,
    size_t type_number_count, const GDEFSSQL_CopyUse * copies,
    const GDEFSSQL_Allocator * allocator, GDEFSSQL_Compiled ** out);

/** @return The statements: 1 for a count-only plan or a nested one, else 2. */
GDEFSSQL_API size_t gdefssql_compiled_count(const GDEFSSQL_Compiled * c);

/**
 * @brief The text of statement @p index. Borrowed until the result is freed.
 *
 * The total returns one row, one column: the count. The page returns a row per
 * entity in order, with columns (row, public id).
 */
GDEFSSQL_API GDEFSSQL_Result gdefssql_compiled_text(
    const GDEFSSQL_Compiled * c, size_t index, const char ** out_text,
    size_t * out_len);

/** @return The parameters statement @p index takes, 0 for an index out of range. */
GDEFSSQL_API size_t gdefssql_compiled_bind_count(const GDEFSSQL_Compiled * c,
    size_t index);

/**
 * @brief Parameter @p k (0-based; it binds at position `k + 1`) of statement
 * @p index. Its bytes are borrowed from the plan.
 */
GDEFSSQL_API GDEFSSQL_Result gdefssql_compiled_bind(
    const GDEFSSQL_Compiled * c, size_t index, size_t k, GDEFSSQL_Datum * out);

/** @brief Release a compiled query. NULL is ignored. */
GDEFSSQL_API void gdefssql_compiled_free(GDEFSSQL_Compiled * c);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GDEFSSQL_COMPILE_H */
