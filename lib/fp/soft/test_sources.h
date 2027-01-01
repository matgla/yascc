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

/* test_sources.h -- the soft-float library itself, for the host tests here:
 * they carried copies of it, which missed every fix made since.  Include this
 * first; build with -I include (tcc_stdint.h). */

#ifndef SOFT_TEST_SOURCES_H
#define SOFT_TEST_SOURCES_H

/* armeabi.c's, which the conversions call */
long long __aeabi_llsl(long long a, int b)
{
  return b >= 64 ? 0 : (long long)((unsigned long long)a << b);
}
unsigned long long __aeabi_llsr(unsigned long long a, int b)
{
  return b >= 64 ? 0 : a >> b;
}

#include "fadd.c"
#include "fmul.c"
#include "fdiv.c"
#include "fcmp.c"
#include "dadd.c"
#include "dmul.c"
#include "ddiv.c"
#include "dcmp.c"
#include "conv.c"
#include "dconv.c"
#include "conv64.c"

#endif
