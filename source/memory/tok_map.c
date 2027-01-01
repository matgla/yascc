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

#include "tcc.h"
#include "memory/tok_map.h"

/* The row of `tok`, or the free one it would take; the table is never full. */
static int *tok_map_probe(const TccTokMap *m, int tok)
{
  for (unsigned h = (unsigned)tok * 2654435761u;; h++)
  {
    int *row = (int *)(m->rows + (size_t)(h & (m->cap - 1)) * m->row_size);
    if (*row == tok || !*row)
      return row;
  }
}

static void tok_map_grow(TccTokMap *m)
{
  char *old = m->rows;
  int n = m->cap;
  m->cap = n ? 2 * n : 16;
  m->rows = tcc_mallocz((size_t)m->cap * m->row_size);
  for (int i = 0; i < n; i++)
  {
    int *row = (int *)(old + (size_t)i * m->row_size);
    if (*row)
      memcpy(tok_map_probe(m, *row), row, m->row_size);
  }
  tcc_free(old);
}

void *tcc_tok_map_find(const TccTokMap *m, int tok)
{
  int *row = m->cap ? tok_map_probe(m, tok) : NULL;
  return row && *row ? row : NULL;
}

void *tcc_tok_map_add(TccTokMap *m, int tok)
{
  int *row = tcc_tok_map_find(m, tok);
  if (row)
    return row;
  if (4 * (m->count + 1) > (m->dense ? 3 : 2) * m->cap)
    tok_map_grow(m);
  m->count++;
  row = tok_map_probe(m, tok);
  *row = tok;
  return row;
}

void tcc_tok_map_clear(TccTokMap *m)
{
  tcc_free(m->rows);
  m->rows = NULL;
  m->count = m->cap = 0;
}
