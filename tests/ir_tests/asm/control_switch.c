/* Phase 4: switch table and branch narrowing. */

int switch_small(int x)
{
  switch (x) {
    case 0: return 10;
    case 1: return 20;
    case 2: return 30;
    case 3: return 40;
    default: return 0;
  }
}

void sink(int);

int switch_calls(int x)
{
  switch (x) {
    case 0: sink(3); return 1;
    case 1: sink(x + 5); sink(9); return 2;
    case 2: sink(7); sink(x); return 3;
    case 3: sink(x * 3); return 4;
    case 4: sink(2); sink(4); return 5;
    default: return 0;
  }
}
