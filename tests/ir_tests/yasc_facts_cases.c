/* -fyasc-facts (S4): yasc code whose frame objects are handed to `view`
 * parameters.  Compiled in the safe default by test_yasc_facts.py, with and
 * without the facts, and linked with yasc_facts_main.c (regular C), which
 * defines the callees and prints the results: both builds must print the
 * same. */
struct P
{
  int a, b, c, d;
};

int use(struct P *p);   /* reads */
void fill(inout struct P *p, int v); /* writes every member */
void bump(inout struct P *p);       /* writes one member */
int say(int x);                     /* touches no P */

/* read-only parameter, then another call: t's stores survive */
int case_read_then_call(int x)
{
  struct P t = {x, x + 1, x + 2, x + 3};
  int r = use(&t);
  r += say(r);
  return r + t.a + t.d;
}

/* a parameter that writes: the stores before it are gone after it */
int case_written(int x)
{
  struct P t = {x, x + 1, x + 2, x + 3};
  fill(&t, 7);
  int r = say(1);
  return r + t.a + t.d;
}

/* one member written, the others kept */
int case_partly_written(int x)
{
  struct P t = {x, x + 1, x + 2, x + 3};
  bump(&t);
  int r = say(2);
  return r + t.a + t.b + t.c + t.d;
}

/* written in a loop, read between calls */
int case_loop(int n)
{
  struct P t = {0, 0, 0, 0};
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    t.a = i;
    s += say(t.a);
    bump(&t);
    s += t.b + t.a;
  }
  return s;
}

/* two objects, one handed on, the other not */
int case_two(int x)
{
  struct P t = {x, x, x, x};
  struct P u = {1, 2, 3, 4};
  fill(&t, x + 5);
  int r = use(&u) + say(3);
  return r + t.c + u.c;
}

/* the address kept in a temp and offset before it is handed on */
int case_offset(int x)
{
  int arr[8] = {0};
  arr[2] = x;
  int r = use(cast<ptr(const struct P *view)>(arr + 1)) + say(4);
  return r + arr[2] + arr[1];
}

/* ---- O4: an exclusive parameter (restrict view, owned) ---- */
struct B
{
  int len, cap, data[8];
};

/* a field reloaded after a store through another pointer */
int case_restrict_reload(struct B *restrict b, inout int *other, int n)
{
  int x = b->cap;
  other[2] = n;
  int y = b->cap;
  return x * 3 + y * 5;
}

/* an element reloaded after a store through another pointer */
int case_restrict_array(int *restrict d, inout int *s, int n)
{
  int x = d[3];
  s[1] = n;
  return x * 7 + d[3] * 11;
}

/* a store through the restrict pointer itself is seen */
int case_restrict_self(inout int *restrict d, int n)
{
  int x = d[3];
  d[3] = n;
  return x + d[3];
}

/* through a pointer derived from it */
int case_restrict_derived(inout int *restrict d, inout int *s, int n)
{
  int x = d[3];
  int *view e = d + 2;
  e[1] = n + 1;
  s[0] = n;
  return x + d[3];
}

/* through a pointer derived at a run-time offset: no common base, the
   derivation alone says it may be the same memory */
int case_restrict_runtime_offset(inout int *restrict d, int k, int n)
{
  int x = d[3];
  int *view e = d + k;
  e[0] = n;
  return x * 100 + d[3];
}

/* ---- O2: a fresh owned result is new memory ---- */
void *?owned malloc(unsigned n);
void free(drop void *?owned p);
int peek(int *p);

/* reloaded after a store through another pointer, then freed */
int case_fresh(inout int *other, int n)
{
  int *?owned p = malloc(32);
  if (!p)
    return -1;
  p[3] = n;
  int x = p[3];
  other[1] = n + 1;
  int y = p[3];
  free(p);
  return x * 3 + y;
}

/* an exclusive parameter handed to a parameter that does not escape it */
int case_restrict_peeked(int *restrict d, inout int *s, int n)
{
  int x = d[4];
  int z = peek(d);
  s[2] = n;
  return x * 1000 + z * 10 + d[4];
}

/* ---- O1 for scalars: `int x; f(&x);` with a no-escape parameter ---- */
int peeki(int *p);  /* reads */
void puti(out int *p, int v); /* writes */
void bumpi(inout int *p);       /* reads and writes */
long long peekll(long long *p);

/* read by the call, kept across another one */
int case_scalar_read(int n)
{
  int x = n + 1;
  int r = peeki(&x);
  r += say(r);
  return r + x;
}

/* an out parameter: nothing to store before, reloaded after */
int case_scalar_out(int n)
{
  int x = undefined;
  puti(&x, n * 2);
  int r = say(5);
  return r + x;
}

/* changed directly and by the call, in a loop */
int case_scalar_loop(int n)
{
  int x = 1, s = 0;
  for (int i = 0; i < n; i++)
  {
    x += i;
    bumpi(&x);
    s += say(x) + x;
  }
  return s + x;
}

/* set on one path only before the call */
int case_scalar_path(int n)
{
  int x = 0;
  if (n > 3)
    x = n;
  bumpi(&x);
  return x * 10 + say(6);
}

/* written directly between two read-only calls */
int case_scalar_twice(int n)
{
  int x = n;
  int a = peeki(&x);
  x = x * 3;
  int b = peeki(&x);
  return a * 100 + b + x;
}

/* a 64-bit scalar */
int case_scalar_ll(int n)
{
  long long v = cast<as(long long)>(n) << 33;
  long long r = peekll(&v);
  r += say(7);
  return cast<trunc(int)>(r >> 20) + cast<trunc(int)>(v >> 32);
}

/* ---- O1 in dead_local_slot: stores no later call can read ---- */

/* after the last call that reads t: dead */
int case_dead_after(int x)
{
  struct P t = {x, x + 1, x + 2, x + 3};
  int r = use(&t);
  t.a = 99;
  return r + say(8) + x;
}

/* between two calls that read t: kept */
int case_store_between(int x)
{
  struct P t = {x, x + 1, x + 2, x + 3};
  int r = use(&t);
  t.b = x * 5;
  t.c = r & 7;
  return r * 3 + use(&t);
}

/* in a loop: the next trip's call reads it */
int case_store_loop(int n)
{
  struct P t = {1, 2, 3, 4};
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    s += use(&t);
    t.c = i * 2;
  }
  return s;
}

/* ---- O1: read-only calls do not change an object ---- */

/* handed only to a read-only parameter: its fields stay the constants */
int case_const_in_loop(int n)
{
  struct P t = {1, 2, 3, 4};
  int s = 0;
  for (int i = 0; i < n; i++)
    s += use(&t) + t.a + t.d;
  return s;
}

/* handed to a parameter that writes: reloaded every trip */
int case_written_in_loop(int n)
{
  struct P t = {1, 2, 3, 4};
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    bump(&t);
    s += t.b + t.a;
  }
  return s;
}

/* read-only call, but written by name in the loop */
int case_named_write_in_loop(int n)
{
  struct P t = {1, 2, 3, 4};
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    s += use(&t) + t.a;
    t.a = s & 15;
  }
  return s;
}

/* ---- O4 in LICM: an exclusive parameter's field read in a loop ---- */
void bumpi(inout int *p);

/* hoisted: the loop stores through another pointer and calls say() */
int case_licm_field(struct B *restrict b, inout int *dst, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    dst[i & 3] = b->cap * i;
    s += say(i) + b->cap;
  }
  return s;
}

/* kept: the loop writes the field through the parameter */
int case_licm_self(inout struct B *restrict b, inout int *dst, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    dst[i & 3] = b->cap;
    s += b->cap;
    b->cap += 2;
  }
  return s;
}

/* kept: through a pointer derived from it */
int case_licm_derived(inout int *restrict d, inout int *dst, int k, int n)
{
  int s = 0;
  int *view e = d + k;
  for (int i = 0; i < n; i++)
  {
    dst[i & 3] = d[1];
    s += d[1];
    e[0] += 3;
  }
  return s;
}

/* kept: handed to a call that writes */
int case_licm_handed(inout int *restrict d, inout int *dst, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    dst[i & 3] = d[0];
    s += d[0];
    bumpi(d);
  }
  return s;
}

/* ---- O2 in LICM: a fresh owned result's memory read in a loop ---- */
/* hoisted: the loop stores through another pointer and calls say() */
int case_licm_fresh(inout int *dst, int n)
{
  int *?owned p = malloc(32);
  if (!p)
    return -1;
  p[1] = n;
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    dst[i & 3] = p[1] * i;
    s += say(i) + p[1];
  }
  free(p);
  return s;
}

/* kept: handed to a call that writes it */
int case_licm_fresh_handed(inout int *dst, int n)
{
  int *?owned p = malloc(32);
  if (!p)
    return -1;
  p[0] = n;
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    dst[i & 3] = p[0];
    s += p[0];
    bumpi(p);
  }
  free(p);
  return s;
}

/* kept: the loop writes it through the pointer */
int case_licm_fresh_self(inout int *dst, int n)
{
  int *?owned p = malloc(32);
  if (!p)
    return -1;
  p[2] = n;
  int s = 0;
  for (int i = 0; i < n; i++)
  {
    dst[i & 3] = p[2];
    s += p[2];
    p[2] += 3;
  }
  free(p);
  return s;
}

/* kept: on one path the other pointer is derived from it (a phi) */
int case_licm_phi(inout int *restrict d, inout int *o, int c, int n)
{
  int *q = o;
  int s = 0;
  if (c)
    q = d + 1;
  for (int i = 0; i < n; i++)
  {
    s += d[1];
    q[0] += 3;
  }
  return s;
}

/* ---- O4: a stored value read back over a store through another pointer ---- */
int case_fwd_field(inout struct B *restrict b, inout int *o, int n)
{
  b->cap = n * 3;
  o[2] = n;
  return b->cap;
}

/* the object's first bytes: the pointer is the parameter itself */
int case_fwd_first(inout struct B *restrict b, inout int *o, int n)
{
  b->len = n * 5;
  o[0] = n;
  return b->len;
}

int case_fwd_index(inout int *restrict d, inout int *o, int i, int n)
{
  d[i] = n * 3;
  o[1] = n;
  return d[i];
}

/* not forwarded: the other pointer is derived from it, or nothing is exclusive */
int case_fwd_derived(inout int *restrict d, int k, int n)
{
  int *e = d + k;
  d[3] = n * 3;
  e[1] = n;
  return d[3];
}

int case_fwd_plain(inout int *d, inout int *o, int n)
{
  d[3] = n * 3;
  o[1] = n;
  return d[3];
}

/* ---- O4: memmove between objects that are apart is memcpy ---- */
void *view memmove(inout void *d, void *s, unsigned n);

void case_move_to(inout char *restrict d, char *s, unsigned n) { (void)memmove(d, s, n); }
void case_move_from(inout char *d, char *restrict s, unsigned n) { (void)memmove(d, s, n); }

/* stays memmove: both in one object, or nothing exclusive */
void case_move_derived(inout char *restrict d, unsigned n) { (void)memmove(d + 1, d, n); }
void case_move_plain(inout char *d, char *s, unsigned n) { (void)memmove(d, s, n); }

/* ---- O6: stores to an object that free() takes ---- */
struct N
{
  int a, b;
};
void destroy(drop struct N *owned p); /* reads it */
void pool_free(int pool, drop void *owned p) __attribute__((access(none, 2)));
void *view memset_explicit(inout void *d, int c, unsigned n);

/* gone */
void case_drop_free(drop struct N *owned p)
{
  p->a = 0;
  p->b = 3;
  free(p);
}

void case_drop_access_none(drop struct N *owned p)
{
  p->a = 0;
  pool_free(1, p);
}

/* kept: the callee reads, the store is volatile or explicit, a read follows, it is another object */
void case_drop_destroy(drop struct N *owned p)
{
  p->a = 4;
  destroy(p);
}

void case_drop_explicit(drop struct N *owned p)
{
  (void)memset_explicit(p, 0, sizeof *p);
  free(p);
}

void case_drop_volatile(drop struct N *owned p)
{
  *cast<ptr(volatile int *)>(&p->a) = 0;
  free(p);
}

int case_drop_read(drop struct N *owned p, int k)
{
  p->a = 7;
  int x = cast<ptr(const int *)>(p)[k];
  free(p);
  return x;
}

void case_drop_other(drop struct N *owned p, out struct N *q)
{
  q->a = 9;
  free(p);
}

/* ---- O3: a parameter without `?` can be read before it is known that the code reads it ---- */

/* hoisted from a conditional part of the loop */
int case_early_loop(struct B *b, int *a, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++)
    if (a[i])
      s += b->cap;
  return s;
}

int case_early_first(int *p, int *a, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++)
    if (a[i])
      s += *p;
  return s;
}

/* an owned parameter: until free() takes it */
int case_early_owned(drop struct N *owned p, int *a, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++)
    if (a[i])
      s += p->b;
  free(p);
  return s;
}

/* a select */
int case_early_then(struct B *b, int c, int y) { return 3 * (c > 3 ? b->cap : y); }
int case_early_else(struct B *b, int c) { return 3 * (c > 3 ? 7 : b->len); }

int case_early_if_owned(drop struct N *owned p, int c, int y)
{
  int x = y;
  if (c > 3)
    x = p->b;
  free(p);
  return x * 3;
}

/* not read early: these get an unmapped address and do not read it */
int case_late_maybe(struct B *?b, int *a, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++)
    if (a[i] && b)
      s += b->cap;
  return s;
}

int case_late_maybe_if(struct B *?b, int y) { return 3 * (b ? b->cap : y); }

int case_late_second(int *p, int *a, int n)
{
  int s = 0;
  for (int i = 0; i < n; i++)
    if (a[i])
      s += p[1];
  return s;
}

int case_late_second_if(int *p, int c, int y) { return 3 * (c > 3 ? p[1] : y); }

int case_late_moved_on(int *p, int c, int y)
{
  p += 4;
  return 3 * (c > 3 ? *p : y);
}

int case_late_volatile(volatile int *p, int c, int y) { return 3 * (c > 3 ? *p : y); }

/* freed on one way to the loop: nothing is read before it */
int case_late_dropped(drop struct N *owned p, int *a, int n, int c)
{
  int s = 0, gone = c > 5;
  if (gone)
    free(p);
  unsafe
  {
    for (int i = 0; i < n; i++)
      if (a[i] && !gone)
        s += p->b;
    if (!gone)
      free(p);
  }
  return s;
}

/* ---- O5: an object does not own the memory it lies in ---- */
struct V
{
  int len;
  int *owned data;
  int *seen;
  struct
  {
    int n;
    int *?owned more;
  } in;
};

/* the length and the pointer are loaded once */
void case_member_clear(struct V *b)
{
  for (int i = 0; i < b->len; i++)
    b->data[i] = 0;
}

int case_member_reload(struct V *b, int i, int x)
{
  int n = b->len;
  b->data[i] = x;
  return n * 10 + b->len;
}

int case_member_nested(struct V *b, int x)
{
  int n = b->len;
  if (!b->in.more)
    return 0;
  b->in.more[2] = x;
  return n * 10 + b->len;
}

/* loaded again: a view may point into *b, and so may a parameter */
int case_member_view(struct V *b, int x)
{
  int n = b->len;
  b->data[0] = n;
  *b->seen = x;
  return n * 10 + b->len;
}

int case_member_other(struct V *b, inout int *o, int x)
{
  int n = b->len;
  b->data[0] = n;
  *o = x;
  return n * 10 + b->len;
}
