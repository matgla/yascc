/*
 *  TCC Memory Utilities - Rows keyed by a token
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

/* A hash table of rows that start with their key, `int tok`, never 0.  Rows are
 * never removed; one whose payload is cleared keeps its slot.  Zero-initialise
 * all but row_size (and dense). */
typedef struct TccTokMap
{
  int row_size;
  int dense; /* up to 3/4 full instead of 1/2: for a table that grows large */
  int count;
  int cap; /* 0 or a power of 2 */
  char *rows;
} TccTokMap;

#define TCC_TOK_MAP(row_type) {.row_size = sizeof(row_type)}

/* The row of `tok`, or NULL.  Good until the next tcc_tok_map_add. */
void *tcc_tok_map_find(const TccTokMap *m, int tok);

/* The same, after adding it, zeroed but for the key, when it is not there. */
void *tcc_tok_map_add(TccTokMap *m, int tok);

/* Frees the rows; the map is empty and usable again. */
void tcc_tok_map_clear(TccTokMap *m);
