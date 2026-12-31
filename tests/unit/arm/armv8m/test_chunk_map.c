/*
 *  TCC Memory Utilities - Chunk map unit tests
 *
 *  Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation.
 */

#include "memory/chunk_map.h"

#include "ut.h"

#include <stdlib.h>

static int allocation_count;
static int deallocation_count;
static size_t largest_allocation;

static void *test_allocate_zeroed(size_t size)
{
  allocation_count++;
  if (size > largest_allocation)
    largest_allocation = size;
  return calloc(1, size);
}

static void test_deallocate(void *value)
{
  if (value)
    deallocation_count++;
  free(value);
}

typedef struct
{
  int a, b, c;
} Rec;

TCC_CHUNK_MAP_DEFINE_WITH_ALLOCATOR(TestMap, Rec, test_allocate_zeroed, test_deallocate)

static void reset_counts(void)
{
  allocation_count = deallocation_count = 0;
  largest_allocation = 0;
}

UT_TEST(test_chunk_map_of_one_chunk_uses_the_callers_storage)
{
  Rec first[TCC_CHUNK_MAP_CHUNK] = {{0}};
  TestMap map;

  reset_counts();
  TestMap_init(&map, TCC_CHUNK_MAP_CHUNK, first);
  TestMap_mut(&map, TCC_CHUNK_MAP_CHUNK - 1)->b = 47;
  UT_ASSERT(TestMap_get(&map, TCC_CHUNK_MAP_CHUNK - 1) == &first[TCC_CHUNK_MAP_CHUNK - 1]);
  UT_ASSERT_EQ(TestMap_get(&map, TCC_CHUNK_MAP_CHUNK - 1)->b, 47);
  TestMap_cleanup(&map);
  UT_ASSERT_EQ(allocation_count, 0);
  UT_ASSERT_EQ(deallocation_count, 0);
  return 0;
}

UT_TEST(test_chunk_map_allocates_a_chunk_on_its_first_write)
{
  TestMap map;

  reset_counts();
  TestMap_init(&map, 10 * TCC_CHUNK_MAP_CHUNK + 1, NULL);
  UT_ASSERT_EQ(map.num_chunks, 11);
  UT_ASSERT_EQ(allocation_count, 1); /* the table */
  for (int i = 0; i < 10 * TCC_CHUNK_MAP_CHUNK + 1; i++)
    UT_ASSERT_EQ(TestMap_get(&map, i)->a, 0);
  UT_ASSERT_EQ(allocation_count, 1);

  TestMap_mut(&map, 10 * TCC_CHUNK_MAP_CHUNK)->a = 1;
  TestMap_mut(&map, 3 * TCC_CHUNK_MAP_CHUNK)->a = 2;
  TestMap_mut(&map, 3 * TCC_CHUNK_MAP_CHUNK + 5)->a = 3;
  UT_ASSERT_EQ(allocation_count, 3);
  UT_ASSERT_EQ(TestMap_get(&map, 10 * TCC_CHUNK_MAP_CHUNK)->a, 1);
  UT_ASSERT_EQ(TestMap_get(&map, 3 * TCC_CHUNK_MAP_CHUNK)->a, 2);
  UT_ASSERT_EQ(TestMap_get(&map, 3 * TCC_CHUNK_MAP_CHUNK + 5)->a, 3);
  UT_ASSERT_EQ(TestMap_get(&map, 3 * TCC_CHUNK_MAP_CHUNK + 4)->a, 0);
  UT_ASSERT_EQ(largest_allocation, TCC_CHUNK_MAP_CHUNK * sizeof(Rec));
  TestMap_cleanup(&map);
  UT_ASSERT_EQ(deallocation_count, 3);
  return 0;
}

UT_TEST(test_chunk_map_keeps_the_callers_first_chunk_in_a_larger_map)
{
  Rec first[TCC_CHUNK_MAP_CHUNK] = {{0}};
  TestMap map;

  reset_counts();
  TestMap_init(&map, TCC_CHUNK_MAP_CHUNK + 1, first);
  TestMap_mut(&map, 0)->c = 5;
  TestMap_mut(&map, TCC_CHUNK_MAP_CHUNK)->c = 6;
  UT_ASSERT_EQ(first[0].c, 5);
  UT_ASSERT_EQ(TestMap_get(&map, TCC_CHUNK_MAP_CHUNK)->c, 6);
  TestMap_cleanup(&map);
  UT_ASSERT_EQ(allocation_count, 2);
  UT_ASSERT_EQ(deallocation_count, 2);
  return 0;
}

UT_TEST(test_chunk_map_cleanup_of_an_unused_map)
{
  reset_counts();
  {
    chunk_map(TestMap) never = {0};
    chunk_map(TestMap) empty = {0};
    TestMap_init(&empty, 0, NULL);
  }
  UT_ASSERT_EQ(allocation_count, 0);
  UT_ASSERT_EQ(deallocation_count, 0);
  return 0;
}
