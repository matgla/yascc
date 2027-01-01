/*
 *  TCC Memory Utilities - token map unit tests
 *
 *  Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation.
 */

#include "tcc.h"
#include "memory/tok_map.h"

#include "ut.h"

typedef struct MapRow
{
  int tok;
  int payload[3];
} MapRow;

static int map_check(int dense)
{
  TccTokMap m = {.row_size = sizeof(MapRow), .dense = dense};
  const int n = 1000;

  UT_ASSERT(tcc_tok_map_find(&m, 7) == NULL);
  for (int i = 1; i <= n; i++)
  {
    MapRow *r = tcc_tok_map_add(&m, i * 64);
    UT_ASSERT_EQ(r->tok, i * 64);
    UT_ASSERT_EQ(r->payload[2], 0);
    r->payload[2] = i;
  }
  UT_ASSERT_EQ(m.count, n);
  UT_ASSERT(dense ? 4 * m.count <= 3 * m.cap : 2 * m.count <= m.cap);
  for (int i = 1; i <= n; i++)
  {
    MapRow *r = tcc_tok_map_find(&m, i * 64);
    UT_ASSERT(r != NULL && r->payload[2] == i);
    UT_ASSERT(tcc_tok_map_add(&m, i * 64) == (void *)r);
    UT_ASSERT(tcc_tok_map_find(&m, i * 64 + 1) == NULL);
  }
  UT_ASSERT_EQ(m.count, n);

  tcc_tok_map_clear(&m);
  UT_ASSERT(tcc_tok_map_find(&m, 64) == NULL);
  UT_ASSERT(tcc_tok_map_add(&m, 64) != NULL);
  tcc_tok_map_clear(&m);
  return 0;
}

UT_TEST(test_tok_map_half_full)
{
  return map_check(0);
}

UT_TEST(test_tok_map_dense)
{
  return map_check(1);
}
