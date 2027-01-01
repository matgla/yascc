/* add_deref_fold moved a load out of the loop that changes what it reads.
 *
 * `while (nb > r->nb)`: the address `r + 188` is computed in front of the loop,
 * the load through it is in the loop's test.  The fold turned the pair into one
 * indexed load at the address's place.  It looked for a store, a call or a jump
 * in between, but not for a jump *to* there: the loop comes back to the test, and
 * the value it compares was read once, before the call in the body wrote it. */
#include <stdio.h>

typedef struct { int pad[47]; int nb; } Mark;
static int nb;
static int *stk[8];
static Mark mark;
static int freed;

__attribute__((noinline)) static void release(int *p)
{
  freed += *p;
  mark.nb++; /* what the loop test reads */
}

__attribute__((noinline)) static void unwind(const Mark *r)
{
  while (nb > r->nb)
    release(stk[--nb]);
}

int main(void)
{
  int v[8] = {1, 2, 4, 8, 16, 32, 64, 128};
  for (int i = 0; i < 8; i++)
    stk[i] = &v[i];
  nb = 8;
  unwind(&mark);
  printf("nb=%d mark=%d freed=%d\n", nb, mark.nb, freed);
  return 0;
}
