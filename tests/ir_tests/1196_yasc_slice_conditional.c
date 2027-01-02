/* `c ? a : b` of two yasc slices is a slice of their type */
#pragma yasc
#include <stdio.h>

static const int low[4] = {1, 2, 3, 4};
static const int high[3] = {50, 60, 70};
static int calls;

__attribute__((noinline)) static int sum([]const int s)
{
  int t = 0;
  for (unsigned i = 0; i < s.len; i++)
    t += s[i];
  return t;
}

__attribute__((noinline)) static []const int get_low(void)
{
  calls += 1;
  return low;
}

__attribute__((noinline)) static []const int get_high(void)
{
  calls += 100;
  return high;
}

__attribute__((noinline)) static []const int pick(int c, []const int a, []const int b) { return c ? a : b; }
__attribute__((noinline)) static []const int pick_call(int c) { return c ? get_low() : get_high(); }
__attribute__((noinline)) static []const int pick_tail(int c, []const int a, []const int b) { return c ? a[1:] : b; }
__attribute__((noinline)) static []const int pick_true([]const int a, []const int b) { return 1 ? a : b; }
__attribute__((noinline)) static []const int pick_false([]const int a, []const int b) { return 0 ? a : b; }
__attribute__((noinline)) static []const int first([]const int a, []const int b) { return a ?: b; }
__attribute__((noinline)) static []const int first_of_3([]const int a, []const int b, []const int c) { return a ?: b ?: c; }
__attribute__((noinline)) static []const int first_call([]const int b) { return get_high() ?: b; }
__attribute__((noinline)) static []const int nested(int c, []const int a, []const int b)
{
  return c > 1 ? (c > 2 ? a : b) : c ? b[1:] : a[3:];
}
__attribute__((noinline)) static unsigned length(int c, []const int a, []const int b) { return (c ? a : b).len; }
__attribute__((noinline)) static int element(int c, []const int a, []const int b, int i) { return (c ? a : b)[i]; }
__attribute__((noinline)) static int passed(int c, []const int a, []const int b) { return sum(c ? a : b); }
__attribute__((noinline)) static [:0]const char name(int c, [:0]const char a, [:0]const char b) { return c ? a : b; }

int main(void)
{
  []const int a = low, b = high;
  @discard(printf("pick %d %d\n", sum(pick(1, a, b)), sum(pick(0, a, b))));
  int r = sum(pick_call(1));
  @discard(printf("call %d %d\n", r, calls));
  r = sum(pick_call(0));
  @discard(printf("call %d %d\n", r, calls));
  @discard(printf("tail %d %d\n", sum(pick_tail(1, a, b)), sum(pick_tail(0, a, b))));
  @discard(printf("constant %d %d\n", sum(pick_true(a, b)), sum(pick_false(a, b))));
  @discard(printf("first %d %u\n", sum(first(a, b)), first(a[4:], b).len));
  static const []const int none;
  @discard(printf("none %d %d %d\n", sum(first(none, b)), sum(first_of_3(none, none, a)), sum(first_of_3(none, b, a))));
  r = sum(first_call(a));
  @discard(printf("first call %d %d\n", r, calls));
  for (int c = 0; c < 4; c++)
    @discard(printf("nested %d %d\n", c, sum(nested(c, a, b))));
  @discard(printf("len %u %u\n", length(1, a, b), length(0, a, b)));
  @discard(printf("element %d %d\n", element(1, a, b, 2), element(0, a, b, 2)));
  @discard(printf("passed %d %d\n", passed(1, a, b), passed(0, a, b)));
  @discard(printf("name %s %s\n", name(1, "yes", "no").ptr, name(0, "yes", "no").ptr));
  return 0;
}
