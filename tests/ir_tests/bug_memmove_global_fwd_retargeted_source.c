/* The source pointer of a struct copy names &g1 in its last definition above
 * the copy, but a write through its address retargets it before the copy
 * runs: ssa:memmove_global_fwd read g1 for the fields of g2. */
#include <stdio.h>
#include <string.h>

struct S { int a, b, c, d, e, f, g, h, i, j, k, l; };
struct S g1 = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
struct S g2 = {21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

__attribute__((noinline)) void retarget(struct S **q)
{
  *q = &g2;
}

__attribute__((noinline)) int by_call(void)
{
  struct S *p = &g1;
  retarget(&p);
  struct S y = *p;
  return y.b + y.j;
}

__attribute__((noinline)) int in_branches(int c)
{
  struct S *p = 0;
  struct S **q = &p;
  if (c)
    p = &g2;
  else
    p = &g1;
  if (c > 5)
    retarget(q);
  struct S y;
  memcpy(&y, p, sizeof y);
  return y.b + y.j;
}

__attribute__((noinline)) int in_loop(int n)
{
  struct S *p = &g1, *other = 0;
  int r = 0;
  retarget(n > 100 ? &p : &other);
  for (int i = 0; i < n; i++) {
    struct S y;
    memcpy(&y, p, sizeof y);
    r += y.b + y.j;
    p = &g2;
  }
  return r;
}

int main(void)
{
  printf("%d\n", by_call());
  printf("%d %d %d\n", in_branches(0), in_branches(1), in_branches(9));
  printf("%d\n", in_loop(3));
  return 0;
}
