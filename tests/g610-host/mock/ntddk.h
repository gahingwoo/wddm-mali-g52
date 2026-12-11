/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The few WDK names g610_core.h and include/malikm_ioctl.h use, so the
 * driver's core builds as a Linux program (malicsf-host).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define __int32 int
#define __int64 long long

typedef uint8_t UCHAR;
typedef uint16_t USHORT;
typedef int16_t SHORT;
typedef uint32_t ULONG;
typedef int32_t LONG;
typedef uint64_t ULONGLONG;
typedef int64_t LONGLONG;
typedef size_t SIZE_T;

#define CTL_CODE(t, f, m, a) (((t) << 16) | ((a) << 14) | ((f) << 2) | (m))
#define METHOD_BUFFERED 0
#define FILE_ANY_ACCESS 0
