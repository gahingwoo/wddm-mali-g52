// SPDX-License-Identifier: GPL-2.0
/*
 * malicsf uAPI: the Panthor ioctls as IOCTL_MALIKM_DRM carries them
 * (include/malikm_ioctl.h), user mappings, and the life of an open file.
 * Every array offset in a message is checked against its length before it
 * is used: the buffer is METHOD_BUFFERED system memory, and nothing in it
 * is a pointer.
 */
#include "csf.h"

#define CTX(d)          ((d)->os->p.ctx)

void csf_file_open(struct csf_dev *d, struct csf_file *f)
{
    memset(f, 0, sizeof(*f));
    f->dev = d;
    f->next = d->files;
    d->files = f;
}

static void umap_free(struct csf_dev *d, struct csf_umap *u)
{
    if (u->bo) {
        d->os->mem_unmap_user(CTX(d), &u->bo->mem, u->cookie);
        csf_bo_put(d, u->bo);
    } else {
        d->os->mmio_unmap_user(CTX(d), u->cookie);
    }
    csf_free(d, u);
}

/* The last handle is gone; this runs in the closing process, so its
 * mappings can still be undone. */
void csf_file_close(struct csf_dev *d, struct csf_file *f)
{
    struct csf_file **pp;
    u32 i;

    while (f->umaps) {
        struct csf_umap *u = f->umaps;

        f->umaps = u->next;
        umap_free(d, u);
    }
    for (i = 0; i < CSF_FILE_GROUPS; i++)
        if (f->groups[i])
            (void)csf_group_destroy(d, f, i + 1);
    for (i = 0; i < CSF_FILE_VMS; i++)
        if (f->vms[i])
            (void)csf_vm_destroy(d, f, i + 1);
    for (i = 0; i < f->nbos; i++)
        if (f->bos[i]) {
            csf_bo_put(d, f->bos[i]);
            f->bos[i] = NULL;
        }
    for (i = 0; i < f->nsos; i++)
        if (f->sos[i]) {
            struct csf_syncobj_destroy a;

            a.handle = i + 1;
            a.pad = 0;
            (void)csf_syncobj_ioctl(d, f, MALIKM_NR_SYNCOBJ_DESTROY, (u8 *)&a, sizeof(a));
        }
    csf_free(d, f->bos);
    csf_free(d, f->sos);
    f->bos = NULL;
    f->sos = NULL;
    f->nbos = f->nsos = 0;
    for (pp = &d->files; *pp; pp = &(*pp)->next)
        if (*pp == f) {
            *pp = f->next;
            break;
        }
    /* The last file of a device csf_fini() already stopped. */
    if (d->gone && !d->files) {
        csf_free(d, d->mcu_maps);
        d->mcu_maps = NULL;
        d->nmcu = d->mcu_cap = 0;
    }
}

s32 csf_ioctl(struct csf_dev *d, struct csf_file *f, u32 nr, u8 *b, usize len)
{
    if (!d->up)
        return -MK_ENODEV;
    switch (nr) {
    case MALIKM_NR_GET_CAP: {
        struct csf_get_cap_args *a = (struct csf_get_cap_args *)b;

        if (len < sizeof(*a))
            return -MK_EINVAL;
        switch (a->capability) {
        case CSF_CAP_SYNCOBJ:
        case CSF_CAP_SYNCOBJ_TIMELINE:
        case MALIKM_CAP_PANTHOR_KMD_VA:
            a->value = 1;
            return 0;
        default:
            return -MK_EINVAL;
        }
    }
    case MALIKM_NR_PANTHOR_DEV_QUERY:
        return csf_dev_query(d, b, len);
    case MALIKM_NR_PANTHOR_VM_CREATE:
        return csf_vm_create(d, f, b, len);
    case MALIKM_NR_PANTHOR_VM_DESTROY:
        if (len < sizeof(struct csf_vm_destroy_args))
            return -MK_EINVAL;
        return csf_vm_destroy(d, f, ((struct csf_vm_destroy_args *)b)->id);
    case MALIKM_NR_PANTHOR_VM_BIND:
        return csf_vm_bind(d, f, b, len);
    case MALIKM_NR_PANTHOR_VM_GET_STATE: {
        struct csf_vm_get_state_args *a = (struct csf_vm_get_state_args *)b;
        struct csf_vm *vm;

        if (len < sizeof(*a))
            return -MK_EINVAL;
        vm = csf_vm_get(f, a->vm_id);
        if (!vm)
            return -MK_EINVAL;
        csf_service(d);
        a->state = vm->unusable ? 1 : 0;    /* DRM_PANTHOR_VM_STATE_UNUSABLE : USABLE */
        return 0;
    }
    case MALIKM_NR_PANTHOR_BO_CREATE:
    case MALIKM_NR_PANTHOR_BO_MMAP_OFFSET:
    case MALIKM_NR_GEM_CLOSE:
    case MALIKM_NR_PANTHOR_BO_SET_LABEL:
    case MALIKM_NR_PANTHOR_BO_SYNC:
    case MALIKM_NR_PANTHOR_BO_QUERY_INFO:
        return csf_bo_ioctl(d, f, nr, b, len);
    case MALIKM_NR_PANTHOR_GROUP_CREATE:
        return csf_group_create(d, f, b, len);
    case MALIKM_NR_PANTHOR_GROUP_DESTROY:
        if (len < sizeof(struct csf_group_destroy_args))
            return -MK_EINVAL;
        return csf_group_destroy(d, f, ((struct csf_group_destroy_args *)b)->group_handle);
    case MALIKM_NR_PANTHOR_GROUP_SUBMIT:
        return csf_group_submit(d, f, b, len);
    case MALIKM_NR_PANTHOR_GROUP_GET_STATE:
        if (len < sizeof(struct csf_group_get_state_args))
            return -MK_EINVAL;
        return csf_group_get_state(d, f, b);
    case MALIKM_NR_PANTHOR_TILER_HEAP_CREATE:
        if (len < sizeof(struct csf_heap_create_args))
            return -MK_EINVAL;
        return csf_heap_create(d, f, b);
    case MALIKM_NR_PANTHOR_TILER_HEAP_DESTROY:
        if (len < sizeof(struct csf_heap_destroy_args))
            return -MK_EINVAL;
        return csf_heap_destroy(d, f, ((struct csf_heap_destroy_args *)b)->handle);
    case MALIKM_NR_PANTHOR_SET_USER_MMIO_OFFSET: {
        u64 off;

        if (len < sizeof(struct csf_set_user_mmio_offset_args))
            return -MK_EINVAL;
        off = ((struct csf_set_user_mmio_offset_args *)b)->offset;
        if (off != CSF_USER_MMIO_OFFSET_32BIT && off != CSF_USER_MMIO_OFFSET_64BIT)
            return -MK_EINVAL;
        f->user_mmio_offset = off;
        return 0;
    }
    case MALIKM_NR_SYNCOBJ_CREATE:
    case MALIKM_NR_SYNCOBJ_DESTROY:
    case MALIKM_NR_SYNCOBJ_WAIT:
    case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT:
    case MALIKM_NR_SYNCOBJ_RESET:
    case MALIKM_NR_SYNCOBJ_SIGNAL:
    case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL:
    case MALIKM_NR_SYNCOBJ_QUERY:
    case MALIKM_NR_SYNCOBJ_TRANSFER:
    case MALIKM_NR_SYNCOBJ_EXPORT_SEQ:
    case MALIKM_NR_SYNCOBJ_IMPORT_SEQ:
        return csf_syncobj_ioctl(d, f, nr, b, len);
    default:
        return -MK_ENOSYS;
    }
}

/* IOCTL_MALIKM_MAP: a BO by its fake offset, or offset 0, the
 * LATEST_FLUSH_ID page (MALIKM_MMAP_USER_MMIO). */
s32 csf_map(struct csf_dev *d, struct csf_file *f, MALIKM_MAP *m)
{
    struct csf_umap *u;
    struct csf_bo *bo = NULL;
    int r;

    if (!d->up)
        return -MK_ENODEV;
    if (m->Offset & 4095)
        return -MK_EINVAL;
    if (MALIKM_MMAP_HANDLE(m->Offset) == 0) {
        if (m->Offset != MALIKM_MMAP_USER_MMIO || !m->Size || m->Size > 4096)
            return -MK_EINVAL;
    } else {
        bo = csf_bo_get(f, MALIKM_MMAP_HANDLE(m->Offset));
        if (!bo || (bo->flags & CSF_BO_NO_MMAP) || !m->Size || m->Size > bo->mem.size)
            return -MK_EINVAL;
    }
    u = csf_zalloc(d, sizeof(*u));
    if (!u)
        return -MK_ENOMEM;
    if (bo)
        r = d->os->mem_map_user(CTX(d), &bo->mem, (m->Size + 4095) & ~4095ull, &u->uva, &u->cookie);
    else
        r = d->os->mmio_map_user(CTX(d), &u->uva, &u->cookie);
    if (r) {
        csf_free(d, u);
        return r;
    }
    if (bo) {
        bo->refs++;
        u->bo = bo;
    }
    u->next = f->umaps;
    f->umaps = u;
    m->Address = u->uva;
    return 0;
}

s32 csf_unmap(struct csf_dev *d, struct csf_file *f, u64 uva)
{
    struct csf_umap **pp;

    for (pp = &f->umaps; *pp; pp = &(*pp)->next)
        if ((*pp)->uva == uva) {
            struct csf_umap *u = *pp;

            *pp = u->next;
            umap_free(d, u);
            return 0;
        }
    return -MK_EINVAL;
}

/*
 * One request as the device receives it (METHOD_BUFFERED: in and out share
 * the buffer). Returns 0 with *info, the bytes to hand back, or -1 for a
 * malformed request (STATUS_INVALID_PARAMETER). The DRM result is in the
 * header. Takes the device lock; a wait inside drops it.
 */
int csf_transport(struct csf_dev *d, struct csf_file *f, u32 code, void *buf, usize in_len, usize out_len,
                  usize *info)
{
    MALIKM_DRM_HEADER *h = (MALIKM_DRM_HEADER *)buf;

    *info = 0;
    switch (code) {
    case IOCTL_MALIKM_DRM:
        /* The whole message goes back: Panthor answers in appended arrays
         * (DEV_QUERY, KMD_VA maps, SYNCOBJ_QUERY). */
        if (in_len < sizeof(*h) || h->Size > in_len - sizeof(*h) || out_len < in_len)
            return -1;
        d->os->lock(CTX(d));
        h->Result = csf_ioctl(d, f, h->Nr, (u8 *)(h + 1), in_len - sizeof(*h));
        d->os->unlock(CTX(d));
        *info = in_len;
        return 0;
    case IOCTL_MALIKM_MAP:
        if (in_len < sizeof(*h) + sizeof(MALIKM_MAP) || out_len < sizeof(*h) + sizeof(MALIKM_MAP))
            return -1;
        d->os->lock(CTX(d));
        h->Result = csf_map(d, f, (MALIKM_MAP *)(h + 1));
        d->os->unlock(CTX(d));
        *info = sizeof(*h) + sizeof(MALIKM_MAP);
        return 0;
    case IOCTL_MALIKM_UNMAP:
        if (in_len < sizeof(*h) + sizeof(MALIKM_UNMAP) || out_len < sizeof(*h))
            return -1;
        d->os->lock(CTX(d));
        h->Result = csf_unmap(d, f, ((MALIKM_UNMAP *)(h + 1))->Address);
        d->os->unlock(CTX(d));
        *info = sizeof(*h);
        return 0;
    case IOCTL_MALIKM_VERSION: {
        MALIKM_VERSION *v = (MALIKM_VERSION *)buf;

        if (in_len < sizeof(*v) || out_len < sizeof(*v))
            return -1;
        memset(v, 0, sizeof(*v));
        v->Major = CSF_VERSION_MAJOR;
        v->Minor = CSF_VERSION_MINOR;
        memcpy(v->Name, "panthor", 8);
        *info = sizeof(*v);
        return 0;
    }
    default:
        return -1;
    }
}
