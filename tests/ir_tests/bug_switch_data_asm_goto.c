/* A case body that an asm goto also enters is not replaced by the switch's data table (switch_to_data.c): the label would
 * lead into the emptied cases. */
#include <stdio.h>
#if defined(__x86_64__)
#define GOTO "jmp %l0"
#else
#define GOTO "b %l0"
#endif
__attribute__((noinline)) int returns(int x, int j)
{
  if (j)
    asm goto(GOTO : : : : lab);
  switch (x) {
  case 0: return 3;
  case 1: lab: return 9;
  case 2: return 4;
  case 3: return 17;
  case 4: return 21;
  }
  return 0;
}
__attribute__((noinline)) int assigns(int x, int j)
{
  int r = 1;
  if (j)
    asm goto(GOTO : : : : lab);
  switch (x) {
  case 0: r = 3; break;
  case 1: lab: r = 9; break;
  case 2: r = 4; break;
  case 3: r = 17; break;
  case 4: r = 21; break;
  }
  return r + x;
}
int main(void)
{
  for (int x = -1; x < 6; x++)
    printf("%d %d %d %d\n", returns(x, 0), returns(x, 1), assigns(x, 0), assigns(x, 1));
  return 0;
}
