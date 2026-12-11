/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The interface between the Mali kernel driver (drivers/malikm) and the
 * user-mode libdrm shim (win32-compat/xf86drm.h). Shared by both.
 *
 * The driver implements Linux Panfrost's uAPI, version 1.1, so Mesa's own
 * Linux backend (panfrost_kmod.c) runs unchanged. Every DRM ioctl travels as
 * IOCTL_MALIKM_DRM: a header naming the DRM ioctl number, then the Linux
 * struct as is. Pointer fields that name user arrays (a submit's BO and
 * syncobj lists, a syncobj wait's handles) are rewritten by the shim into
 * byte offsets from the start of the Linux struct, and the arrays are appended
 * to the same buffer, so the driver never dereferences a user pointer.
 *
 * Timeouts: DRM takes absolute CLOCK_MONOTONIC deadlines. The shim converts
 * them to relative nanoseconds against the clock Mesa used, so the driver
 * only ever sees relative ones; MALIKM_TIMEOUT_INFINITE means wait forever.
 *
 * Errors come back in the header as negative Linux errno values.
 *
 * Mapping a buffer into the caller (mmap on Linux) is its own ioctl, because
 * it has to run in the calling process.
 */
#pragma once

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#endif

typedef unsigned __int32 mk_u32;
typedef signed __int32   mk_s32;
typedef unsigned __int64 mk_u64;
typedef signed __int64   mk_s64;

#define MALIKM_DEVICE_NAME      L"\\Device\\MaliG52"
#define MALIKM_DOS_NAME         L"\\DosDevices\\MaliG52"
#define MALIKM_USER_PATH        L"\\\\.\\MaliG52"

#define FILE_DEVICE_MALIKM      0x8A52u   /* unsigned: the codes have bit 31 set */
#define IOCTL_MALIKM_DRM        CTL_CODE(FILE_DEVICE_MALIKM, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_MALIKM_MAP        CTL_CODE(FILE_DEVICE_MALIKM, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_MALIKM_UNMAP      CTL_CODE(FILE_DEVICE_MALIKM, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_MALIKM_VERSION    CTL_CODE(FILE_DEVICE_MALIKM, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* The uAPI version reported to Mesa. 1.1 is the oldest it accepts and keeps
 * it off the later extensions (timestamps, JM contexts, BO sync and labels). */
#define MALIKM_DRM_MAJOR        1
#define MALIKM_DRM_MINOR        1

/* DRM ioctl numbers (the nr byte of the Linux request code). */
#define MALIKM_NR_GEM_CLOSE             0x09
#define MALIKM_NR_SYNCOBJ_CREATE        0xBF
#define MALIKM_NR_SYNCOBJ_DESTROY       0xC0
#define MALIKM_NR_SYNCOBJ_WAIT          0xC3
#define MALIKM_NR_SYNCOBJ_RESET         0xC4
#define MALIKM_NR_SYNCOBJ_SIGNAL        0xC5
#define MALIKM_NR_PANFROST_SUBMIT       0x40
/* A bit of drm_panfrost_submit.requirements that Linux does not define:
 * Panfrost (mesa-patches/0095) sets it on a vertex/tiler chain that may
 * run beside the fragment chain submitted before it; the shim turns it
 * into MW_CMD_FLAG_OVERLAP (maliwddm_abi.h). */
#define MALIKM_JD_REQ_OVERLAP           (1u << 30)
#define MALIKM_NR_PANFROST_WAIT_BO      0x41
#define MALIKM_NR_PANFROST_CREATE_BO    0x42
#define MALIKM_NR_PANFROST_MMAP_BO      0x43
#define MALIKM_NR_PANFROST_GET_PARAM    0x44
#define MALIKM_NR_PANFROST_GET_BO_OFFSET 0x45
#define MALIKM_NR_PANFROST_MADVISE      0x48
/* drmGetCap goes to a Panthor device as DRM_IOCTL_GET_CAP. */
#define MALIKM_NR_GET_CAP               0x0C
#define MALIKM_NR_SYNCOBJ_TIMELINE_WAIT 0xCA
#define MALIKM_NR_SYNCOBJ_QUERY         0xCB
#define MALIKM_NR_SYNCOBJ_TRANSFER      0xCC
#define MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL 0xCD

/* Panthor, Linux's uAPI for Mali CSF GPUs (the RK3588's G610), on the same
 * transport. A device names the uAPI it speaks in MALIKM_VERSION.Name,
 * "panfrost" or "panthor"; the numbers below overlap Panfrost's, so the
 * shim asks before it marshals anything (win32-compat/malikm_panthor.c).
 *
 * Arrays travel as for Panfrost, with more of them: a drm_panthor_obj_array
 * names an array appended to the message, its "array" field rewritten to
 * the byte offset from the start of the Linux struct (0 stays NULL), and
 * the arrays inside those elements (a VM_BIND op's or a queue
 * submission's syncs) are appended in turn and rewritten the same way.
 * BO_SET_LABEL's string is appended with its NUL. DEV_QUERY's pointer names
 * zeroed space of the caller's size for the driver to fill. What the driver
 * writes into appended data that the caller needs back (the DEV_QUERY
 * answer, the VAs of KMD_VA maps, SYNCOBJ_QUERY's points) the shim copies
 * back. Timeouts become relative, as for Panfrost. */
#define MALIKM_NR_PANTHOR_DEV_QUERY         0x40
#define MALIKM_NR_PANTHOR_VM_CREATE         0x41
#define MALIKM_NR_PANTHOR_VM_DESTROY        0x42
#define MALIKM_NR_PANTHOR_VM_BIND           0x43
#define MALIKM_NR_PANTHOR_VM_GET_STATE      0x44
#define MALIKM_NR_PANTHOR_BO_CREATE         0x45
#define MALIKM_NR_PANTHOR_BO_MMAP_OFFSET    0x46
#define MALIKM_NR_PANTHOR_GROUP_CREATE      0x47
#define MALIKM_NR_PANTHOR_GROUP_DESTROY     0x48
#define MALIKM_NR_PANTHOR_GROUP_SUBMIT      0x49
#define MALIKM_NR_PANTHOR_GROUP_GET_STATE   0x4A
#define MALIKM_NR_PANTHOR_TILER_HEAP_CREATE 0x4B
#define MALIKM_NR_PANTHOR_TILER_HEAP_DESTROY 0x4C
#define MALIKM_NR_PANTHOR_BO_SET_LABEL      0x4D
#define MALIKM_NR_PANTHOR_SET_USER_MMIO_OFFSET 0x4E
#define MALIKM_NR_PANTHOR_BO_SYNC           0x4F
#define MALIKM_NR_PANTHOR_BO_QUERY_INFO     0x50

/* GPU VAs chosen by the driver (mesa-patches/0089, panthor_kmod.h): a
 * driver that answers this capability with 1 gets MAP ops flagged
 * MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA with the alignment in va, and
 * writes the VA it chose there. */
#define MALIKM_CAP_PANTHOR_KMD_VA       0x4d4b0001
#define MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA (1u << 27)

/* IOCTL_MALIKM_MAP of Offset 0 on a Panthor device: the user MMIO page,
 * read-only, whose first word is LATEST_FLUSH_ID. Mesa maps
 * DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET (1 << 43 when long is 32 bits),
 * and its off_t is 32 bits on Windows, so what arrives is 0: no BO has
 * handle 0. */
#define MALIKM_MMAP_USER_MMIO           0

/* Not DRM: a sync file has no Windows equivalent, so the shim keeps one as
 * the fence's sequence number and these move it in and out of a syncobj. */
#define MALIKM_NR_SYNCOBJ_EXPORT_SEQ    0xF0
#define MALIKM_NR_SYNCOBJ_IMPORT_SEQ    0xF1

typedef struct _MALIKM_DRM_HEADER {
    mk_u32 Nr;          /* DRM ioctl number, see above */
    mk_u32 Size;        /* size of the Linux struct that follows */
    mk_s32 Result;      /* out: 0 or a negative Linux errno */
    mk_u32 Reserved;
} MALIKM_DRM_HEADER;

typedef struct _MALIKM_MAP {
    mk_u64 Offset;      /* in: the fake offset MMAP_BO returned */
    mk_u64 Size;        /* in */
    mk_u64 Address;     /* out: user address in the calling process */
} MALIKM_MAP;

typedef struct _MALIKM_UNMAP {
    mk_u64 Address;
} MALIKM_UNMAP;

typedef struct _MALIKM_VERSION {
    mk_s32 Major, Minor, Patch;
    char   Name[16];    /* "panfrost", or "panthor" (see above) */
} MALIKM_VERSION;

/* MMAP_BO's fake offset: the BO handle, in pages. Mesa carries it in an
 * off_t, which is 32 bits on Windows. */
#define MALIKM_MMAP_OFFSET(handle)      ((mk_u64)(handle) << 12)
#define MALIKM_MMAP_HANDLE(offset)      ((mk_u32)((offset) >> 12))

#define MALIKM_TIMEOUT_INFINITE         ((mk_s64)0x7FFFFFFFFFFFFFFFLL)

/* EXPORT_SEQ / IMPORT_SEQ. Importing MALIKM_SEQ_LATEST means "everything
 * submitted so far", the safe reading of a sync file the shim cannot name. */
typedef struct _MALIKM_SYNCOBJ_SEQ {
    mk_u32 Handle;
    mk_u32 Pad;
    mk_u64 Seq;
} MALIKM_SYNCOBJ_SEQ;
#define MALIKM_SEQ_LATEST               (~(mk_u64)0)

/* Linux errno values the driver returns. */
#define MK_EPERM        1
#define MK_ENOENT       2
#define MK_EINTR        4
#define MK_EIO          5
#define MK_E2BIG        7
#define MK_ENOMEM       12
#define MK_EFAULT       14
#define MK_EBUSY        16
#define MK_ENODEV       19
#define MK_EINVAL       22
#define MK_ENOSPC       28
#define MK_ETIME        62
#define MK_ENOSYS       38
#define MK_ETIMEDOUT    110
