/* wide _BitInt arguments and results (SysV: two INTEGER eightbytes) */
typedef _BitInt(65) b65;
typedef unsigned _BitInt(100) u100;
typedef _BitInt(128) b128;
struct sb
{
  b128 v;
};
struct big
{
  char c;
  u100 v;
};
b65 neg65(b65 a);
u100 mix(int i, u100 a, double d, b128 b, u100 c);
b128 on_stack(long a, long b, long c, long d, long e, b128 x, long f);
struct sb wrap(struct sb a, b65 b);
struct big bump(struct big a);
long long va_sum(int n, ...);
