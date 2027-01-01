/* gcc's register-preference hints on both targets: '*' before a letter, '#'
 * before the rest of an alternative.  x86_64 had its own constraint check,
 * without them: "unknown constraint '#'". */
#include <stdio.h>

#ifdef __x86_64__
#define MOV "movl %1, %0"
#else
#define MOV "mov %0, %1"
#endif

__attribute__((noinline)) static int hash(int x)
{
  int r;
  __asm__(MOV : "=r"(r) : "r#m"(x));
  return r;
}

__attribute__((noinline)) static int star(int x)
{
  int r;
  __asm__(MOV : "=r"(r) : "*r"(x));
  return r;
}

__attribute__((noinline)) static int alternatives(int x)
{
  int r;
  __asm__(MOV : "=r,r"(r) : "r#m,*r"(x));
  return r;
}

__attribute__((noinline)) static int hash_then_alternative(int x)
{
  int r;
  __asm__(MOV : "=r,r"(r) : "#m,r"(x));
  return r;
}

int main(void)
{
  printf("%d %d %d %d\n", hash(5), star(6), alternatives(7), hash_then_alternative(8));
  return 0;
}
