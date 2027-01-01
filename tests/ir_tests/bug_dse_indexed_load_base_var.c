/* ssa:dce removed both definitions of a pointer that only an indexed load reads.
 *
 * `(*(c ? &none : &pool[i])).imm` keeps the pointer in a variable with one
 * definition per arm, and the read becomes a LOAD_INDEXED off it.  The unified
 * dead-store pass marked the memory the load reads live, but not the variable
 * holding its base: both stores to it looked dead and the load went through an
 * undefined register.  The compiler's own operand accessors have this shape. */
#include <stdio.h>

typedef struct { int vr, imm; } Op;
typedef struct { int pad[4]; Op *pool; } Ir;
typedef struct { unsigned short base; unsigned char op; } Quad;

const unsigned char has_dest[4] = {0, 1, 2, 3};
static const Op none = {-1, 77};

static inline const Op *dest(const Ir *ir, const Quad *q)
{
  if (!(has_dest[q->op] & 1))
    return &none;
  const unsigned at = q->base;
  return &ir->pool[at];
}

__attribute__((noinline)) int dest_imm(const Ir *ir, const Quad *q) { return (*dest(ir, q)).imm; }

int main(void)
{
  Op pool[3] = {{1, 10}, {2, 20}, {3, 30}};
  Ir ir = {{0}, pool};
  Quad q[4] = {{0, 0}, {1, 1}, {2, 2}, {2, 3}};
  for (int i = 0; i < 4; i++)
    printf("%d\n", dest_imm(&ir, &q[i]));
  return 0;
}
