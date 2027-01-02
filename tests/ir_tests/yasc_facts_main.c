/* The regular-C half of the -fyasc-facts run test (yasc_facts_cases.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct P
{
  int a, b, c, d;
};

static int said;

int use(const struct P *p) { return p->a * 1000 + p->b * 100 + p->c * 10 + p->d; }
void fill(struct P *p, int v) { p->a = v, p->b = v + 1, p->c = v + 2, p->d = v + 3; }
void bump(struct P *p) { p->b += 11; }
int say(int x) { said += x; return said & 7; }

int case_read_then_call(int x);
int case_written(int x);
int case_partly_written(int x);
int case_loop(int n);
int case_two(int x);
int case_offset(int x);

struct B
{
  int len, cap, data[8];
};
int case_restrict_reload(struct B *b, int *other, int n);
int case_restrict_array(int *d, int *s, int n);
int case_restrict_self(int *d, int n);
int case_restrict_derived(int *d, int *s, int n);
int case_restrict_runtime_offset(int *d, int k, int n);
int case_fresh(int *other, int n);
int case_restrict_peeked(int *d, int *s, int n);
int peek(const int *p) { return p[4] + 1; }
int peeki(const int *p) { return *p * 3 + 1; }
void puti(int *p, int v) { *p = v; }
void bumpi(int *p) { *p += 5; }
long long peekll(const long long *p) { return *p + 12345; }
int case_scalar_read(int n);
int case_scalar_out(int n);
int case_scalar_loop(int n);
int case_scalar_path(int n);
int case_scalar_twice(int n);
int case_scalar_ll(int n);
int case_dead_after(int x);
int case_store_between(int x);
int case_store_loop(int n);
int case_const_in_loop(int n);
int case_written_in_loop(int n);
int case_named_write_in_loop(int n);
int case_licm_field(struct B *b, int *dst, int n);
int case_licm_self(struct B *b, int *dst, int n);
int case_licm_derived(int *d, int *dst, int k, int n);
int case_licm_handed(int *d, int *dst, int n);
int case_licm_fresh(int *dst, int n);
int case_licm_fresh_handed(int *dst, int n);
int case_licm_fresh_self(int *dst, int n);

int case_licm_phi(int *d, int *o, int c, int n);
int case_fwd_field(struct B *b, int *o, int n);
int case_fwd_first(struct B *b, int *o, int n);
int case_fwd_index(int *d, int *o, int i, int n);
int case_fwd_derived(int *d, int k, int n);
int case_fwd_plain(int *d, int *o, int n);
void case_move_to(char *d, const char *s, unsigned n);
void case_move_from(char *d, const char *s, unsigned n);
void case_move_derived(char *d, unsigned n);
void case_move_plain(char *d, const char *s, unsigned n);

struct N
{
  int a, b;
};
void case_drop_free(struct N *p);
void case_drop_access_none(struct N *p);
void case_drop_destroy(struct N *p);
void case_drop_explicit(struct N *p);
void case_drop_volatile(struct N *p);
int case_drop_read(struct N *p, int k);
void case_drop_other(struct N *p, struct N *q);
int case_early_loop(struct B *b, int *a, int n);
int case_early_first(int *p, int *a, int n);
int case_early_owned(struct N *p, int *a, int n);
int case_early_then(struct B *b, int c, int y);
int case_early_else(struct B *b, int c);
int case_early_if_owned(struct N *p, int c, int y);
int case_late_maybe(struct B *b, int *a, int n);
int case_late_maybe_if(struct B *b, int y);
int case_late_second(int *p, int *a, int n);
int case_late_second_if(int *p, int c, int y);
int case_late_moved_on(int *p, int c, int y);
int case_late_volatile(volatile int *p, int c, int y);
int case_late_dropped(struct N *p, int *a, int n, int c);
struct V
{
  int len;
  int *data, *seen;
  struct
  {
    int n;
    int *more;
  } in;
};
void case_member_clear(struct V *b);
int case_member_reload(struct V *b, int i, int x);
int case_member_nested(struct V *b, int x);
int case_member_view(struct V *b, int x);
int case_member_other(struct V *b, int *o, int x);
/* no memory there: a read faults */
#define NOWHERE ((void *)0x70000000)
static int destroyed;
void destroy(struct N *p) { destroyed += p->a * 10 + p->b; free(p); }
void pool_free(int pool, void *p) { destroyed += pool * 1000; free(p); }
#ifndef __GLIBC__
void *memset_explicit(void *d, int c, size_t n) { return memset(d, c, n); }
#endif

static struct N *node(int a, int b)
{
  struct N *p = malloc(sizeof *p);
  p->a = a, p->b = b;
  return p;
}

int main(void)
{
  printf("read_then_call %d\n", case_read_then_call(3));
  printf("written %d\n", case_written(3));
  printf("partly_written %d\n", case_partly_written(3));
  printf("loop %d\n", case_loop(5));
  printf("two %d\n", case_two(4));
  printf("offset %d\n", case_offset(9));
  struct B b = {1, 2, {0}};
  int other[4] = {0}, d[8] = {0, 1, 2, 3, 4, 5, 6, 7}, s[4] = {0};
  printf("restrict_reload %d %d\n", case_restrict_reload(&b, other, 9), other[2]);
  printf("restrict_array %d %d\n", case_restrict_array(d, s, 5), s[1]);
  printf("restrict_self %d %d\n", case_restrict_self(d, 40), d[3]);
  printf("restrict_derived %d %d %d\n", case_restrict_derived(d, s, 6), d[3], s[0]);
  printf("restrict_runtime_offset %d %d\n", case_restrict_runtime_offset(d, 3, 77), d[3]);
  printf("fresh %d %d\n", case_fresh(other, 4), other[1]);
  printf("restrict_peeked %d %d\n", case_restrict_peeked(d, s, 8), s[2]);
  printf("scalar_read %d\n", case_scalar_read(4));
  printf("scalar_out %d\n", case_scalar_out(21));
  printf("scalar_loop %d\n", case_scalar_loop(6));
  printf("scalar_path %d %d\n", case_scalar_path(2), case_scalar_path(9));
  printf("scalar_twice %d\n", case_scalar_twice(7));
  printf("scalar_ll %d\n", case_scalar_ll(3));
  printf("dead_after %d\n", case_dead_after(6));
  printf("store_between %d\n", case_store_between(5));
  printf("store_loop %d\n", case_store_loop(4));
  printf("const_in_loop %d\n", case_const_in_loop(5));
  printf("written_in_loop %d\n", case_written_in_loop(5));
  printf("named_write_in_loop %d\n", case_named_write_in_loop(5));
  {
    struct B lb = {3, 7, {0}};
    int dd[8] = {0, 1, 2, 3, 4, 5, 6, 7}, ds[4] = {0};
    printf("licm_field %d %d\n", case_licm_field(&lb, ds, 6), ds[1]);
    printf("licm_self %d %d %d\n", case_licm_self(&lb, ds, 5), ds[2], lb.cap);
    printf("licm_derived %d %d %d\n", case_licm_derived(dd, ds, 1, 4), ds[3], dd[1]);
    printf("licm_handed %d %d %d\n", case_licm_handed(dd, ds, 4), ds[0], dd[0]);
    printf("licm_fresh %d %d\n", case_licm_fresh(ds, 6), ds[2]);
    printf("licm_fresh_handed %d %d\n", case_licm_fresh_handed(ds, 4), ds[3]);
    printf("licm_fresh_self %d %d\n", case_licm_fresh_self(ds, 5), ds[0]);
  }
  {
    struct B fb = {1, 2, {0}};
    int fd[8] = {0, 1, 2, 3, 4, 5, 6, 7}, fo[4] = {0};
    char m[16] = "abcdefgh";
    struct N q = {0, 1};
    printf("licm_phi %d %d\n", case_licm_phi(fd, fo, 1, 4), case_licm_phi(fd, fo, 0, 4));
    printf("fwd_field %d %d\n", case_fwd_field(&fb, fo, 5), fo[2]);
    printf("fwd_first %d %d\n", case_fwd_first(&fb, fo, 6), fo[0]);
    printf("fwd_index %d %d\n", case_fwd_index(fd, fo, 2, 7), fo[1]);
    printf("fwd_derived %d %d\n", case_fwd_derived(fd, 2, 8), case_fwd_derived(fd, 3, 8));
    printf("fwd_plain %d %d\n", case_fwd_plain(fd, fo, 9), case_fwd_plain(fd, fd + 2, 9));
    case_move_derived(m, 6);
    printf("move %s", m);
    case_move_plain(m + 1, m, 5);
    printf(" %s", m);
    case_move_to(m + 8, m, 4);
    case_move_from(m, m + 4, 4);
    printf(" %s\n", m);
    case_drop_free(node(1, 2));
    case_drop_access_none(node(1, 2));
    case_drop_destroy(node(1, 2));
    case_drop_explicit(node(1, 2));
    case_drop_volatile(node(1, 2));
    case_drop_other(node(1, 2), &q);
    printf("drop %d %d %d %d\n", destroyed, q.a, case_drop_read(node(1, 2), 0), case_drop_read(node(1, 2), 1));
  }
  {
    struct B b = {5, 6, {0}};
    int a[4] = {1, 0, 1, 1}, none[4] = {0}, v = 9, *edge = (int *)NOWHERE - 1;
    printf("early_loop %d %d %d\n", case_early_loop(&b, a, 4), case_early_loop(&b, none, 4), case_early_loop(&b, a, 0));
    printf("early_first %d %d\n", case_early_first(&v, a, 4), case_early_first(&v, a, 0));
    printf("early_owned %d %d\n", case_early_owned(node(1, 2), a, 4), case_early_owned(node(1, 2), a, 0));
    printf("early_if %d %d %d %d\n", case_early_then(&b, 4, 1), case_early_then(&b, 3, 1), case_early_else(&b, 4),
           case_early_else(&b, 3));
    printf("early_if_owned %d %d\n", case_early_if_owned(node(1, 2), 4, 1), case_early_if_owned(node(1, 2), 3, 1));
    printf("late_maybe %d %d %d\n", case_late_maybe(NOWHERE, none, 4), case_late_maybe(&b, a, 4),
           case_late_maybe_if(NULL, 3));
    printf("late_second %d %d %d\n", case_late_second(NOWHERE, none, 4), case_late_second_if(NOWHERE, 3, 2),
           case_late_second(a, a, 4));
    printf("late_moved_on %d %d\n", case_late_moved_on(edge, 3, 2), case_late_moved_on(a - 1, 4, 2));
    printf("late_volatile %d %d\n", case_late_volatile(NOWHERE, 3, 2), case_late_volatile(&v, 4, 2));
    printf("late_dropped %d %d\n", case_late_dropped(node(1, 2), a, 4, 6), case_late_dropped(node(1, 2), a, 4, 5));
  }
  {
    int d[4] = {1, 2, 3, 4}, e[3] = {0};
    struct V v = {3, d, &v.len, {1, e}};
    case_member_clear(&v);
    printf("member_clear %d %d %d %d\n", d[0], d[1], d[2], d[3]);
    printf("member_reload %d %d\n", case_member_reload(&v, 1, 7), d[1]);
    printf("member_nested %d %d\n", case_member_nested(&v, 8), e[2]);
    printf("member_view %d\n", case_member_view(&v, 4));
    printf("member_other %d\n", case_member_other(&v, &v.len, 5));
  }
  printf("said %d\n", said);
  return 0;
}
