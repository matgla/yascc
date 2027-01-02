/* yasc slices as arguments past the registers, results, members and static tables */
#pragma yasc
#include <stdio.h>

typedef []const int Ints;
struct box
{
  char tag;
  []const int v;
  [:0]const char name;
};
static const int nums[6] = {1, 2, 3, 4, 5, 6};
static const []const int rows[] = {nums, nums};
static const struct box sbox = {'s', nums, "static"};

__attribute__((noinline)) static int sum([]const int s)
{
  int t = 0;
  for (unsigned i = 0; i < s.len; i++)
    t += s[i];
  return t;
}

__attribute__((noinline)) static []const int middle([]const int s) { return s[1:s.len - 1]; }

__attribute__((noinline)) static []const int pick(int c, []const int a, []const int b)
{
  if (c)
    return a;
  return b;
}

__attribute__((noinline)) static int many(int a, []const int s, int b, []const int t, int c, []const int u, int d,
                                          [:0]const char z)
{
  return a + b * 10 + c * 100 + d * 1000 + sum(s) * 10000 + sum(t) * 1000000 + (int)(u.len * 7 + z.len);
}

__attribute__((noinline)) static struct box boxed([]const int s, [:0]const char n)
{
  struct box b = {'b', s, n};
  return b;
}

__attribute__((noinline)) static void swap(inout Ints *a, inout Ints *b)
{
  []const int t = *a;
  *a = *b;
  *b = t;
}

int main(void)
{
  int local[4] = {10, 20, 30, 40};
  []const int l = local;
  @discard(printf("%d %d\n", sum(middle(nums)), sum(middle(middle(nums)))));
  @discard(printf("%d %d\n", sum(pick(1, l, nums)), sum(pick(0, l, nums))));
  @discard(printf("%d\n", many(1, nums[0:2], 2, nums[4:5], 3, l, 4, "abcde")));
  struct box b = boxed(l[2:], "box");
  @discard(printf("%c %d %u %s\n", b.tag, sum(b.v), b.name.len, b.name.ptr));
  @discard(printf("%c %d %u %s\n", sbox.tag, sum(sbox.v), sbox.name.len, sbox.name.ptr));
  []const int x = nums[0:1], y = l;
  swap(&x, &y);
  @discard(printf("%u %u %d %d\n", x.len, y.len, x[3], y[0]));
  @discard(printf("%d %u\n", rows[1][5], (unsigned)(sizeof rows / sizeof rows[0])));
  return 0;
}
