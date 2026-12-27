/*
 *  TCC IR regression test - a jump queued in front of a join another edge enters
 *
 *  Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation.
 */
/* ra:branch_thread sent an edge past a join to a NOP just before the next
 * join, and in the same round put a jump in front of that next join for the
 * path that runs into it.  The edge ran on from the NOP into the jump, so
 * `cur == 0` took the arm for `cur != 0`: walk() read next[0]. */
int printf(const char *, ...);

static int errors, calls;

__attribute__((noinline)) void err(const char *m)
{
  errors++;
  printf("err %s\n", m);
}

__attribute__((noinline)) int same(int a, int b)
{
  calls++;
  return a == b;
}

__attribute__((noinline)) int walk(int want, int *next, int n, int kind)
{
  int cur = next[3];
  int last = kind; /* the store in the loop is what leaves the NOP */
  for (int j = 0; j < n;)
  {
    if (!cur && kind != 3)
      err("few");
    if (cur && !same(want, cur))
      err("bad");
    last = kind;
    cur = cur ? next[cur] : 0;
    j++;
  }
  return cur + last;
}

int main(void)
{
  int next[4] = {1000, 0, 1, 2};
  int r = walk(2, next, 4, 3);
  printf("%d %d %d\n", r, errors, calls);
  errors = calls = 0;
  r = walk(1, next, 3, 4);
  printf("%d %d %d\n", r, errors, calls);
  return 0;
}
