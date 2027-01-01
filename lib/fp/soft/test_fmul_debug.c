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

#include "test_sources.h"

#include <stdio.h>

typedef union { float f; uint32_t u; } float_union;

int main() {
    float a = 1.5f;
    float b = 1.0f;
    float r = __aeabi_fmul(a, b);
    
    printf("\n%f * %f = %f (expected 1.5)\n", a, b, r);
    
    // Also check bit patterns
    float_union u;
    u.f = r;
    printf("Result bits: 0x%08X\n", u.u);
    u.f = 1.5f;
    printf("Expected:    0x%08X\n", u.u);
    
    return (r == 1.5f) ? 0 : 1;
}
