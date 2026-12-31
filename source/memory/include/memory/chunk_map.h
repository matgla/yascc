/*
 *  TCC Memory Utilities - Typed maps in chunks
 *
 *  Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#pragma once

#include <stddef.h>
#include <string.h>

/* A record per index, zero until written, for passes that keep one per temp or
 * per vreg.  They are kept in chunks and not in one array: that array was the
 * largest block a Zig kernel's biggest function asked for (160 KB), more than
 * the longest free run left on the board when four times as much was free.
 *
 * name_init(map, count, first): room for COUNT records.  FIRST is the caller's
 *   storage for the first chunk (TCC_CHUNK_MAP_CHUNK zeroed records in its
 *   frame, which must outlive the map), or NULL.  With it, a map of one chunk
 *   allocates nothing.
 * name_get(map, i): to read record I.  Good until the next name_mut.
 * name_mut(map, i): to write it.  Good until the cleanup. */
#define TCC_CHUNK_MAP_BITS 6
#define TCC_CHUNK_MAP_CHUNK (1 << TCC_CHUNK_MAP_BITS)

#define TCC_CHUNK_MAP_DEFINE_WITH_ALLOCATOR(name, type, allocate_zeroed, deallocate)                                  \
  typedef struct name                                                                                                 \
  {                                                                                                                   \
    type **chunks; /* a chunk is NULL until one of its records is written */                                          \
    type *one;     /* the table of a map of one chunk */                                                              \
    type *first;                                                                                                      \
    int num_chunks;                                                                                                   \
  } name;                                                                                                             \
                                                                                                                      \
  static inline __attribute__((unused)) void name##_init(name *map, int count, type *first)                           \
  {                                                                                                                   \
    map->num_chunks = (count + TCC_CHUNK_MAP_CHUNK - 1) >> TCC_CHUNK_MAP_BITS;                                        \
    map->one = NULL;                                                                                                  \
    map->first = first;                                                                                               \
    map->chunks = map->num_chunks > 1 ? (type **)allocate_zeroed((size_t)map->num_chunks * sizeof(type *)) : &map->one;\
    map->chunks[0] = first;                                                                                           \
  }                                                                                                                   \
                                                                                                                      \
  static inline __attribute__((unused)) const type *name##_get(const name *map, int i)                                \
  {                                                                                                                   \
    static const type nothing;                                                                                        \
    const type *chunk = map->chunks[i >> TCC_CHUNK_MAP_BITS];                                                         \
    return chunk ? &chunk[i & (TCC_CHUNK_MAP_CHUNK - 1)] : &nothing;                                                  \
  }                                                                                                                   \
                                                                                                                      \
  static inline __attribute__((unused)) type *name##_mut(name *map, int i)                                            \
  {                                                                                                                   \
    type **chunk = &map->chunks[i >> TCC_CHUNK_MAP_BITS];                                                             \
    if (!*chunk)                                                                                                      \
      *chunk = (type *)allocate_zeroed(TCC_CHUNK_MAP_CHUNK * sizeof(type));                                           \
    return &(*chunk)[i & (TCC_CHUNK_MAP_CHUNK - 1)];                                                                  \
  }                                                                                                                   \
                                                                                                                      \
  /* A map that was never initialised (all zero) is fine too. */                                                      \
  static inline __attribute__((unused)) void name##_cleanup(name *map)                                                \
  {                                                                                                                   \
    if (map->chunks == NULL)                                                                                          \
      return;                                                                                                         \
    for (int c = 0; c < map->num_chunks; c++)                                                                         \
      if (map->chunks[c] != map->first)                                                                               \
        deallocate(map->chunks[c]);                                                                                   \
    if (map->chunks != &map->one)                                                                                     \
      deallocate(map->chunks);                                                                                        \
    map->chunks = NULL;                                                                                               \
    map->num_chunks = 0;                                                                                              \
  }

#define TCC_CHUNK_MAP_DEFINE(name, type) TCC_CHUNK_MAP_DEFINE_WITH_ALLOCATOR(name, type, tcc_mallocz, tcc_free)

#define chunk_map(type) type __attribute__((cleanup(type##_cleanup)))
