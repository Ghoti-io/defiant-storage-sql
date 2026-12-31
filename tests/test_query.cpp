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
 * The query compiler (compile.h): golden texts for the form, every constant
 * bound, what is refused, the parameter limit, NULL placement per dialect,
 * the tiebreak and the total.
 */

#include <gtest/gtest.h>

#include "query_gen.h"
#include "test_util.h"

#include <random>
#include <regex>

using namespace tu;

namespace {

const int I = GDEFSTOR_FIELD_INTEGER;
const int D = GDEFSTOR_FIELD_DECIMAL;

/* A query tree built in the test's memory. */
struct Q {
  std::vector<std::unique_ptr<GDEFSTOR_QueryNode>> nodes;
  std::vector<std::unique_ptr<std::vector<const GDEFSTOR_QueryNode *>>> lists;
  std::vector<std::unique_ptr<std::vector<GDEFSTOR_Value>>> values;
  std::vector<std::unique_ptr<std::string>> strings;
  const char * Str(const std::string & s) {
    strings.push_back(std::make_unique<std::string>(s));
    return strings.back()->c_str();
  }
  GDEFSTOR_QueryOperand FieldOp(const std::string & path, int flags = 0) {
    GDEFSTOR_QueryOperand o;
    std::memset(&o, 0, sizeof o);
    o.kind = GDEFSTOR_QUERY_FIELD;
    o.field = Str(path);
    o.field_len = path.size();
    o.flags = flags;
    return o;
  }
  GDEFSTOR_QueryOperand Vals(const std::vector<V> & vs) {
    values.push_back(std::make_unique<std::vector<GDEFSTOR_Value>>());
    for (const auto & v : vs) {
      strings.push_back(std::make_unique<std::string>(v.s));
      V copy = v;
      GDEFSTOR_Value x = ValueOf(copy);
      x.bytes = (const uint8_t *)strings.back()->data();
      values.back()->push_back(x);
    }
    GDEFSTOR_QueryOperand o;
    std::memset(&o, 0, sizeof o);
    o.kind = GDEFSTOR_QUERY_VALUES;
    o.values = values.back()->data();
    o.value_count = values.back()->size();
    return o;
  }
  GDEFSTOR_QueryOperand MetaOp(int m, int flags = 0) {
    GDEFSTOR_QueryOperand o;
    std::memset(&o, 0, sizeof o);
    o.kind = GDEFSTOR_QUERY_META;
    o.meta = m;
    o.flags = flags;
    return o;
  }
  GDEFSTOR_QueryOperand EntityOp(int flags = 0) {
    GDEFSTOR_QueryOperand o;
    std::memset(&o, 0, sizeof o);
    o.kind = GDEFSTOR_QUERY_ENTITY;
    o.flags = flags;
    return o;
  }
  const GDEFSTOR_QueryNode * Cmp(int op, GDEFSTOR_QueryOperand l,
      GDEFSTOR_QueryOperand r) {
    nodes.push_back(std::make_unique<GDEFSTOR_QueryNode>());
    GDEFSTOR_QueryNode * n = nodes.back().get();
    std::memset(n, 0, sizeof *n);
    n->op = op;
    n->left = l;
    n->right = r;
    return n;
  }
  const GDEFSTOR_QueryNode * Op(int op, std::vector<const GDEFSTOR_QueryNode *> kids,
      const std::string & exists_type = "") {
    nodes.push_back(std::make_unique<GDEFSTOR_QueryNode>());
    GDEFSTOR_QueryNode * n = nodes.back().get();
    std::memset(n, 0, sizeof *n);
    n->op = op;
    lists.push_back(std::make_unique<std::vector<const GDEFSTOR_QueryNode *>>(kids));
    n->children = lists.back()->data();
    n->child_count = kids.size();
    if (!exists_type.empty()) {
      n->exists_type = Str(exists_type);
      n->exists_type_len = exists_type.size();
    }
    return n;
  }
};

struct Rigged : ::testing::Test {
  sqlstub::Rig rig;
  GDEFSSQL_Dialect dialect;
  void Open(const GDEFSSQL_Dialect & d, bool qualified) {
    dialect = d;
    ASSERT_EQ(GDEFSTOR_OK, sqlstub::OpenRig(rig, d, qualified, nullptr));
    ASSERT_EQ(GDEFSTOR_OK, Declare(rig.store, "shop.order", qgen::Order()));
    ASSERT_EQ(GDEFSTOR_OK, Declare(rig.store, "shop.cust", qgen::Customer()));
  }
  void TearDown() override {
    gdefstor_store_destroy(rig.store);
  }
};

/* What the port hands a backend, built the way the port builds it: the
 * declarations, one per EXISTS depth first, and the clamped page. */
struct Planned {
  GDEFSTOR_Type * type = nullptr;
  std::vector<GDEFSTOR_Type *> exists;
  GDEFSTOR_ModelPlan plan;
  std::vector<uint32_t> tnos;
  ~Planned() {
    gdefstor_type_free(type);
    for (auto * t : exists) {
      gdefstor_type_free(t);
    }
  }
};

void CollectExists(const GDEFSTOR_QueryNode * n, std::vector<std::string> & out) {
  if (n == nullptr) {
    return;
  }
  if (n->op == GDEFSTOR_QUERY_EXISTS) {
    out.push_back(std::string(n->exists_type, n->exists_type_len));
  }
  for (size_t i = 0; i < n->child_count; i++) {
    CollectExists(n->children[i], out);
  }
}

uint32_t TnoOf(const std::string & t) {
  return t == "shop.order" ? 1 : 2;
}

void PlanOf(GDEFSTOR_Store * store, const std::string & type,
    const GDEFSTOR_Query & q, int count_only, Planned & p) {
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_type_get(store, kTenant, 2, type.data(),
      type.size(), &p.type));
  std::vector<std::string> names;
  CollectExists(q.where, names);
  p.tnos.push_back(TnoOf(type));
  for (const auto & n : names) {
    GDEFSTOR_Type * t = nullptr;
    ASSERT_EQ(GDEFSTOR_OK, gdefstor_type_get(store, kTenant, 2, n.data(),
        n.size(), &t));
    p.exists.push_back(t);
    p.tnos.push_back(TnoOf(n));
  }
  std::memset(&p.plan, 0, sizeof p.plan);
  p.plan.alloc = gdefssql_allocator_default();
  p.plan.type = p.type;
  p.plan.query = &q;
  p.plan.exists_types = p.exists.data();
  p.plan.exists_count = p.exists.size();
  p.plan.count_only = count_only;
  p.plan.limit = q.limit == 0 ? UINT64_MAX
                 : (q.limit > GDEFSTOR_QUERY_LIMIT_MAX ? GDEFSTOR_QUERY_LIMIT_MAX
                                                       : q.limit);
}

struct Compiled {
  GDEFSSQL_Result rc = GDEFSSQL_ERR_INTERNAL;
  std::vector<std::string> text;
  std::vector<std::vector<GDEFSSQL_Datum>> binds;
};

Compiled CompileOf(const GDEFSSQL_Dialect & d, const char * qual,
    const Planned & p) {
  Compiled out;
  GDEFSSQL_Compiled * c = nullptr;
  out.rc = gdefssql_query_compile(&d, qual, &p.plan, p.tnos.data(),
      p.tnos.size(), nullptr, nullptr, &c);
  if (out.rc != GDEFSSQL_OK) {
    return out;
  }
  for (size_t i = 0; i < gdefssql_compiled_count(c); i++) {
    const char * t = nullptr;
    size_t n = 0;
    EXPECT_EQ(GDEFSSQL_OK, gdefssql_compiled_text(c, i, &t, &n));
    out.text.push_back(std::string(t, n));
    out.binds.emplace_back();
    for (size_t k = 0; k < gdefssql_compiled_bind_count(c, i); k++) {
      GDEFSSQL_Datum x;
      EXPECT_EQ(GDEFSSQL_OK, gdefssql_compiled_bind(c, i, k, &x));
      out.binds.back().push_back(x);
    }
  }
  gdefssql_compiled_free(c);
  return out;
}

GDEFSTOR_Query Query(const GDEFSTOR_QueryNode * where,
    const GDEFSTOR_QuerySort * sorts = nullptr, size_t nsorts = 0,
    uint64_t limit = 0, uint64_t offset = 0) {
  GDEFSTOR_Query q;
  std::memset(&q, 0, sizeof q);
  q.size = sizeof q;
  static const GDEFSTOR_QueryLanguage one = {"en", 2};
  q.languages = &one;
  q.language_count = 1;
  q.where = where;
  q.sorts = sorts;
  q.sort_count = nsorts;
  q.limit = limit;
  q.offset = offset;
  return q;
}

GDEFSTOR_QuerySort Sort(GDEFSTOR_QueryOperand key, int descending) {
  GDEFSTOR_QuerySort s;
  std::memset(&s, 0, sizeof s);
  s.key = key;
  s.descending = descending;
  return s;
}

class Compile : public Rigged {};

/* Every kind of operand and node of the form, in each dialect. The meaning of
 * each piece is argued in compile.c; the agreement sweep checks it. */
const GDEFSTOR_QueryNode * EveryForm(Q & b) {
  return b.Op(GDEFSTOR_QUERY_AND, {
      b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("number"), b.Vals({Txt("A1")})),
      b.Cmp(GDEFSTOR_QUERY_GT, b.FieldOp("lines.taxes.rate"), b.Vals({Num(D, 500)})),
      b.Cmp(GDEFSTOR_QUERY_IN, b.FieldOp("tags"), b.Vals({Txt("x"), Txt("y")})),
      b.Op(GDEFSTOR_QUERY_NOT, {b.Cmp(GDEFSTOR_QUERY_LT, b.FieldOp("placed"),
          b.MetaOp(GDEFSTOR_META_CREATED))}),
      b.Cmp(GDEFSTOR_QUERY_NE, b.EntityOp(), b.Vals({Ref("o2")})),
      b.Cmp(GDEFSTOR_QUERY_EQ, b.MetaOp(GDEFSTOR_META_CREATOR), b.Vals({Ref("u1")})),
      b.Op(GDEFSTOR_QUERY_OR, {}),
      b.Op(GDEFSTOR_QUERY_EXISTS, {b.Op(GDEFSTOR_QUERY_AND, {
          b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("order"), b.EntityOp(GDEFSTOR_QUERY_OUTER)),
          b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("name"), b.FieldOp("lines.sku", GDEFSTOR_QUERY_OUTER))})},
          "shop.cust")});
}

TEST_F(Compile, TheFormHasThisTextInEachDialect) {
  Open(sqlstub::StdDialect(), false);
  Q b;
  GDEFSTOR_QuerySort s[2] = {Sort(b.FieldOp("total"), 1),
      Sort(b.MetaOp(GDEFSTOR_META_CREATOR), 0)};
  GDEFSTOR_Query q = Query(EveryForm(b), s, 2, 10, 5);
  Planned p;
  PlanOf(rig.store, "shop.order", q, 0, p);
  Compiled c = CompileOf(sqlstub::StdDialect(), nullptr, p);
  ASSERT_EQ(GDEFSSQL_OK, c.rc);
  ASSERT_EQ(2u, c.text.size());
  EXPECT_EQ(std::string(
      "SELECT \"a0\".\"rid\", \"a0\".\"pid\" FROM \"t1_e\" \"a0\" JOIN \"t1_n\""
      " \"a1\" ON \"a1\".\"rid\" = \"a0\".\"rid\" LEFT JOIN \"t1_c0\" \"a2\" ON"
      " \"a2\".\"ent\" = \"a0\".\"rid\" AND \"a2\".\"lang\" = ? WHERE ((((\"a0"
      "\".\"rid\" IN (SELECT \"a3\".\"ent\" FROM \"t1_c0\" \"a3\" JOIN \"t1_e\""
      " \"a4\" ON \"a4\".\"rid\" = \"a3\".\"ent\" WHERE \"a3\".\"lang\" = ? AND"
      " NOT \"a4\".\"srclang\" IN (?) AND (\"a3\".\"v0\" = ?) UNION ALL SELECT "
      "\"a5\".\"ent\" FROM \"t1_c0\" \"a5\" JOIN \"t1_e\" \"a6\" ON \"a6\".\"ri"
      "d\" = \"a5\".\"ent\" WHERE \"a5\".\"lang\" = ? AND NOT EXISTS (SELECT NU"
      "LL FROM \"t1_c0\" \"a7\" WHERE \"a7\".\"ent\" = \"a5\".\"ent\" AND \"a7"
      "\".\"lang\" = ? AND (NOT \"a6\".\"srclang\" IN (?)) AND \"a7\".\"item\" "
      "= \"a5\".\"item\" AND \"a7\".\"v0\" IS NOT NULL) AND (\"a5\".\"v0\" = ?)"
      ")) AND (\"a0\".\"rid\" IN (SELECT \"a8\".\"ent\" FROM \"t1_c3\" \"a8\" J"
      "OIN \"t1_e\" \"a9\" ON \"a9\".\"rid\" = \"a8\".\"ent\" JOIN \"t1_c2\" \""
      "a10\" ON \"a10\".\"ent\" = \"a8\".\"ent\" AND \"a10\".\"lang\" = \"a8\"."
      "\"lang\" AND \"a10\".\"item\" = \"a8\".\"parent\" WHERE \"a8\".\"lang\" "
      "= ? AND NOT \"a9\".\"srclang\" IN (?) AND EXISTS (SELECT NULL FROM \"t1_"
      "c0\" \"a11\" WHERE \"a11\".\"ent\" = \"a8\".\"ent\" AND \"a11\".\"lang\""
      " = ? AND \"a11\".\"item\" = \"a10\".\"parent\" AND \"a11\".\"v9\" IS NOT"
      " NULL) AND (\"a8\".\"v0\" > ?) UNION ALL SELECT \"a12\".\"ent\" FROM \"t"
      "1_c3\" \"a12\" JOIN \"t1_e\" \"a13\" ON \"a13\".\"rid\" = \"a12\".\"ent"
      "\" JOIN \"t1_c2\" \"a14\" ON \"a14\".\"ent\" = \"a12\".\"ent\" AND \"a14"
      "\".\"lang\" = \"a12\".\"lang\" AND \"a14\".\"item\" = \"a12\".\"parent\""
      " WHERE \"a12\".\"lang\" = \"a13\".\"srclang\" AND NOT EXISTS (SELECT NUL"
      "L FROM \"t1_c0\" \"a15\" WHERE \"a15\".\"ent\" = \"a12\".\"ent\" AND \"a"
      "15\".\"lang\" = ? AND (NOT \"a13\".\"srclang\" IN (?)) AND \"a15\".\"ite"
      "m\" = \"a14\".\"parent\" AND \"a15\".\"v9\" IS NOT NULL) AND (\"a12\".\""
      "v0\" > ?)))) AND ((\"a0\".\"rid\" IN (SELECT \"a16\".\"ent\" FROM \"t1_c"
      "1\" \"a16\" JOIN \"t1_e\" \"a17\" ON \"a17\".\"rid\" = \"a16\".\"ent\" W"
      "HERE \"a16\".\"lang\" = ? AND NOT \"a17\".\"srclang\" IN (?) AND EXISTS "
      "(SELECT NULL FROM \"t1_c0\" \"a18\" WHERE \"a18\".\"ent\" = \"a16\".\"en"
      "t\" AND \"a18\".\"lang\" = ? AND \"a18\".\"item\" = \"a16\".\"parent\" A"
      "ND \"a18\".\"v3\" IS NOT NULL) AND \"a16\".\"v0\" IN (?, ?) UNION ALL SE"
      "LECT \"a19\".\"ent\" FROM \"t1_c1\" \"a19\" JOIN \"t1_e\" \"a20\" ON \"a"
      "20\".\"rid\" = \"a19\".\"ent\" WHERE \"a19\".\"lang\" = \"a20\".\"srclan"
      "g\" AND NOT EXISTS (SELECT NULL FROM \"t1_c0\" \"a21\" WHERE \"a21\".\"e"
      "nt\" = \"a19\".\"ent\" AND \"a21\".\"lang\" = ? AND (NOT \"a20\".\"srcla"
      "ng\" IN (?)) AND \"a21\".\"item\" = \"a19\".\"parent\" AND \"a21\".\"v3"
      "\" IS NOT NULL) AND \"a19\".\"v0\" IN (?, ?))) AND (NOT (\"a0\".\"rid\" "
      "IN (SELECT \"a22\".\"ent\" FROM \"t1_c0\" \"a22\" WHERE \"a22\".\"lang\""
      " = ? AND \"a22\".\"v2\" < \"a0\".\"created\"))))) AND (((NOT ((\"a0\".\""
      "pid\" = ?))) AND (\"a0\".\"creator\" IS NOT NULL AND (\"a0\".\"creator\""
      " = ?))) AND ((NULL IS NOT NULL) AND EXISTS (SELECT NULL FROM \"t2_e\" \""
      "a23\" JOIN \"t2_n\" \"a24\" ON \"a24\".\"rid\" = \"a23\".\"rid\" WHERE ("
      "(\"a23\".\"rid\" IN (SELECT \"a25\".\"ent\" FROM \"t2_c0\" \"a25\" JOIN "
      "\"t2_e\" \"a26\" ON \"a26\".\"rid\" = \"a25\".\"ent\" WHERE \"a25\".\"la"
      "ng\" = ? AND NOT \"a26\".\"srclang\" IN (?) AND \"a25\".\"v1\" = \"a0\"."
      "\"pid\" UNION ALL SELECT \"a27\".\"ent\" FROM \"t2_c0\" \"a27\" JOIN \"t"
      "2_e\" \"a28\" ON \"a28\".\"rid\" = \"a27\".\"ent\" WHERE \"a27\".\"lang"
      "\" = ? AND NOT EXISTS (SELECT NULL FROM \"t2_c0\" \"a29\" WHERE \"a29\"."
      "\"ent\" = \"a27\".\"ent\" AND \"a29\".\"lang\" = ? AND (NOT \"a28\".\"sr"
      "clang\" IN (?)) AND \"a29\".\"item\" = \"a27\".\"item\" AND \"a29\".\"v1"
      "\" IS NOT NULL) AND \"a27\".\"v1\" = \"a0\".\"pid\")) AND EXISTS (SELECT"
      " NULL FROM \"t2_c0\" \"a30\" LEFT JOIN \"t2_c0\" \"a32\" ON \"a32\".\"en"
      "t\" = \"a30\".\"ent\" AND \"a32\".\"lang\" = ? AND \"a32\".\"item\" = \""
      "a30\".\"item\" AND NOT \"a23\".\"srclang\" IN (?) JOIN \"t1_c2\" \"a31\""
      " ON \"a31\".\"ent\" = \"a0\".\"rid\" WHERE \"a30\".\"ent\" = \"a23\".\"r"
      "id\" AND \"a30\".\"lang\" = ? AND ((\"a31\".\"lang\" = ? AND NOT \"a0\"."
      "\"srclang\" IN (?) AND EXISTS (SELECT NULL FROM \"t1_c0\" \"a33\" WHERE "
      "\"a33\".\"ent\" = \"a31\".\"ent\" AND \"a33\".\"lang\" = ? AND \"a33\"."
      "\"item\" = \"a31\".\"parent\" AND \"a33\".\"v9\" IS NOT NULL)) OR (\"a31"
      "\".\"lang\" = \"a0\".\"srclang\" AND NOT EXISTS (SELECT NULL FROM \"t1_c"
      "0\" \"a34\" WHERE \"a34\".\"ent\" = \"a31\".\"ent\" AND \"a34\".\"lang\""
      " = ? AND (NOT \"a0\".\"srclang\" IN (?)) AND \"a34\".\"item\" = \"a31\"."
      "\"parent\" AND \"a34\".\"v9\" IS NOT NULL))) AND COALESCE(\"a32\".\"v0\""
      ", \"a30\".\"v0\") = \"a31\".\"v0\")))))) ORDER BY \"a2\".\"v1\" DESC, \""
      "a0\".\"creator\", \"a0\".\"rid\" LIMIT ? OFFSET ?"), c.text[1]);
  Compiled f = CompileOf(sqlstub::FakeDialect(), "s1", p);
  ASSERT_EQ(GDEFSSQL_OK, f.rc);
  EXPECT_EQ(std::string(
      "SELECT [a0].[rid], [a0].[pid] FROM [s1].[t1_e] [a0] JOIN [s1].[t1_n] [a1"
      "] ON [a1].[rid] = [a0].[rid] LEFT JOIN [s1].[t1_c0] [a2] ON [a2].[ent] ="
      " [a0].[rid] AND [a2].[lang] = :1 WHERE (((([a0].[rid] IN (SELECT [a3].[e"
      "nt] FROM [s1].[t1_c0] [a3] JOIN [s1].[t1_e] [a4] ON [a4].[rid] = [a3].[e"
      "nt] WHERE [a3].[lang] = :2 AND NOT [a4].[srclang] IN (:3) AND ([a3].[v0]"
      " = :4) UNION ALL SELECT [a5].[ent] FROM [s1].[t1_c0] [a5] JOIN [s1].[t1_"
      "e] [a6] ON [a6].[rid] = [a5].[ent] WHERE [a5].[lang] = :5 AND NOT EXISTS"
      " (SELECT NULL FROM [s1].[t1_c0] [a7] WHERE [a7].[ent] = [a5].[ent] AND ["
      "a7].[lang] = :6 AND (NOT [a6].[srclang] IN (:7)) AND [a7].[item] = [a5]."
      "[item] AND [a7].[v0] IS NOT NULL OFFSET 0) AND ([a5].[v0] = :8))) AND (["
      "a0].[rid] IN (SELECT [a8].[ent] FROM [s1].[t1_c3] [a8] JOIN [s1].[t1_e] "
      "[a9] ON [a9].[rid] = [a8].[ent] JOIN [s1].[t1_c2] [a10] ON [a10].[ent] ="
      " [a8].[ent] AND [a10].[lang] = [a8].[lang] AND [a10].[item] = [a8].[pare"
      "nt] WHERE [a8].[lang] = :9 AND NOT [a9].[srclang] IN (:10) AND EXISTS (S"
      "ELECT NULL FROM [s1].[t1_c0] [a11] WHERE [a11].[ent] = [a8].[ent] AND [a"
      "11].[lang] = :11 AND [a11].[item] = [a10].[parent] AND [a11].[v9] IS NOT"
      " NULL OFFSET 0) AND ([a8].[v0] > :12) UNION ALL SELECT [a12].[ent] FROM "
      "[s1].[t1_c3] [a12] JOIN [s1].[t1_e] [a13] ON [a13].[rid] = [a12].[ent] J"
      "OIN [s1].[t1_c2] [a14] ON [a14].[ent] = [a12].[ent] AND [a14].[lang] = ["
      "a12].[lang] AND [a14].[item] = [a12].[parent] WHERE [a12].[lang] = [a13]"
      ".[srclang] AND NOT EXISTS (SELECT NULL FROM [s1].[t1_c0] [a15] WHERE [a1"
      "5].[ent] = [a12].[ent] AND [a15].[lang] = :13 AND (NOT [a13].[srclang] I"
      "N (:14)) AND [a15].[item] = [a14].[parent] AND [a15].[v9] IS NOT NULL OF"
      "FSET 0) AND ([a12].[v0] > :15)))) AND (([a0].[rid] IN (SELECT [a16].[ent"
      "] FROM [s1].[t1_c1] [a16] JOIN [s1].[t1_e] [a17] ON [a17].[rid] = [a16]."
      "[ent] WHERE [a16].[lang] = :16 AND NOT [a17].[srclang] IN (:17) AND EXIS"
      "TS (SELECT NULL FROM [s1].[t1_c0] [a18] WHERE [a18].[ent] = [a16].[ent] "
      "AND [a18].[lang] = :18 AND [a18].[item] = [a16].[parent] AND [a18].[v3] "
      "IS NOT NULL OFFSET 0) AND [a16].[v0] IN (:19, :20) UNION ALL SELECT [a19"
      "].[ent] FROM [s1].[t1_c1] [a19] JOIN [s1].[t1_e] [a20] ON [a20].[rid] = "
      "[a19].[ent] WHERE [a19].[lang] = [a20].[srclang] AND NOT EXISTS (SELECT "
      "NULL FROM [s1].[t1_c0] [a21] WHERE [a21].[ent] = [a19].[ent] AND [a21].["
      "lang] = :21 AND (NOT [a20].[srclang] IN (:22)) AND [a21].[item] = [a19]."
      "[parent] AND [a21].[v3] IS NOT NULL OFFSET 0) AND [a19].[v0] IN (:23, :2"
      "4))) AND (NOT ([a0].[rid] IN (SELECT [a22].[ent] FROM [s1].[t1_c0] [a22]"
      " WHERE [a22].[lang] = :25 AND [a22].[v2] < [a0].[created]))))) AND (((NO"
      "T (([a0].[pid] = :26))) AND ([a0].[creator] IS NOT NULL AND ([a0].[creat"
      "or] = :27))) AND ((NULL IS NOT NULL) AND EXISTS (SELECT NULL FROM [s1].["
      "t2_e] [a23] JOIN [s1].[t2_n] [a24] ON [a24].[rid] = [a23].[rid] WHERE (("
      "[a23].[rid] IN (SELECT [a25].[ent] FROM [s1].[t2_c0] [a25] JOIN [s1].[t2"
      "_e] [a26] ON [a26].[rid] = [a25].[ent] WHERE [a25].[lang] = :28 AND NOT "
      "[a26].[srclang] IN (:29) AND [a25].[v1] = [a0].[pid] UNION ALL SELECT [a"
      "27].[ent] FROM [s1].[t2_c0] [a27] JOIN [s1].[t2_e] [a28] ON [a28].[rid] "
      "= [a27].[ent] WHERE [a27].[lang] = :30 AND NOT EXISTS (SELECT NULL FROM "
      "[s1].[t2_c0] [a29] WHERE [a29].[ent] = [a27].[ent] AND [a29].[lang] = :3"
      "1 AND (NOT [a28].[srclang] IN (:32)) AND [a29].[item] = [a27].[item] AND"
      " [a29].[v1] IS NOT NULL OFFSET 0) AND [a27].[v1] = [a0].[pid])) AND EXIS"
      "TS (SELECT NULL FROM [s1].[t2_c0] [a30] LEFT JOIN [s1].[t2_c0] [a32] ON "
      "[a32].[ent] = [a30].[ent] AND [a32].[lang] = :33 AND [a32].[item] = [a30"
      "].[item] AND NOT [a23].[srclang] IN (:34) JOIN [s1].[t1_c2] [a31] ON [a3"
      "1].[ent] = [a0].[rid] WHERE [a30].[ent] = [a23].[rid] AND [a30].[lang] ="
      " :35 AND (([a31].[lang] = :36 AND NOT [a0].[srclang] IN (:37) AND EXISTS"
      " (SELECT NULL FROM [s1].[t1_c0] [a33] WHERE [a33].[ent] = [a31].[ent] AN"
      "D [a33].[lang] = :38 AND [a33].[item] = [a31].[parent] AND [a33].[v9] IS"
      " NOT NULL OFFSET 0)) OR ([a31].[lang] = [a0].[srclang] AND NOT EXISTS (S"
      "ELECT NULL FROM [s1].[t1_c0] [a34] WHERE [a34].[ent] = [a31].[ent] AND ["
      "a34].[lang] = :39 AND (NOT [a0].[srclang] IN (:40)) AND [a34].[item] = ["
      "a31].[parent] AND [a34].[v9] IS NOT NULL OFFSET 0))) AND COALESCE([a32]."
      "[v0], [a30].[v0]) = [a31].[v0] OFFSET 0)) OFFSET 0)))) ORDER BY [a2].[v1"
      "] DESC NULLS LAST, [a0].[creator] NULLS FIRST, [a0].[rid] LIMIT :41 OFFS"
      "ET :42"), f.text[1]);
  /* The same parameters in the same order: only the words differ. */
  ASSERT_EQ(c.binds[1].size(), f.binds[1].size());
  ASSERT_EQ(42u, c.binds[1].size());
  for (size_t i = 0; i < c.binds[1].size(); i++) {
    EXPECT_EQ(c.binds[1][i].kind, f.binds[1][i].kind);
    EXPECT_EQ(c.binds[1][i].integer, f.binds[1][i].integer);
  }
  /* The languages bound: the order's one ("en"), for a translation row, a
   * list's marker and the source that stops the order; the language of no
   * language for the shared and source rows. */
  const std::pair<size_t, const char *> langs[] = {{0, ""}, {1, "en"},
      {2, "en"}, {4, ""}, {5, "en"}, {6, "en"}, {8, "en"}, {9, "en"},
      {10, "en"}, {12, "en"}, {13, "en"}, {15, "en"}, {16, "en"}, {17, "en"},
      {20, "en"}, {21, "en"}, {24, ""}, {27, "en"}, {28, "en"}, {29, ""},
      {30, "en"}, {31, "en"}, {32, "en"}, {33, "en"}, {34, ""}, {35, "en"},
      {36, "en"}, {37, "en"}, {38, "en"}, {39, "en"}};
  for (const auto & l : langs) {
    EXPECT_EQ(GDEFSSQL_DATUM_TEXT, c.binds[1][l.first].kind) << l.first;
    EXPECT_EQ(l.second, std::string(reinterpret_cast<const char *>(
        c.binds[1][l.first].bytes), c.binds[1][l.first].len)) << l.first;
  }
  EXPECT_EQ(GDEFSSQL_DATUM_TEXT, c.binds[1][3].kind);
  EXPECT_EQ(500, c.binds[1][11].integer);
  EXPECT_EQ(500, c.binds[1][14].integer);
  EXPECT_EQ(10, c.binds[1][40].integer);
  EXPECT_EQ(5, c.binds[1][41].integer);
  /* The total is the same predicate with no order and no page. */
  std::string page = c.text[1];
  std::string where = page.substr(page.find(" WHERE "), page.find(" ORDER BY ") -
      page.find(" WHERE "));
  EXPECT_EQ("SELECT COUNT(*) FROM \"t1_e\" \"a0\" JOIN \"t1_n\" \"a1\" ON "
            "\"a1\".\"rid\" = \"a0\".\"rid\"" + where, c.text[0]);
  EXPECT_EQ(39u, c.binds[0].size());
}

/* Every constant of a random query is a parameter: the text lexes in the
 * strict vocabulary (no digit, no quote, no word of a value), its
 * placeholders are exactly its parameters, and each constant is one of them. */
TEST_F(Compile, EveryConstantIsABind) {
  Open(sqlstub::StdDialect(), false);
  int checked = 0;
  for (int fake = 0; fake < 2; fake++) {
    GDEFSSQL_Dialect d = fake ? sqlstub::FakeDialect() : sqlstub::StdDialect();
    qgen::Gen g(4242 + (uint32_t)fake);
    g.distinct = true;
    for (int n = 0; n < 400; n++) {
      qgen::Gen::Built b;
      const char * type = g.Chance(4) ? "shop.cust" : "shop.order";
      g.Make(b, type);
      Planned p;
      PlanOf(rig.store, type, b.q, g.Chance(3), p);
      Compiled c = CompileOf(d, fake ? "s1" : nullptr, p);
      ASSERT_EQ(GDEFSSQL_OK, c.rc) << n;
      for (size_t i = 0; i < c.text.size(); i++) {
        sqlstub::Lexed lx;
        try {
          lx = sqlstub::Lex(d, c.text[i]);
        } catch (const std::exception & e) {
          ADD_FAILURE() << e.what() << "\n" << c.text[i];
          continue;
        }
        EXPECT_EQ((size_t)lx.params, c.binds[i].size()) << c.text[i];
        for (const auto & v : b.constants) {
          bool found = false;
          for (const auto & x : c.binds[i]) {
            if (v.type == GDEFSTOR_FIELD_TEXT || v.type == GDEFSTOR_FIELD_REFERENCE) {
              found |= x.kind == GDEFSSQL_DATUM_TEXT &&
                       std::string((const char *)x.bytes, x.len) == v.s;
            } else if (v.type == GDEFSTOR_FIELD_FLOAT) {
              found |= x.kind == GDEFSSQL_DATUM_REAL && x.real == v.r;
            } else {
              found |= x.kind == GDEFSSQL_DATUM_INT && x.integer == v.i;
            }
          }
          EXPECT_TRUE(found) << "a constant that is not a parameter in "
                             << c.text[i];
          if (!v.s.empty()) {
            EXPECT_EQ(std::string::npos, c.text[i].find(v.s)) << c.text[i];
          }
        }
        checked++;
      }
    }
  }
  EXPECT_GT(checked, 1000);
}

TEST_F(Compile, RefusesWhatIsOutsideTheForm) {
  Open(sqlstub::StdDialect(), false);
  struct Case {
    const char * why;
    std::function<void(Q &, GDEFSTOR_Query &)> make;
  };
  const std::vector<Case> cases = {
      {"a text constant", [](Q & b, GDEFSTOR_Query & q) {
         GDEFSTOR_QueryOperand o;
         std::memset(&o, 0, sizeof o);
         o.kind = GDEFSTOR_QUERY_CONST;
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("number"), o);
       }},
      {"a sort on a multiple", [](Q & b, GDEFSTOR_Query & q) {
         static GDEFSTOR_QuerySort s;
         s = Sort(b.FieldOp("tags"), 0);
         q.sorts = &s;
         q.sort_count = 1;
       }},
      {"a sort inside a group", [](Q & b, GDEFSTOR_Query & q) {
         static GDEFSTOR_QuerySort s;
         s = Sort(b.FieldOp("lines.sku"), 0);
         q.sorts = &s;
         q.sort_count = 1;
       }},
      {"five sort keys", [](Q & b, GDEFSTOR_Query & q) {
         static GDEFSTOR_QuerySort s[5];
         for (auto & x : s) {
           x = Sort(b.EntityOp(), 0);
         }
         q.sorts = s;
         q.sort_count = 5;
       }},
      {"a personal field", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("email"), b.Vals({Txt("a")}));
       }},
      {"a group", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("lines"), b.Vals({Txt("a")}));
       }},
      {"no such field", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("nope"), b.Vals({Txt("a")}));
       }},
      {"an EXISTS in an EXISTS", [](Q & b, GDEFSTOR_Query & q) {
         const GDEFSTOR_QueryNode * in = b.Op(GDEFSTOR_QUERY_EXISTS,
             {b.Op(GDEFSTOR_QUERY_TRUE, {})}, "shop.cust");
         q.where = b.Op(GDEFSTOR_QUERY_EXISTS, {in}, "shop.cust");
       }},
      {"OUTER outside an EXISTS", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("number", GDEFSTOR_QUERY_OUTER),
             b.Vals({Txt("a")}));
       }},
      {"an unknown flag", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("number", 4), b.Vals({Txt("a")}));
       }},
      {"an unknown node", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(99, b.FieldOp("number"), b.Vals({Txt("a")}));
       }},
      {"an unknown fact", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.MetaOp(99), b.Vals({Num(I, 1)}));
       }},
      {"text against an integer", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("number"), b.Vals({Num(I, 1)}));
       }},
      {"an order on text", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_LT, b.FieldOp("number"), b.Vals({Txt("a")}));
       }},
      {"two scales", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("total"),
             b.FieldOp("lines.taxes.rate"));
       }},
      {"IN a field", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Cmp(GDEFSTOR_QUERY_IN, b.FieldOp("number"), b.FieldOp("tags"));
       }},
      {"a NOT of two", [](Q & b, GDEFSTOR_Query & q) {
         q.where = b.Op(GDEFSTOR_QUERY_NOT, {b.Op(GDEFSTOR_QUERY_TRUE, {}),
             b.Op(GDEFSTOR_QUERY_TRUE, {})});
       }},
  };
  for (const auto & c : cases) {
    Q b;
    GDEFSTOR_Query q = Query(nullptr);
    c.make(b, q);
    Planned p;
    PlanOf(rig.store, "shop.order", q, 0, p);
    GDEFSSQL_Compiled * out = nullptr;
    GDEFSSQL_Result rc = gdefssql_query_compile(&dialect, nullptr, &p.plan,
        p.tnos.data(), p.tnos.size(), nullptr, nullptr, &out);
    EXPECT_EQ(GDEFSSQL_ERR_UNSUPPORTED, rc) << c.why;
    EXPECT_EQ(nullptr, out) << c.why;
    gdefssql_compiled_free(out);
  }
  /* And a plan that does not match its own tree. */
  Q b;
  GDEFSTOR_Query q = Query(b.Op(GDEFSTOR_QUERY_EXISTS, {b.Op(GDEFSTOR_QUERY_TRUE,
      {})}, "shop.cust"));
  Planned p;
  PlanOf(rig.store, "shop.order", q, 0, p);
  p.plan.exists_count = 0;
  p.tnos.resize(1);
  GDEFSSQL_Compiled * out = nullptr;
  EXPECT_EQ(GDEFSSQL_ERR_INVALID, gdefssql_query_compile(&dialect, nullptr,
      &p.plan, p.tnos.data(), p.tnos.size(), nullptr, nullptr, &out));
  EXPECT_EQ(GDEFSSQL_ERR_INVALID, gdefssql_query_compile(&dialect, "Bad",
      &p.plan, p.tnos.data(), p.tnos.size(), nullptr, nullptr, &out));
}

TEST_F(Compile, MoreParametersThanTheEngineTakesIsALimit) {
  GDEFSSQL_Dialect d = sqlstub::StdDialect();
  d.max_binds = 999;
  Open(d, false);
  std::vector<V> many;
  for (int i = 0; i < 248; i++) {
    many.push_back(Txt("v" + std::to_string(i)));
  }
  Q b;
  std::vector<const GDEFSTOR_QueryNode *> four;
  for (int k = 0; k < 4; k++) {
    four.push_back(b.Cmp(GDEFSTOR_QUERY_IN, b.FieldOp("lines.sku"), b.Vals(many)));
  }
  four.push_back(b.Cmp(GDEFSTOR_QUERY_IN, b.FieldOp("lines.sku"),
      b.Vals({Txt("a"), Txt("b"), Txt("c"), Txt("d"), Txt("e"),
      Txt("f"), Txt("g")})));
  GDEFSTOR_Query q = Query(b.Op(GDEFSTOR_QUERY_OR, four));
  q.language_count = 0; /* each constant bound once: the source alone */
  Planned p;
  PlanOf(rig.store, "shop.order", q, 0, p);
  GDEFSSQL_Compiled * out = nullptr;
  /* The total takes 999 (the 992 values and seven more) and fits; the page adds its
   * two and does not. */
  EXPECT_EQ(GDEFSSQL_ERR_LIMIT, gdefssql_query_compile(&d, nullptr, &p.plan,
      p.tnos.data(), p.tnos.size(), nullptr, nullptr, &out));
  p.plan.count_only = 1;
  ASSERT_EQ(GDEFSSQL_OK, gdefssql_query_compile(&d, nullptr, &p.plan,
      p.tnos.data(), p.tnos.size(), nullptr, nullptr, &out));
  gdefssql_compiled_free(out);
  std::vector<std::string> ids;
  uint64_t total = 0;
  EXPECT_EQ(GDEFSTOR_ERR_LIMIT, Ask(rig.store, "shop.order", q, &ids, &total));
  EXPECT_EQ(0, rig.engine->open_conns);
}

/* No value sorts first ascending and last descending: a dialect whose engine
 * already does that gets no clause, one whose engine does the opposite gets
 * both, and a key that is never NULL gets none. */
TEST_F(Compile, NullsAreWrittenWhereTheEngineDiffers) {
  Open(sqlstub::StdDialect(), false);
  Q b;
  GDEFSTOR_QuerySort s[3] = {Sort(b.FieldOp("total"), 0), Sort(b.FieldOp("placed"), 1),
      Sort(b.EntityOp(), 1)};
  GDEFSTOR_Query q = Query(nullptr, s, 3);
  Planned p;
  PlanOf(rig.store, "shop.order", q, 0, p);
  Compiled c = CompileOf(sqlstub::StdDialect(), nullptr, p);
  ASSERT_EQ(GDEFSSQL_OK, c.rc);
  EXPECT_NE(std::string::npos, c.text[1].find(
      "ORDER BY \"a2\".\"v1\", \"a2\".\"v2\" DESC, \"a0\".\"pid\" DESC, \"a0\".\"rid\" LIMIT"))
      << c.text[1];
  Compiled f = CompileOf(sqlstub::FakeDialect(), nullptr, p);
  ASSERT_EQ(GDEFSSQL_OK, f.rc);
  EXPECT_NE(std::string::npos, f.text[1].find(
      "ORDER BY [a2].[v1] NULLS FIRST, [a2].[v2] DESC NULLS LAST, [a0].[pid] DESC, [a0].[rid] LIMIT"))
      << f.text[1];
}

TEST_F(Compile, TheTiebreakIsTheRowAscending) {
  Open(sqlstub::StdDialect(), false);
  Q b;
  GDEFSTOR_Query plain = Query(nullptr);
  Planned p;
  PlanOf(rig.store, "shop.order", plain, 0, p);
  Compiled c = CompileOf(dialect, nullptr, p);
  ASSERT_EQ(GDEFSSQL_OK, c.rc);
  EXPECT_NE(std::string::npos, c.text[1].find(" ORDER BY \"a0\".\"rid\" LIMIT "))
      << c.text[1];
  GDEFSTOR_QuerySort s = Sort(b.MetaOp(GDEFSTOR_META_PUBLISHED), 1);
  GDEFSTOR_Query sorted = Query(nullptr, &s, 1);
  Planned p2;
  PlanOf(rig.store, "shop.order", sorted, 0, p2);
  c = CompileOf(dialect, nullptr, p2);
  EXPECT_NE(std::string::npos, c.text[1].find(
      " ORDER BY \"a1\".\"pub\" DESC, \"a0\".\"rid\" LIMIT ")) << c.text[1];
  /* Every match, when no limit is asked: the page is all of them. */
  EXPECT_EQ(INT64_MAX, c.binds[1][0].integer);
  EXPECT_EQ(0, c.binds[1][1].integer);
}

/* A copy is read by the statement that was told of one, in a filter and a
 * sort, and by no other; the shared rows take no language. */
TEST_F(Compile, ASavedCopyIsReadOnlyWhereOneIsChosen) {
  Open(sqlstub::StdDialect(), false);
  Q b;
  static const GDEFSTOR_QueryLanguage fr = {"fr", 2};
  GDEFSTOR_QuerySort s = Sort(b.FieldOp("number"), 0);
  GDEFSTOR_Query q =
      Query(b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("number"), b.Vals({Txt("x")})),
          &s, 1);
  q.languages = &fr;
  q.language_count = 1;
  Planned p;
  PlanOf(rig.store, "shop.order", q, 0, p);
  std::string ids;
  for (int i = 1; i <= 40; i++) {
    ids += (i == 1 ? "" : ",") + std::to_string(i);
  }
  for (int read : {static_cast<int>(GDEFSSQL_COPY_NONE),
           static_cast<int>(GDEFSSQL_COPY_SHARED),
           static_cast<int>(GDEFSSQL_COPY_SAVED)}) {
    GDEFSSQL_CopyUse use = {read, 7, ids.data(), ids.size()};
    GDEFSSQL_Compiled * c = nullptr;
    ASSERT_EQ(GDEFSSQL_OK, gdefssql_query_compile(&dialect, nullptr, &p.plan,
        p.tnos.data(), p.tnos.size(), &use, nullptr, &c));
    const char * t = nullptr;
    size_t n = 0;
    ASSERT_EQ(GDEFSSQL_OK,
        gdefssql_compiled_text(c, GDEFSSQL_COMPILED_PAGE, &t, &n));
    const std::string text(t, n);
    EXPECT_EQ(read == GDEFSSQL_COPY_SAVED,
        text.find("t1_l0") != std::string::npos) << text;
    EXPECT_EQ(read == GDEFSSQL_COPY_NONE,
        text.find("COALESCE") != std::string::npos) << text;
    gdefssql_compiled_free(c);
  }
}

/* A test column and a field condition are answered from the current tables,
 * a copy or none. */
TEST_F(Compile, ATestColumnAndAFieldConditionReadNoCopy) {
  Open(sqlstub::StdDialect(), false);
  Q b;
  static const GDEFSTOR_QueryLanguage fr = {"fr", 2};
  GDEFSTOR_Type * types[1] = {nullptr};
  ASSERT_EQ(GDEFSTOR_OK, gdefstor_type_get(rig.store, kTenant, 2,
      "shop.order", 10, &types[0]));
  const GDEFSTOR_QueryNode * is_x =
      b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("number"), b.Vals({Txt("x")}));
  GDEFSTOR_NestedCondition condition;
  std::memset(&condition, 0, sizeof condition);
  condition.size = sizeof condition;
  condition.field = "total";
  condition.field_len = 5;
  condition.when = is_x;
  GDEFSTOR_NestedTarget target;
  std::memset(&target, 0, sizeof target);
  target.size = sizeof target;
  target.type = "shop.order";
  target.type_len = 10;
  target.conditions = &condition;
  target.condition_count = 1;
  GDEFSTOR_NestedNode node;
  std::memset(&node, 0, sizeof node);
  node.size = sizeof node;
  node.kind = GDEFSTOR_NESTED_BASE;
  node.targets = &target;
  node.target_count = 1;
  GDEFSTOR_NestedColumn columns[2];
  std::memset(columns, 0, sizeof columns);
  columns[0].size = sizeof columns[0];
  columns[0].operand = b.FieldOp("total");
  columns[1].size = sizeof columns[1];
  columns[1].tests = &is_x;
  columns[1].test_count = 1;
  GDEFSTOR_NestedQuery query;
  std::memset(&query, 0, sizeof query);
  query.size = sizeof query;
  query.nodes = &node;
  query.node_count = 1;
  query.columns = columns;
  query.column_count = 2;
  query.languages = &fr;
  query.language_count = 1;
  query.limit = 10;
  GDEFSTOR_ModelNestedPlan plan;
  std::memset(&plan, 0, sizeof plan);
  plan.alloc = gdefssql_allocator_default();
  plan.query = &query;
  plan.types = types;
  plan.type_count = 1;
  const uint32_t tnos[1] = {1};
  const std::string ids = "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20";
  const GDEFSSQL_CopyUse use = {GDEFSSQL_COPY_SAVED, 7, ids.data(),
      ids.size()};
  GDEFSSQL_Compiled * c = nullptr;
  ASSERT_EQ(GDEFSSQL_OK, gdefssql_nested_compile(&dialect, nullptr, &plan,
      tnos, 1, &use, nullptr, &c));
  const char * t = nullptr;
  size_t n = 0;
  ASSERT_EQ(GDEFSSQL_OK, gdefssql_compiled_text(c, 0, &t, &n));
  const std::string text(t, n);
  EXPECT_EQ(std::string::npos, text.find("t1_l0")) << text;
  gdefssql_compiled_free(c);
  gdefstor_type_free(types[0]);
}

/* ---- a copy never costs a statement the engine would have taken --------- */

/* What a statement compiled to: its text and how many parameters it takes. */
struct Sized {
  GDEFSSQL_Result rc = GDEFSSQL_ERR_INTERNAL;
  std::string text;
  size_t binds = 0;
};

static Sized SizedOf(GDEFSSQL_Compiled * c, GDEFSSQL_Result rc, size_t index) {
  Sized out;
  out.rc = rc;
  if (rc == GDEFSSQL_OK) {
    const char * t = nullptr;
    size_t n = 0;
    EXPECT_EQ(GDEFSSQL_OK, gdefssql_compiled_text(c, index, &t, &n));
    out.text.assign(t, n);
    out.binds = gdefssql_compiled_bind_count(c, index);
  }
  gdefssql_compiled_free(c);
  return out;
}

static std::vector<V> Many(int n) {
  std::vector<V> many;
  for (int i = 0; i < n; i++) {
    many.push_back(Txt("v" + std::to_string(i)));
  }
  return many;
}

static const char * const kCopied =
    "1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20";

/* A sort by a copied field beside one by a field with no copy joins both the
 * translations and the copy. */
TEST_F(Compile, AFlatStatementACopyWouldPutOverALimitIsCompiledWithoutOne) {
  Open(sqlstub::StdDialect(), false);
  Q b;
  static const GDEFSTOR_QueryLanguage fr = {"fr", 2};
  GDEFSTOR_QuerySort s[2] = {Sort(b.FieldOp("number"), 0),
      Sort(b.FieldOp("weight"), 0)};
  /* One constant list holds at most GDEFSTOR_QUERY_MAX_TEXTS. */
  const GDEFSTOR_QueryNode * sku =
      b.Cmp(GDEFSTOR_QUERY_IN, b.FieldOp("lines.sku"), b.Vals(Many(200)));
  GDEFSTOR_Query q = Query(b.Op(GDEFSTOR_QUERY_AND, {sku, sku, sku}), s, 2);
  q.languages = &fr;
  q.language_count = 1;
  Planned p;
  PlanOf(rig.store, "shop.order", q, 0, p);
  const std::string ids = kCopied;
  const GDEFSSQL_CopyUse use = {GDEFSSQL_COPY_SAVED, 7, ids.data(),
      ids.size()};
  auto compile = [&](const GDEFSSQL_CopyUse * copies, size_t max_binds) {
    GDEFSSQL_Dialect d = sqlstub::StdDialect();
    d.max_binds = max_binds;
    GDEFSSQL_Compiled * c = nullptr;
    GDEFSSQL_Result rc = gdefssql_query_compile(&d, nullptr, &p.plan,
        p.tnos.data(), p.tnos.size(), copies, nullptr, &c);
    return SizedOf(c, rc, GDEFSSQL_COMPILED_PAGE);
  };
  const Sized plain = compile(nullptr, 32766);
  const Sized copy = compile(&use, 32766);
  ASSERT_EQ(GDEFSSQL_OK, plain.rc);
  ASSERT_EQ(GDEFSSQL_OK, copy.rc);
  ASSERT_LT(plain.binds, copy.binds);
  ASSERT_NE(std::string::npos, copy.text.find("t1_l0")) << copy.text;
  const Sized limited = compile(&use, plain.binds);
  ASSERT_EQ(GDEFSSQL_OK, limited.rc);
  EXPECT_EQ(plain.text, limited.text);
  EXPECT_EQ(std::string::npos, limited.text.find("t1_l0")) << limited.text;
}

/* A nested base of orders, one node, for the two tests below. */
struct OneNode {
  GDEFSTOR_Type * types[1] = {nullptr};
  GDEFSTOR_NestedTarget target;
  GDEFSTOR_NestedSort sort;
  GDEFSTOR_NestedNode node;
  GDEFSTOR_NestedQuery query;
  GDEFSTOR_ModelNestedPlan plan;
  void Build(GDEFSTOR_Store * store, const GDEFSTOR_QueryOperand & key,
      const GDEFSTOR_QueryNode * require) {
    ASSERT_EQ(GDEFSTOR_OK, gdefstor_type_get(store, kTenant, 2, "shop.order",
        10, &types[0]));
    std::memset(&target, 0, sizeof target);
    target.size = sizeof target;
    target.type = "shop.order";
    target.type_len = 10;
    std::memset(&sort, 0, sizeof sort);
    sort.size = sizeof sort;
    sort.key = key;
    std::memset(&node, 0, sizeof node);
    node.size = sizeof node;
    node.kind = GDEFSTOR_NESTED_BASE;
    node.targets = &target;
    node.target_count = 1;
    node.require = require;
    node.sorts = &sort;
    node.sort_count = 1;
    std::memset(&query, 0, sizeof query);
    query.size = sizeof query;
    query.nodes = &node;
    query.node_count = 1;
    query.limit = 10;
    std::memset(&plan, 0, sizeof plan);
    plan.alloc = gdefssql_allocator_default();
    plan.query = &query;
    plan.types = types;
    plan.type_count = 1;
  }
  Sized Compile(const GDEFSSQL_CopyUse * copies, size_t max_binds) {
    GDEFSSQL_Dialect d = sqlstub::StdDialect();
    d.max_binds = max_binds;
    const uint32_t tnos[1] = {1};
    GDEFSSQL_Compiled * c = nullptr;
    GDEFSSQL_Result rc = gdefssql_nested_compile(&d, nullptr, &plan, tnos, 1,
        copies, nullptr, &c);
    return SizedOf(c, rc, 0);
  }
  ~OneNode() {
    gdefstor_type_free(types[0]);
  }
};

/* The seek a `require` adds binds its constants a second time, with a copy
 * and, where the shared rows are read, without one. */
TEST_F(Compile, ASeekThatWouldPassALimitIsLeftOut) {
  Open(sqlstub::StdDialect(), false);
  Q b;
  static const GDEFSTOR_QueryLanguage fr = {"fr", 2};
  const GDEFSTOR_QueryNode * among =
      b.Cmp(GDEFSTOR_QUERY_IN, b.FieldOp("number"), b.Vals(Many(200)));
  OneNode f;
  f.Build(rig.store, b.FieldOp("number"),
      b.Op(GDEFSTOR_QUERY_AND, {among, among, among}));
  const std::string ids = kCopied;
  const GDEFSSQL_CopyUse saved = {GDEFSSQL_COPY_SAVED, 7, ids.data(),
      ids.size()};
  const GDEFSSQL_CopyUse shared = {GDEFSSQL_COPY_SHARED, 0, nullptr, 0};
  const struct {
    const char * what;
    const GDEFSSQL_CopyUse * use;
    size_t languages;
  } cases[] = {{"a saved copy", &saved, 1}, {"the shared rows", &shared, 1},
      {"no language", nullptr, 0}};
  for (const auto & one : cases) {
    f.query.languages = one.languages == 0 ? nullptr : &fr;
    f.query.language_count = one.languages;
    const Sized roomy = f.Compile(one.use, 32766);
    ASSERT_EQ(GDEFSSQL_OK, roomy.rc) << one.what;
    /* One parameter short of the whole statement: the seeks go, and their 600
     * constants with them. */
    const Sized limited = f.Compile(one.use, roomy.binds - 1);
    ASSERT_EQ(GDEFSSQL_OK, limited.rc) << one.what;
    ASSERT_LE(limited.binds + 600, roomy.binds) << one.what;
    EXPECT_EQ(std::string::npos, limited.text.find("t1_l0")) << limited.text;
  }
}

/* The base walks its sort key's index only where nothing narrows it, be the
 * narrowing on a field with a copy or with none. */
TEST_F(Compile, ARequireThatNarrowsLeavesTheSortIndexAlone) {
  Open(sqlstub::StdDialect(), false);
  Q b;
  static const GDEFSTOR_QueryLanguage fr = {"fr", 2};
  const std::string ids = kCopied;
  const GDEFSSQL_CopyUse use = {GDEFSSQL_COPY_SAVED, 7, ids.data(),
      ids.size()};
  const std::regex walk("FROM \"t1_l0\" \"a[0-9]+\" CROSS JOIN \"t1_e\"");
  const GDEFSTOR_QueryNode * const requires_[2] = {nullptr,
      b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("due"),
          b.Vals({Num(GDEFSTOR_FIELD_DATE, 1)}))};
  for (const GDEFSTOR_QueryNode * require : requires_) {
    OneNode f;
    f.Build(rig.store, b.FieldOp("number"), require);
    f.query.languages = &fr;
    f.query.language_count = 1;
    f.query.skip_total = 1;
    const Sized out = f.Compile(&use, 32766);
    ASSERT_EQ(GDEFSSQL_OK, out.rc);
    EXPECT_EQ(require == nullptr, std::regex_search(out.text, walk))
        << out.text;
  }
}

/* ---- the nested statement ------------------------------------------------ */

static GDEFSSQL_Result CompileNested(const GDEFSSQL_Dialect & d,
    const GDEFSTOR_ModelNestedPlan & plan, const uint32_t * tnos, size_t n) {
  GDEFSSQL_Compiled * c = nullptr;
  GDEFSSQL_Result rc =
      gdefssql_nested_compile(&d, nullptr, &plan, tnos, n, nullptr, nullptr, &c);
  gdefssql_compiled_free(c);
  return rc;
}

/* Customers, their orders listed with the number hidden until the order is
 * published, and only those customers for whom a row of a relation names one
 * of the listed orders' skus, or nothing where a line has none: the
 * membership rule read along a path. */
struct NestedForm {
  Q b;
  GDEFSTOR_NestedNode nodes[3];
  GDEFSTOR_NestedTarget targets[2];
  GDEFSTOR_NestedCondition conditions[2];
  GDEFSTOR_NestedColumn column;
  GDEFSTOR_NestedQuery query;
  GDEFSTOR_Type * types[3] = {nullptr, nullptr, nullptr};
  uint32_t tnos[3] = {2, 1, 3};
  GDEFSTOR_ModelNestedPlan plan;

  void Build(GDEFSTOR_Store * store, uint64_t limit) {
    static const GDEFSTOR_QueryLanguage one = {"en", 2};
    std::memset(nodes, 0, sizeof nodes);
    std::memset(targets, 0, sizeof targets);
    std::memset(conditions, 0, sizeof conditions);
    std::memset(&column, 0, sizeof column);
    std::memset(&query, 0, sizeof query);
    std::memset(&plan, 0, sizeof plan);
    const char * names[3] = {"shop.cust", "shop.order", "shop.member"};
    for (int i = 0; i < 3; i++) {
      if (types[i] == nullptr) {
        ASSERT_EQ(GDEFSTOR_OK, gdefstor_type_get(store, kTenant, 2, names[i],
            std::strlen(names[i]), &types[i]));
      }
      if (i == 2) {
        break;
      }
      targets[i].size = sizeof targets[i];
      targets[i].type = names[i];
      targets[i].type_len = std::strlen(names[i]);
    }
    for (int i = 0; i < 3; i++) {
      nodes[i].size = sizeof nodes[i];
    }
    /* One on a column, one on the field the list is reached by. */
    const char * hidden[2] = {"number", "buyer"};
    for (int i = 0; i < 2; i++) {
      conditions[i].size = sizeof conditions[i];
      conditions[i].field = hidden[i];
      conditions[i].field_len = std::strlen(hidden[i]);
      conditions[i].when = b.Cmp(GDEFSTOR_QUERY_EQ,
          b.MetaOp(GDEFSTOR_META_PUBLISHED),
          b.Vals({Num(GDEFSTOR_FIELD_BOOLEAN, 1)}));
    }
    targets[1].conditions = conditions;
    targets[1].condition_count = 2;
    nodes[0].kind = GDEFSTOR_NESTED_BASE;
    nodes[0].targets = &targets[0];
    nodes[0].target_count = 1;
    nodes[1].kind = GDEFSTOR_NESTED_REVERSE;
    nodes[1].field = "buyer";
    nodes[1].field_len = 5;
    nodes[1].targets = &targets[1];
    nodes[1].target_count = 1;
    nodes[1].listed = 1;
    nodes[2].kind = GDEFSTOR_NESTED_ITEMS;
    nodes[2].parent = 1;
    nodes[2].field = "lines";
    nodes[2].field_len = 5;
    GDEFSTOR_QueryOperand sku = b.FieldOp("lines.sku",
        GDEFSTOR_QUERY_OUTER | GDEFSTOR_QUERY_EMPTY_IF_NONE);
    sku.node = 2;
    nodes[0].require = b.Op(GDEFSTOR_QUERY_EXISTS,
        {b.Op(GDEFSTOR_QUERY_AND,
            {b.Cmp(GDEFSTOR_QUERY_EQ, b.FieldOp("c0"),
                 b.Vals({Txt("pr1")})),
                b.Cmp(GDEFSTOR_QUERY_EQ,
                    b.FieldOp("c1", GDEFSTOR_QUERY_EMPTY_IF_NONE), sku)})},
        "shop.member");
    column.size = sizeof column;
    column.operand = b.FieldOp("number");
    column.operand.node = 1;
    query.size = sizeof query;
    query.nodes = nodes;
    query.node_count = 3;
    query.columns = &column;
    query.column_count = 1;
    query.languages = &one;
    query.language_count = 1;
    query.limit = limit;
    plan.alloc = gdefssql_allocator_default();
    plan.query = &query;
    plan.types = types;
    plan.type_count = 3;
  }
  std::string Text(const GDEFSSQL_Dialect & d) {
    GDEFSSQL_Compiled * c = nullptr;
    EXPECT_EQ(GDEFSSQL_OK, gdefssql_nested_compile(&d, nullptr, &plan, tnos, 3,
        nullptr, nullptr, &c));
    if (c == nullptr) {
      return std::string();
    }
    EXPECT_EQ(1u, gdefssql_compiled_count(c));
    const char * t = nullptr;
    size_t n = 0;
    EXPECT_EQ(GDEFSSQL_OK, gdefssql_compiled_text(c, 0, &t, &n));
    std::string out(t, n);
    gdefssql_compiled_free(c);
    return out;
  }
  ~NestedForm() {
    for (GDEFSTOR_Type * t : types) {
      gdefstor_type_free(t);
    }
  }
};

/* One SELECT of the nested statement joins each single node's entity and
 * state: ten of them are over sixteen tables. */
TEST_F(Compile, ANestedPlanOverAnEngineLimitIsALimit) {
  Open(sqlstub::StdDialect(), false);
  ASSERT_EQ(GDEFSTOR_OK, Declare(rig.store, "shop.member",
      {Field("c0", qgen::T, qgen::IDX), Field("c1", qgen::T, qgen::IDX)}));
  NestedForm f;
  f.Build(rig.store, 10);

  GDEFSTOR_NestedTarget cust;
  std::memset(&cust, 0, sizeof cust);
  cust.size = sizeof cust;
  cust.type = "shop.cust";
  cust.type_len = 9;
  GDEFSTOR_NestedTarget order = cust;
  order.type = "shop.order";
  order.type_len = 10;
  GDEFSTOR_NestedNode nodes[11];
  GDEFSTOR_NestedColumn columns[10];
  std::memset(nodes, 0, sizeof nodes);
  std::memset(columns, 0, sizeof columns);
  nodes[0].size = sizeof nodes[0];
  nodes[0].kind = GDEFSTOR_NESTED_BASE;
  nodes[0].targets = &order;
  nodes[0].target_count = 1;
  for (int i = 1; i < 11; i++) {
    nodes[i].size = sizeof nodes[i];
    nodes[i].kind = GDEFSTOR_NESTED_FOLLOW;
    nodes[i].field = "buyer";
    nodes[i].field_len = 5;
    nodes[i].targets = &cust;
    nodes[i].target_count = 1;
    columns[i - 1].size = sizeof columns[0];
    columns[i - 1].operand = f.b.FieldOp("name");
    columns[i - 1].operand.node = (size_t)i;
  }
  GDEFSTOR_NestedQuery joined = f.query;
  joined.nodes = nodes;
  joined.node_count = 11;
  joined.columns = columns;
  joined.column_count = 10;
  GDEFSTOR_ModelNestedPlan plan = f.plan;
  plan.query = &joined;
  GDEFSSQL_Dialect d = sqlstub::StdDialect();
  EXPECT_EQ(GDEFSSQL_OK, CompileNested(d, plan, f.tnos, 3));
  d.max_joins = 16;
  EXPECT_EQ(GDEFSSQL_ERR_LIMIT, CompileNested(d, plan, f.tnos, 3));
  /* Ten columns of the base's rows take ten result columns, after the eleven
   * every statement has. */
  d = sqlstub::StdDialect();
  d.max_columns = 16;
  EXPECT_EQ(GDEFSSQL_ERR_LIMIT, CompileNested(d, plan, f.tnos, 3));
  d = sqlstub::StdDialect();
  d.max_statement = 100;
  EXPECT_EQ(GDEFSSQL_ERR_LIMIT, CompileNested(d, plan, f.tnos, 3));
  d.max_statement = 0;
  EXPECT_EQ(GDEFSSQL_OK, CompileNested(d, plan, f.tnos, 3));
  d = sqlstub::StdDialect();

  /* Six lists of two hundred values are more than the oldest limit on
   * parameters. */
  std::vector<const GDEFSTOR_QueryNode *> all = {f.nodes[0].require};
  for (int k = 0; k < 6; k++) {
    std::vector<V> many;
    for (int i = 0; i < 200; i++) {
      many.push_back(Txt("v" + std::to_string(k * 200 + i)));
    }
    all.push_back(f.b.Cmp(GDEFSTOR_QUERY_IN, f.b.FieldOp("name"),
        f.b.Vals(many)));
  }
  f.nodes[0].require = f.b.Op(GDEFSTOR_QUERY_AND, all);
  d = sqlstub::StdDialect();
  EXPECT_EQ(GDEFSSQL_OK, CompileNested(d, f.plan, f.tnos, 3));
  d.max_binds = 999;
  EXPECT_EQ(GDEFSSQL_ERR_LIMIT, CompileNested(d, f.plan, f.tnos, 3));
}

TEST_F(Compile, ANestedStatementIsOneTextWhateverThePage) {
  Open(sqlstub::StdDialect(), false);
  ASSERT_EQ(GDEFSTOR_OK, Declare(rig.store, "shop.member",
      {Field("c0", qgen::T, qgen::IDX), Field("c1", qgen::T, qgen::IDX)}));
  NestedForm f;
  f.Build(rig.store, 10);
  std::string ten = f.Text(dialect);
  f.query.limit = 200;
  f.query.offset = 40;
  f.query.row_budget = 7;
  EXPECT_EQ(ten, f.Text(dialect));
  EXPECT_EQ(std::string(
      "WITH \"page\" AS MATERIALIZED (SELECT \"a0\".\"r1\", \"a0\".\"total\", R"
      "OW_NUMBER() OVER (ORDER BY \"a0\".\"r1\") AS \"pos\" FROM (SELECT \"a1\""
      ".\"rid\" AS \"r1\", COUNT(*) OVER () AS \"total\" FROM \"t2_e\" \"a1\" C"
      "ROSS JOIN \"t2_n\" \"a2\" ON \"a2\".\"rid\" = \"a1\".\"rid\" WHERE \"a1"
      "\".\"rev\" > ? AND EXISTS (SELECT NULL FROM \"t2_n\" \"a3\" WHERE \"a3\""
      ".\"rid\" = \"a1\".\"rid\" AND \"a3\".\"del\" = ? AND (EXISTS (SELECT NUL"
      "L FROM (SELECT CAST(? AS INTEGER) AS \"one\") \"a7\" CROSS JOIN \"t1_e\""
      " \"a8\" ON \"a8\".\"rev\" > ? AND EXISTS (SELECT NULL FROM \"t1_n\" \"a9"
      "\" WHERE \"a9\".\"rid\" = \"a8\".\"rid\" AND \"a9\".\"del\" = ?) AND EXI"
      "STS (SELECT NULL FROM \"t1_n\" \"a10\" WHERE \"a10\".\"rid\" = \"a8\".\""
      "rid\" AND (((\"a10\".\"pub\" = ?)))) AND COALESCE((SELECT \"a11\".\"v4\""
      " FROM \"t1_c0\" \"a11\" WHERE \"a11\".\"ent\" = \"a8\".\"rid\" AND \"a11"
      "\".\"lang\" = ? AND NOT \"a8\".\"srclang\" IN (?)), (SELECT \"a12\".\"v4"
      "\" FROM \"t1_c0\" \"a12\" WHERE \"a12\".\"ent\" = \"a8\".\"rid\" AND \"a"
      "12\".\"lang\" = ?)) = \"a1\".\"pid\" LEFT JOIN \"t1_n\" \"a13\" ON \"a13"
      "\".\"rid\" = \"a8\".\"rid\" CROSS JOIN \"t1_c2\" \"a14\" ON \"a14\".\"en"
      "t\" = \"a8\".\"rid\" AND EXISTS (SELECT NULL FROM \"t1_c2\" \"a15\" WHER"
      "E \"a15\".\"ent\" = \"a14\".\"ent\" AND \"a15\".\"item\" = \"a14\".\"ite"
      "m\" AND \"a15\".\"lang\" = \"a14\".\"lang\" AND ((\"a15\".\"lang\" = ? A"
      "ND NOT \"a8\".\"srclang\" IN (?) AND EXISTS (SELECT NULL FROM \"t1_c0\" "
      "\"a16\" WHERE \"a16\".\"ent\" = \"a15\".\"ent\" AND \"a16\".\"lang\" = ?"
      " AND \"a16\".\"item\" = \"a15\".\"parent\" AND \"a16\".\"v9\" IS NOT NUL"
      "L)) OR (\"a15\".\"lang\" = \"a8\".\"srclang\" AND NOT EXISTS (SELECT NUL"
      "L FROM \"t1_c0\" \"a17\" WHERE \"a17\".\"ent\" = \"a15\".\"ent\" AND \"a"
      "17\".\"lang\" = ? AND (NOT \"a8\".\"srclang\" IN (?)) AND \"a17\".\"item"
      "\" = \"a15\".\"parent\" AND \"a17\".\"v9\" IS NOT NULL)))) CROSS JOIN \""
      "t3_c0\" \"a6\" ON \"a6\".\"v1\" = \"a14\".\"v0\" AND \"a6\".\"lang\" = ?"
      " CROSS JOIN \"t3_e\" \"a4\" ON \"a4\".\"rid\" = \"a6\".\"ent\" CROSS JOI"
      "N \"t3_n\" \"a5\" ON \"a5\".\"rid\" = \"a4\".\"rid\" WHERE (CASE WHEN ("
      "\"a6\".\"v0\" IS NOT NULL AND (\"a6\".\"v0\" = ?)) THEN (NULL IS NULL) E"
      "LSE (NULL IS NOT NULL) END AND (NULL IS NULL))) OR (EXISTS (SELECT NULL "
      "FROM (SELECT CAST(? AS INTEGER) AS \"one\") \"a18\" CROSS JOIN \"t1_e\" "
      "\"a19\" ON \"a19\".\"rev\" > ? AND EXISTS (SELECT NULL FROM \"t1_n\" \"a"
      "20\" WHERE \"a20\".\"rid\" = \"a19\".\"rid\" AND \"a20\".\"del\" = ?) AN"
      "D EXISTS (SELECT NULL FROM \"t1_n\" \"a21\" WHERE \"a21\".\"rid\" = \"a1"
      "9\".\"rid\" AND (((\"a21\".\"pub\" = ?)))) AND COALESCE((SELECT \"a22\"."
      "\"v4\" FROM \"t1_c0\" \"a22\" WHERE \"a22\".\"ent\" = \"a19\".\"rid\" AN"
      "D \"a22\".\"lang\" = ? AND NOT \"a19\".\"srclang\" IN (?)), (SELECT \"a2"
      "3\".\"v4\" FROM \"t1_c0\" \"a23\" WHERE \"a23\".\"ent\" = \"a19\".\"rid"
      "\" AND \"a23\".\"lang\" = ?)) = \"a1\".\"pid\" LEFT JOIN \"t1_n\" \"a24"
      "\" ON \"a24\".\"rid\" = \"a19\".\"rid\" CROSS JOIN \"t1_c2\" \"a25\" ON "
      "\"a25\".\"ent\" = \"a19\".\"rid\" AND EXISTS (SELECT NULL FROM \"t1_c2\""
      " \"a26\" WHERE \"a26\".\"ent\" = \"a25\".\"ent\" AND \"a26\".\"item\" = "
      "\"a25\".\"item\" AND \"a26\".\"lang\" = \"a25\".\"lang\" AND ((\"a26\"."
      "\"lang\" = ? AND NOT \"a19\".\"srclang\" IN (?) AND EXISTS (SELECT NULL "
      "FROM \"t1_c0\" \"a27\" WHERE \"a27\".\"ent\" = \"a26\".\"ent\" AND \"a27"
      "\".\"lang\" = ? AND \"a27\".\"item\" = \"a26\".\"parent\" AND \"a27\".\""
      "v9\" IS NOT NULL)) OR (\"a26\".\"lang\" = \"a19\".\"srclang\" AND NOT EX"
      "ISTS (SELECT NULL FROM \"t1_c0\" \"a28\" WHERE \"a28\".\"ent\" = \"a26\""
      ".\"ent\" AND \"a28\".\"lang\" = ? AND (NOT \"a19\".\"srclang\" IN (?)) A"
      "ND \"a28\".\"item\" = \"a26\".\"parent\" AND \"a28\".\"v9\" IS NOT NULL)"
      "))) WHERE COALESCE(\"a25\".\"v0\", ?) = ?) AND EXISTS (SELECT NULL FROM "
      "\"t3_c0\" \"a31\" CROSS JOIN \"t3_e\" \"a29\" ON \"a29\".\"rid\" = \"a31"
      "\".\"ent\" CROSS JOIN \"t3_n\" \"a30\" ON \"a30\".\"rid\" = \"a29\".\"ri"
      "d\" WHERE \"a31\".\"lang\" = ? AND ((\"a31\".\"v0\" = ?) AND CASE WHEN ("
      "\"a31\".\"v1\" = ? OR \"a31\".\"v1\" IS NULL) THEN (NULL IS NULL) ELSE ("
      "NULL IS NOT NULL) END))))) ORDER BY \"a1\".\"rid\" LIMIT ? OFFSET ?) \"a"
      "0\") SELECT \"a32\".\"pos\" AS \"pos\", CAST(? AS INTEGER) AS \"n1\", CA"
      "ST(? AS INTEGER) AS \"i1\", CAST(? AS INTEGER) AS \"n2\", CAST(? AS INTE"
      "GER) AS \"i2\", CAST(? AS INTEGER) AS \"n3\", CAST(? AS INTEGER) AS \"i3"
      "\", CAST(? AS INTEGER) AS \"n4\", CAST(? AS INTEGER) AS \"i4\", CAST(NUL"
      "L AS INTEGER) AS \"list_total\", \"a32\".\"total\" AS \"base_total\", CA"
      "ST(NULL AS TEXT) AS \"v0\", CAST(NULL AS TEXT) AS \"v1\" FROM \"page\" "
      "\"a32\" LEFT JOIN \"t2_e\" \"a33\" ON \"a33\".\"rid\" = \"a32\".\"r1\" L"
      "EFT JOIN \"t2_n\" \"a34\" ON \"a34\".\"rid\" = \"a33\".\"rid\" UNION ALL"
      " SELECT \"a35\".\"pos\" AS \"pos\", CAST(? AS INTEGER) AS \"n1\", \"a35"
      "\".\"i1\" AS \"i1\", CAST(? AS INTEGER) AS \"n2\", CAST(? AS INTEGER) AS"
      " \"i2\", CAST(? AS INTEGER) AS \"n3\", CAST(? AS INTEGER) AS \"i3\", CAS"
      "T(? AS INTEGER) AS \"n4\", CAST(? AS INTEGER) AS \"i4\", \"a35\".\"total"
      "\" AS \"list_total\", CAST(NULL AS INTEGER) AS \"base_total\", CASE WHEN"
      " (((\"a48\".\"pub\" = ?))) THEN COALESCE((SELECT \"a49\".\"v0\" FROM \"t"
      "1_c0\" \"a49\" WHERE \"a49\".\"ent\" = \"a47\".\"rid\" AND \"a49\".\"lan"
      "g\" = ? AND NOT \"a47\".\"srclang\" IN (?)), (SELECT \"a50\".\"v0\" FROM"
      " \"t1_c0\" \"a50\" WHERE \"a50\".\"ent\" = \"a47\".\"rid\" AND \"a50\"."
      "\"lang\" = ?)) END AS \"v0\", CASE WHEN (((\"a48\".\"pub\" = ?))) THEN C"
      "ASE WHEN (SELECT \"a51\".\"v0\" FROM \"t1_c0\" \"a51\" WHERE \"a51\".\"e"
      "nt\" = \"a47\".\"rid\" AND \"a51\".\"lang\" = ? AND NOT \"a47\".\"srclan"
      "g\" IN (?)) IS NOT NULL THEN CAST(? AS TEXT) ELSE \"a47\".\"srclang\" EN"
      "D END AS \"v1\" FROM (SELECT \"a36\".\"pos\", \"a36\".\"i1\", \"a36\".\""
      "total\", \"a36\".\"item\", \"a36\".\"ilang\", \"a36\".\"r1\" FROM (SELEC"
      "T \"a37\".\"pos\", ROW_NUMBER() OVER (PARTITION BY \"a37\".\"pos\" ORDER"
      " BY \"a37\".\"rid\") AS \"i1\", COUNT(*) OVER (PARTITION BY \"a37\".\"po"
      "s\") AS \"total\", \"a37\".\"item\", \"a37\".\"ilang\", \"a37\".\"r1\" F"
      "ROM (SELECT DISTINCT \"a38\".\"pos\" AS \"pos\", \"a41\".\"rid\" AS \"ri"
      "d\", CAST(NULL AS INTEGER) AS \"item\", CAST(NULL AS TEXT) AS \"ilang\","
      " \"a41\".\"rid\" AS \"r1\" FROM \"page\" \"a38\" LEFT JOIN \"t2_e\" \"a3"
      "9\" ON \"a39\".\"rid\" = \"a38\".\"r1\" LEFT JOIN \"t2_n\" \"a40\" ON \""
      "a40\".\"rid\" = \"a39\".\"rid\" CROSS JOIN \"t1_e\" \"a41\" ON \"a41\"."
      "\"rev\" > ? AND EXISTS (SELECT NULL FROM \"t1_n\" \"a42\" WHERE \"a42\"."
      "\"rid\" = \"a41\".\"rid\" AND \"a42\".\"del\" = ?) AND EXISTS (SELECT NU"
      "LL FROM \"t1_n\" \"a43\" WHERE \"a43\".\"rid\" = \"a41\".\"rid\" AND ((("
      "\"a43\".\"pub\" = ?)))) AND COALESCE((SELECT \"a44\".\"v4\" FROM \"t1_c0"
      "\" \"a44\" WHERE \"a44\".\"ent\" = \"a41\".\"rid\" AND \"a44\".\"lang\" "
      "= ? AND NOT \"a41\".\"srclang\" IN (?)), (SELECT \"a45\".\"v4\" FROM \"t"
      "1_c0\" \"a45\" WHERE \"a45\".\"ent\" = \"a41\".\"rid\" AND \"a45\".\"lan"
      "g\" = ?)) = \"a39\".\"pid\" LEFT JOIN \"t1_n\" \"a46\" ON \"a46\".\"rid"
      "\" = \"a41\".\"rid\" WHERE (NULL IS NULL)) \"a37\") \"a36\" WHERE \"a36"
      "\".\"i1\" <= ?) \"a35\" LEFT JOIN \"t1_e\" \"a47\" ON \"a47\".\"rid\" = "
      "\"a35\".\"r1\" LEFT JOIN \"t1_n\" \"a48\" ON \"a48\".\"rid\" = \"a47\"."
      "\"rid\" UNION ALL SELECT CAST(? AS INTEGER), CAST(? AS INTEGER), CAST(? "
      "AS INTEGER), CAST(? AS INTEGER), CAST(? AS INTEGER), CAST(? AS INTEGER),"
      " CAST(? AS INTEGER), CAST(? AS INTEGER), CAST(? AS INTEGER), CAST(NULL A"
      "S INTEGER), (SELECT COUNT(*) FROM \"t2_e\" \"a52\" WHERE \"a52\".\"rev\""
      " > ? AND EXISTS (SELECT NULL FROM \"t2_n\" \"a53\" WHERE \"a53\".\"rid\""
      " = \"a52\".\"rid\" AND \"a53\".\"del\" = ? AND (EXISTS (SELECT NULL FROM"
      " (SELECT CAST(? AS INTEGER) AS \"one\") \"a57\" CROSS JOIN \"t1_e\" \"a5"
      "8\" ON \"a58\".\"rev\" > ? AND EXISTS (SELECT NULL FROM \"t1_n\" \"a59\""
      " WHERE \"a59\".\"rid\" = \"a58\".\"rid\" AND \"a59\".\"del\" = ?) AND EX"
      "ISTS (SELECT NULL FROM \"t1_n\" \"a60\" WHERE \"a60\".\"rid\" = \"a58\"."
      "\"rid\" AND (((\"a60\".\"pub\" = ?)))) AND COALESCE((SELECT \"a61\".\"v4"
      "\" FROM \"t1_c0\" \"a61\" WHERE \"a61\".\"ent\" = \"a58\".\"rid\" AND \""
      "a61\".\"lang\" = ? AND NOT \"a58\".\"srclang\" IN (?)), (SELECT \"a62\"."
      "\"v4\" FROM \"t1_c0\" \"a62\" WHERE \"a62\".\"ent\" = \"a58\".\"rid\" AN"
      "D \"a62\".\"lang\" = ?)) = \"a52\".\"pid\" LEFT JOIN \"t1_n\" \"a63\" ON"
      " \"a63\".\"rid\" = \"a58\".\"rid\" CROSS JOIN \"t1_c2\" \"a64\" ON \"a64"
      "\".\"ent\" = \"a58\".\"rid\" AND EXISTS (SELECT NULL FROM \"t1_c2\" \"a6"
      "5\" WHERE \"a65\".\"ent\" = \"a64\".\"ent\" AND \"a65\".\"item\" = \"a64"
      "\".\"item\" AND \"a65\".\"lang\" = \"a64\".\"lang\" AND ((\"a65\".\"lang"
      "\" = ? AND NOT \"a58\".\"srclang\" IN (?) AND EXISTS (SELECT NULL FROM "
      "\"t1_c0\" \"a66\" WHERE \"a66\".\"ent\" = \"a65\".\"ent\" AND \"a66\".\""
      "lang\" = ? AND \"a66\".\"item\" = \"a65\".\"parent\" AND \"a66\".\"v9\" "
      "IS NOT NULL)) OR (\"a65\".\"lang\" = \"a58\".\"srclang\" AND NOT EXISTS "
      "(SELECT NULL FROM \"t1_c0\" \"a67\" WHERE \"a67\".\"ent\" = \"a65\".\"en"
      "t\" AND \"a67\".\"lang\" = ? AND (NOT \"a58\".\"srclang\" IN (?)) AND \""
      "a67\".\"item\" = \"a65\".\"parent\" AND \"a67\".\"v9\" IS NOT NULL)))) C"
      "ROSS JOIN \"t3_c0\" \"a56\" ON \"a56\".\"v1\" = \"a64\".\"v0\" AND \"a56"
      "\".\"lang\" = ? CROSS JOIN \"t3_e\" \"a54\" ON \"a54\".\"rid\" = \"a56\""
      ".\"ent\" CROSS JOIN \"t3_n\" \"a55\" ON \"a55\".\"rid\" = \"a54\".\"rid"
      "\" WHERE (CASE WHEN (\"a56\".\"v0\" IS NOT NULL AND (\"a56\".\"v0\" = ?)"
      ") THEN (NULL IS NULL) ELSE (NULL IS NOT NULL) END AND (NULL IS NULL))) O"
      "R (EXISTS (SELECT NULL FROM (SELECT CAST(? AS INTEGER) AS \"one\") \"a68"
      "\" CROSS JOIN \"t1_e\" \"a69\" ON \"a69\".\"rev\" > ? AND EXISTS (SELECT"
      " NULL FROM \"t1_n\" \"a70\" WHERE \"a70\".\"rid\" = \"a69\".\"rid\" AND "
      "\"a70\".\"del\" = ?) AND EXISTS (SELECT NULL FROM \"t1_n\" \"a71\" WHERE"
      " \"a71\".\"rid\" = \"a69\".\"rid\" AND (((\"a71\".\"pub\" = ?)))) AND CO"
      "ALESCE((SELECT \"a72\".\"v4\" FROM \"t1_c0\" \"a72\" WHERE \"a72\".\"ent"
      "\" = \"a69\".\"rid\" AND \"a72\".\"lang\" = ? AND NOT \"a69\".\"srclang"
      "\" IN (?)), (SELECT \"a73\".\"v4\" FROM \"t1_c0\" \"a73\" WHERE \"a73\"."
      "\"ent\" = \"a69\".\"rid\" AND \"a73\".\"lang\" = ?)) = \"a52\".\"pid\" L"
      "EFT JOIN \"t1_n\" \"a74\" ON \"a74\".\"rid\" = \"a69\".\"rid\" CROSS JOI"
      "N \"t1_c2\" \"a75\" ON \"a75\".\"ent\" = \"a69\".\"rid\" AND EXISTS (SEL"
      "ECT NULL FROM \"t1_c2\" \"a76\" WHERE \"a76\".\"ent\" = \"a75\".\"ent\" "
      "AND \"a76\".\"item\" = \"a75\".\"item\" AND \"a76\".\"lang\" = \"a75\"."
      "\"lang\" AND ((\"a76\".\"lang\" = ? AND NOT \"a69\".\"srclang\" IN (?) A"
      "ND EXISTS (SELECT NULL FROM \"t1_c0\" \"a77\" WHERE \"a77\".\"ent\" = \""
      "a76\".\"ent\" AND \"a77\".\"lang\" = ? AND \"a77\".\"item\" = \"a76\".\""
      "parent\" AND \"a77\".\"v9\" IS NOT NULL)) OR (\"a76\".\"lang\" = \"a69\""
      ".\"srclang\" AND NOT EXISTS (SELECT NULL FROM \"t1_c0\" \"a78\" WHERE \""
      "a78\".\"ent\" = \"a76\".\"ent\" AND \"a78\".\"lang\" = ? AND (NOT \"a69"
      "\".\"srclang\" IN (?)) AND \"a78\".\"item\" = \"a76\".\"parent\" AND \"a"
      "78\".\"v9\" IS NOT NULL)))) WHERE COALESCE(\"a75\".\"v0\", ?) = ?) AND E"
      "XISTS (SELECT NULL FROM \"t3_c0\" \"a81\" CROSS JOIN \"t3_e\" \"a79\" ON"
      " \"a79\".\"rid\" = \"a81\".\"ent\" CROSS JOIN \"t3_n\" \"a80\" ON \"a80"
      "\".\"rid\" = \"a79\".\"rid\" WHERE \"a81\".\"lang\" = ? AND ((\"a81\".\""
      "v0\" = ?) AND CASE WHEN (\"a81\".\"v1\" = ? OR \"a81\".\"v1\" IS NULL) T"
      "HEN (NULL IS NULL) ELSE (NULL IS NOT NULL) END)))))), CAST(NULL AS TEXT)"
      " AS \"v0\", CAST(NULL AS TEXT) AS \"v1\" WHERE NOT EXISTS (SELECT NULL F"
      "ROM \"page\") ORDER BY \"pos\", \"n1\", \"i1\", \"n2\", \"i2\", \"n3\", "
      "\"i3\", \"n4\", \"i4\" LIMIT ?"), ten);
}

}  // namespace

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
