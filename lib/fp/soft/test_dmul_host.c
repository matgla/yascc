/*
 *  Copyright (c) 2026 Mateusz Stadnik
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/*
 * Host-side test for soft-float multiplication
 * Compile with: gcc -O2 -DHOST_TEST -I../../../include test_dmul_host.c -o test_dmul_host -lm && ./test_dmul_host
 */

#include "test_sources.h"

#include <stdio.h>
#include <stdint.h>
#include <math.h>

typedef union { double d; uint64_t u; } dbl_u;
static int test_count = 0;
static int fail_count = 0;

#define TEST_MUL(a_val, b_val) do { \
    dbl_u a, b, got, exp; \
    a.d = a_val; b.d = b_val; \
    got.d = __aeabi_dmul(a.d, b.d); \
    exp.d = a.d * b.d; \
    test_count++; \
    if (got.u != exp.u) { \
        printf("FAIL dmul(%g, %g): got=0x%016llX (%g) exp=0x%016llX (%g)\n", \
               a.d, b.d, (unsigned long long)got.u, got.d, \
               (unsigned long long)exp.u, exp.d); \
        fail_count++; \
    } \
} while(0)

int main(void) {
    printf("=== Testing soft-float multiplication on host ===\n\n");
    
    TEST_MUL(1.5, 2.0);
    TEST_MUL(2.0, 3.0);
    TEST_MUL(3.0, 3.0);    /* was failing */
    TEST_MUL(1.5, 1.5);    /* was failing */
    TEST_MUL(2.0, 2.0);
    TEST_MUL(0.5, 2.0);
    TEST_MUL(10.0, 10.0);
    TEST_MUL(1.0, 10.0);
    TEST_MUL(-2.0, 3.0);
    TEST_MUL(-2.0, -3.0);
    TEST_MUL(1.0, 0.0);
    TEST_MUL(1.25, 1.25);
    TEST_MUL(1.125, 1.125);
    
    printf("\n=== Results: %d/%d tests passed ===\n", test_count - fail_count, test_count);
    
    if (fail_count == 0) {
        printf("ALL TESTS PASSED!\n");
        return 0;
    } else {
        printf("FAILURES: %d\n", fail_count);
        return 1;
    }
}
