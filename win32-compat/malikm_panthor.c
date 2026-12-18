/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The Panthor uAPI (Mali CSF, the RK3588's Mali-G610) for Panfrost on
 * Windows. Included at the end of malikm_drm.c, whose transport it uses: one
 * IOCTL_MALIKM_DRM per DRM ioctl, a MALIKM_DRM_HEADER and the Linux struct,
 * arrays appended (include/malikm_ioctl.h, "Panthor").
 *
 * A device speaks Panthor when its MALIKM_VERSION names "panthor"; the
 * ioctl numbers of the two uAPIs overlap, so the shim asks once per process
 * and marshals by that answer. The G52 paths (Panfrost uAPI, maliwddm) are
 * untouched by anything here.
 *
 * MALIKM_FAKE=1 with MALIKM_FAKE_GPU=g610 emulates a G610 in this process,
 * as MALIKM_FAKE does a G52: buffers are ordinary memory, the DEV_QUERY
 * answers are an RK3588's, and every group submission "completes" the
 * moment it is made: its signal operations happen at once, nothing runs the
 * command streams. PAN_MESA_DEBUG=trace then has Panfrost's pandecode dump
 * the streams it built (CSF decoder).
 */
#include <stdbool.h>
#include "drm-uapi/panthor_drm.h"
#include "util/macros.h"

#ifndef DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT
#error "drm.h without timeline syncobjs"
#endif

/* The Mesa side of the KMD-assigned VA extension (mesa-patches/0089). */
typedef char pt_kmd_va_cap[(MALIKM_CAP_PANTHOR_KMD_VA == 0x4d4b0001) ? 1 : -1];
typedef char pt_kmd_va_flag[(MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA == (1u << 27)) ? 1 : -1];
typedef char pt_nr_check[(MALIKM_NR_PANTHOR_BO_QUERY_INFO == (DRM_IOCTL_PANTHOR_BO_QUERY_INFO & 0xff)) ? 1 : -1];
typedef char pt_nr_check2[(MALIKM_NR_PANTHOR_DEV_QUERY == (DRM_IOCTL_PANTHOR_DEV_QUERY & 0xff)) ? 1 : -1];

/* ---- which uAPI ---- */

static int pt_kind = -1;

/* MALIKM_FAKE_GPU=g610: the emulated device is a G610 (Panthor). */
static int
pt_fake_g610(void)
{
   static int g = -1;
   if (g < 0) {
      const char *e = getenv("MALIKM_FAKE_GPU");
      g = e && (_stricmp(e, "g610") == 0 || _stricmp(e, "panthor") == 0);
   }
   return g;
}

/* 1 if the device behind Fd speaks Panthor: maliwddm on a CSF Mali (the
 * G610, pt_wddm below), or a malikm-style device whose MALIKM_VERSION
 * names "panthor" (malicsf). */
static int
pt_on(int fd)
{
   if (pt_kind >= 0)
      return pt_kind;
   int k = 0;
   if (fake_on()) {
      k = pt_fake_g610();
   } else if (wddm_on()) {
      k = pt_wddm();
   } else {
      MALIKM_VERSION v = {0};
      DWORD got = 0;
      HANDLE h = fd_handle(fd);
      if (h != INVALID_HANDLE_VALUE &&
          dev_ioctl(h, IOCTL_MALIKM_VERSION, &v, sizeof(v), &got) &&
          got >= sizeof(v))
         k = strncmp(v.Name, "panthor", sizeof(v.Name)) == 0;
      else
         return 0;   /* ask again once there is a device */
   }
   pt_kind = k;
   return k;
}

/* ---- marshalling ----
 * The message is the header, the Linux struct (the "body") and whatever
 * arrays it points to, each 8-byte aligned. A pointer field becomes the
 * array's byte offset from the start of the body; 0 stays NULL (nothing
 * is ever appended at offset 0). Everything is addressed by offset because
 * appending may move the buffer. */

struct pt_msg {
   uint8_t *p;
   size_t len, cap;
   int nomem;
};

#define PT_HDR        sizeof(MALIKM_DRM_HEADER)
#define PT_BODY(m)    ((m)->p + PT_HDR)
#define PT_AT(m, off, type) ((type *)(PT_BODY(m) + (size_t)(off)))
/* No single array of a DRM call comes near this. */
#define PT_ARRAY_MAX  (64u << 20)

static uint64_t
pt_put(struct pt_msg *m, const void *src, size_t n)
{
   size_t at = (m->len + 7) & ~(size_t)7;
   if (n > PT_ARRAY_MAX || m->nomem) {
      m->nomem = 1;
      return 0;
   }
   if (at + n > m->cap) {
      size_t cap = m->cap ? m->cap : 256;
      while (cap < at + n)
         cap *= 2;
      uint8_t *p = realloc(m->p, cap);
      if (!p) {
         m->nomem = 1;
         return 0;
      }
      memset(p + m->cap, 0, cap - m->cap);
      m->p = p;
      m->cap = cap;
   }
   if (src && n)
      memcpy(m->p + at, src, n);
   m->len = at + n;
   return at - PT_HDR;
}

/* Append the array an obj_array names; its offset, 0 if empty. */
static uint64_t
pt_put_array(struct pt_msg *m, const struct drm_panthor_obj_array *a)
{
   if (!a->count || !a->array)
      return 0;
   if (a->stride == 0 || (uint64_t)a->count * a->stride > PT_ARRAY_MAX) {
      m->nomem = 1;
      return 0;
   }
   return pt_put(m, (const void *)(uintptr_t)a->array, (size_t)a->count * a->stride);
}

/* Append every element's own syncs array (a VM_BIND op's or a queue
 * submission's) and point the element at it. */
static void
pt_put_syncs(struct pt_msg *m, const struct drm_panthor_obj_array *user, uint64_t at,
             size_t syncs_off)
{
   for (uint32_t i = 0; i < user->count && !m->nomem; i++) {
      if (user->stride < syncs_off + sizeof(struct drm_panthor_obj_array))
         break;
      const struct drm_panthor_obj_array *us = (const void *)
         ((const uint8_t *)(uintptr_t)user->array + (size_t)i * user->stride + syncs_off);
      uint64_t o = pt_put_array(m, us);
      PT_AT(m, at + (uint64_t)i * user->stride + syncs_off, struct drm_panthor_obj_array)->array = o;
   }
}

static int
pt_ioctl(int fd, unsigned long request, void *arg)
{
   const unsigned nr = request & 0xff;
   const unsigned size = (request >> 16) & 0x1fff;
   struct pt_msg m = {0};
   uint64_t a0 = 0, a1 = 0;

   pt_put(&m, NULL, 0);
   m.len = PT_HDR;
   pt_put(&m, arg, size);
   if (m.nomem) {
      free(m.p);
      errno = ENOMEM;
      return -1;
   }
   MALIKM_DRM_HEADER *hdr = (MALIKM_DRM_HEADER *)m.p;
   hdr->Nr = nr;
   hdr->Size = size;

   switch (nr) {
   case MALIKM_NR_PANTHOR_DEV_QUERY: {
      const struct drm_panthor_dev_query *u = arg;
      if (u->pointer)
         a0 = pt_put(&m, NULL, u->size);
      PT_AT(&m, 0, struct drm_panthor_dev_query)->pointer = a0;
      break;
   }
   case MALIKM_NR_PANTHOR_VM_BIND: {
      const struct drm_panthor_vm_bind *u = arg;
      a0 = pt_put_array(&m, &u->ops);
      PT_AT(&m, 0, struct drm_panthor_vm_bind)->ops.array = a0;
      if (a0)
         pt_put_syncs(&m, &u->ops, a0, offsetof(struct drm_panthor_vm_bind_op, syncs));
      break;
   }
   case MALIKM_NR_PANTHOR_GROUP_CREATE: {
      const struct drm_panthor_group_create *u = arg;
      a0 = pt_put_array(&m, &u->queues);
      PT_AT(&m, 0, struct drm_panthor_group_create)->queues.array = a0;
      break;
   }
   case MALIKM_NR_PANTHOR_GROUP_SUBMIT: {
      const struct drm_panthor_group_submit *u = arg;
      a0 = pt_put_array(&m, &u->queue_submits);
      PT_AT(&m, 0, struct drm_panthor_group_submit)->queue_submits.array = a0;
      if (a0)
         pt_put_syncs(&m, &u->queue_submits, a0, offsetof(struct drm_panthor_queue_submit, syncs));
      break;
   }
   case MALIKM_NR_PANTHOR_BO_SYNC: {
      const struct drm_panthor_bo_sync *u = arg;
      a0 = pt_put_array(&m, &u->ops);
      PT_AT(&m, 0, struct drm_panthor_bo_sync)->ops.array = a0;
      break;
   }
   case MALIKM_NR_PANTHOR_BO_SET_LABEL: {
      const struct drm_panthor_bo_set_label *u = arg;
      if (u->label) {
         const char *s = (const char *)(uintptr_t)u->label;
         a0 = pt_put(&m, s, strnlen(s, 4095) + 1);
         if (!m.nomem)
            PT_BODY(&m)[a0 + strnlen(s, 4095)] = 0;
      }
      PT_AT(&m, 0, struct drm_panthor_bo_set_label)->label = a0;
      break;
   }
   case MALIKM_NR_SYNCOBJ_WAIT: {
      const struct drm_syncobj_wait *u = arg;
      a0 = pt_put(&m, (const void *)(uintptr_t)u->handles, (size_t)u->count_handles * 4);
      PT_AT(&m, 0, struct drm_syncobj_wait)->handles = a0;
      PT_AT(&m, 0, struct drm_syncobj_wait)->timeout_nsec = relative_timeout(u->timeout_nsec);
      break;
   }
   case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT: {
      const struct drm_syncobj_timeline_wait *u = arg;
      a0 = pt_put(&m, (const void *)(uintptr_t)u->handles, (size_t)u->count_handles * 4);
      a1 = pt_put(&m, (const void *)(uintptr_t)u->points, (size_t)u->count_handles * 8);
      PT_AT(&m, 0, struct drm_syncobj_timeline_wait)->handles = a0;
      PT_AT(&m, 0, struct drm_syncobj_timeline_wait)->points = a1;
      PT_AT(&m, 0, struct drm_syncobj_timeline_wait)->timeout_nsec = relative_timeout(u->timeout_nsec);
      break;
   }
   case MALIKM_NR_SYNCOBJ_RESET:
   case MALIKM_NR_SYNCOBJ_SIGNAL: {
      const struct drm_syncobj_array *u = arg;
      a0 = pt_put(&m, (const void *)(uintptr_t)u->handles, (size_t)u->count_handles * 4);
      PT_AT(&m, 0, struct drm_syncobj_array)->handles = a0;
      break;
   }
   case MALIKM_NR_SYNCOBJ_QUERY:
   case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL: {
      const struct drm_syncobj_timeline_array *u = arg;
      a0 = pt_put(&m, (const void *)(uintptr_t)u->handles, (size_t)u->count_handles * 4);
      a1 = pt_put(&m, (const void *)(uintptr_t)u->points, (size_t)u->count_handles * 8);
      PT_AT(&m, 0, struct drm_syncobj_timeline_array)->handles = a0;
      PT_AT(&m, 0, struct drm_syncobj_timeline_array)->points = a1;
      break;
   }
   }
   if (m.nomem) {
      free(m.p);
      errno = ENOMEM;
      return -1;
   }

   int ret = call(fd, IOCTL_MALIKM_DRM, m.p, (DWORD)m.len);
   if (ret == 0) {
      switch (nr) {
      case MALIKM_NR_PANTHOR_DEV_QUERY: {
         struct drm_panthor_dev_query *u = arg;
         const struct drm_panthor_dev_query *b = PT_AT(&m, 0, struct drm_panthor_dev_query);
         if (u->pointer && a0)
            memcpy((void *)(uintptr_t)u->pointer, PT_AT(&m, a0, void), MIN2(u->size, b->size));
         u->size = b->size;
         break;
      }
      case MALIKM_NR_PANTHOR_VM_BIND: {
         /* DRM_PANTHOR_VM_BIND_OP_MAP_KMD_VA: the VAs come back. */
         const struct drm_panthor_vm_bind *u = arg;
         for (uint32_t i = 0; a0 && i < u->ops.count; i++) {
            struct drm_panthor_vm_bind_op *uo = (void *)
               ((uint8_t *)(uintptr_t)u->ops.array + (size_t)i * u->ops.stride);
            const struct drm_panthor_vm_bind_op *bo =
               PT_AT(&m, a0 + (uint64_t)i * u->ops.stride, struct drm_panthor_vm_bind_op);
            if ((uo->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK) == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
                (uo->flags & MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA))
               uo->va = bo->va;
         }
         break;
      }
      case MALIKM_NR_PANTHOR_GROUP_CREATE:
         ((struct drm_panthor_group_create *)arg)->group_handle =
            PT_AT(&m, 0, struct drm_panthor_group_create)->group_handle;
         break;
      case MALIKM_NR_SYNCOBJ_WAIT:
         ((struct drm_syncobj_wait *)arg)->first_signaled =
            PT_AT(&m, 0, struct drm_syncobj_wait)->first_signaled;
         break;
      case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT:
         ((struct drm_syncobj_timeline_wait *)arg)->first_signaled =
            PT_AT(&m, 0, struct drm_syncobj_timeline_wait)->first_signaled;
         break;
      case MALIKM_NR_SYNCOBJ_QUERY: {
         const struct drm_syncobj_timeline_array *u = arg;
         if (a1)
            memcpy((void *)(uintptr_t)u->points, PT_AT(&m, a1, void), (size_t)u->count_handles * 8);
         break;
      }
      case MALIKM_NR_PANTHOR_GROUP_SUBMIT:
      case MALIKM_NR_PANTHOR_BO_SYNC:
      case MALIKM_NR_PANTHOR_BO_SET_LABEL:
      case MALIKM_NR_SYNCOBJ_RESET:
      case MALIKM_NR_SYNCOBJ_SIGNAL:
      case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL:
         break;   /* nothing comes back */
      default:
         if (request & IOC_OUT)
            memcpy(arg, PT_BODY(&m), size);
         break;
      }
   }
   free(m.p);
   return ret;
}

/* drmGetCap on a Panthor device: the driver answers (DRM_IOCTL_GET_CAP). */
static int
pt_get_cap(int fd, uint64_t capability, uint64_t *value)
{
   struct drm_get_cap c = {.capability = capability};
   if (drmIoctl(fd, DRM_IOCTL_GET_CAP, &c))
      return -1;
   *value = c.value;
   return 0;
}

/* ---- the emulated G610 ----
 * Under fake_lock, which fake_ioctl holds. */

struct ptf_bo {
   void *cpu;
   uint64_t size;
   uint32_t flags;
};
struct ptf_map {
   uint64_t va, size, bo_off;
   uint32_t vm, bo, flags;
};
struct ptf_so {
   uint8_t used;
   uint8_t fence;      /* a fence was ever attached: for a binary syncobj, signalled */
   uint64_t value;     /* timeline payload; everything submitted is complete */
};
struct ptf_vm {
   uint8_t used;
   uint64_t user_end, kva;
};
struct ptf_group {
   uint8_t used;
   uint32_t vm, queues;
};
struct ptf_heap {
   uint8_t used;
   uint32_t vm;
   void *cpu;
   uint64_t va, size;
};

#define PTF_VMS    16
#define PTF_GROUPS 64
#define PTF_HEAPS  64
/* The lowest VA this driver hands out, as Linux Panfrost reserves 32 MB. */
#define PTF_VA_LOW 0x2000000ull

static struct ptf_bo *ptf_bos;
static uint32_t ptf_bo_cap;
static struct ptf_map *ptf_maps;
static uint32_t ptf_nmaps, ptf_map_cap;
static struct ptf_so *ptf_sos;
static uint32_t ptf_so_cap;
static struct ptf_vm ptf_vms[PTF_VMS];
static struct ptf_group ptf_groups[PTF_GROUPS];
static struct ptf_heap ptf_heaps[PTF_HEAPS];
static uint64_t ptf_mmio_offset, ptf_submits;
static volatile uint32_t *ptf_flush_page;

/* MALIKM_FAKE_KMD_VA=0: leave VAs to Mesa, as Linux panthor does. */
static int
ptf_kmd_va(void)
{
   const char *e = getenv("MALIKM_FAKE_KMD_VA");
   return !(e && *e == '0');
}

static struct ptf_bo *
ptf_bo(uint32_t h)
{
   return h && h <= ptf_bo_cap && ptf_bos[h - 1].cpu ? &ptf_bos[h - 1] : NULL;
}

static struct ptf_so *
ptf_so(uint32_t h)
{
   return h && h <= ptf_so_cap && ptf_sos[h - 1].used ? &ptf_sos[h - 1] : NULL;
}

static struct ptf_vm *
ptf_vm(uint32_t id)
{
   return id && id <= PTF_VMS && ptf_vms[id - 1].used ? &ptf_vms[id - 1] : NULL;
}

static int
ptf_grow(void **arr, uint32_t *cap, size_t elem)
{
   uint32_t n = *cap ? *cap * 2 : 256;
   void *p = realloc(*arr, (size_t)n * elem);
   if (!p)
      return -MK_ENOMEM;
   memset((uint8_t *)p + (size_t)*cap * elem, 0, (size_t)(n - *cap) * elem);
   *arr = p;
   *cap = n;
   return 0;
}

static const struct ptf_map *
ptf_overlap(uint32_t vm, uint64_t va, uint64_t size)
{
   for (uint32_t i = 0; i < ptf_nmaps; i++)
      if (ptf_maps[i].vm == vm && va < ptf_maps[i].va + ptf_maps[i].size &&
          ptf_maps[i].va < va + size)
         return &ptf_maps[i];
   return NULL;
}

/* First fit, Align a power of two. 0 if the range is full. */
static uint64_t
ptf_alloc_va(uint32_t vm, uint64_t size, uint64_t align, uint64_t end)
{
   uint64_t va = (PTF_VA_LOW + align - 1) & ~(align - 1);
   for (;;) {
      if (va + size > end)
         return 0;
      const struct ptf_map *o = ptf_overlap(vm, va, size);
      if (!o)
         return va;
      va = (o->va + o->size + align - 1) & ~(align - 1);
   }
}

static int
ptf_map_add(uint32_t vm, uint64_t va, uint64_t size, uint32_t bo, uint64_t bo_off, uint32_t flags)
{
   if (ptf_nmaps == ptf_map_cap && ptf_grow((void **)&ptf_maps, &ptf_map_cap, sizeof(*ptf_maps)))
      return -MK_ENOMEM;
   ptf_maps[ptf_nmaps++] = (struct ptf_map){va, size, bo_off, vm, bo, flags};
   return 0;
}

/* Unmap [va, va + size): every mapping inside it goes; one that straddles
 * an end is cut, as drm_gpuvm would. */
static void
ptf_unmap(uint32_t vm, uint64_t va, uint64_t size)
{
   for (uint32_t i = 0; i < ptf_nmaps;) {
      struct ptf_map *p = &ptf_maps[i];
      uint64_t s = p->va, e = p->va + p->size;
      if (p->vm != vm || e <= va || s >= va + size) {
         i++;
         continue;
      }
      if (s < va && e > va + size) {
         /* A hole in the middle: keep both sides. */
         struct ptf_map tail = *p;
         tail.va = va + size;
         tail.size = e - (va + size);
         tail.bo_off += tail.va - s;
         p->size = va - s;
         ptf_map_add(vm, tail.va, tail.size, tail.bo, tail.bo_off, tail.flags);
         return;
      }
      if (s < va) {
         p->size = va - s;
         i++;
      } else if (e > va + size) {
         p->bo_off += va + size - s;
         p->va = va + size;
         p->size = e - (va + size);
         i++;
      } else {
         ptf_maps[i] = ptf_maps[--ptf_nmaps];
      }
   }
}

static int
ptf_so_new(int signalled, uint32_t *handle)
{
   uint32_t i;
   for (i = 0; i < ptf_so_cap && ptf_sos[i].used; i++)
      ;
   if (i == ptf_so_cap && ptf_grow((void **)&ptf_sos, &ptf_so_cap, sizeof(*ptf_sos)))
      return -MK_ENOMEM;
   ptf_sos[i] = (struct ptf_so){1, (uint8_t)(signalled != 0), 0};
   *handle = i + 1;
   return 0;
}

/* Is point Point of the syncobj complete? 0 is the binary payload. As
 * everything submitted is complete, "has a fence" is the whole state. */
static int
ptf_so_ready(const struct ptf_so *o, uint64_t point)
{
   return point ? o->value >= point : o->fence;
}

static void
ptf_so_signal(struct ptf_so *o, uint64_t point)
{
   o->fence = 1;
   if (point > o->value)
      o->value = point;
}

/* The sync operations of a submission or a bind: the waits must already
 * hold (the work they wait for was "done" when it was submitted), the
 * signals happen now. */
static int
ptf_syncs(const uint8_t *b, const struct drm_panthor_obj_array *a, unsigned *waits, unsigned *signals)
{
   if (!a->count)
      return 0;
   if (a->stride < sizeof(struct drm_panthor_sync_op))
      return -MK_EINVAL;
   for (uint32_t i = 0; i < a->count; i++) {
      const struct drm_panthor_sync_op *s = (const void *)(b + a->array + (size_t)i * a->stride);
      struct ptf_so *o = ptf_so(s->handle);
      uint32_t type = s->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
      if (!o || type > DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ)
         return -MK_EINVAL;
      uint64_t point = type == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ ? s->timeline_value : 0;
      if (s->flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
         ptf_so_signal(o, point);
         (*signals)++;
      } else {
         if (!ptf_so_ready(o, point))
            fprintf(stderr, "malikm-fake: g610: waits on syncobj %u point %llu, which nothing signalled\n",
                    s->handle, (unsigned long long)point);
         (*waits)++;
      }
   }
   return 0;
}

/* The G610 of an RK3588, as Linux panthor reports it. Product and revision
 * from the board's boot log ("mali-g610 id 0xa867 major 0x0 minor 0x0
 * status 0x5", shader_present 0x50005); the feature registers as
 * Mesa's drm-shim dumped them from a G610 (src/panfrost/drm-shim). */
static void
ptf_gpu_info(struct drm_panthor_gpu_info *g)
{
   memset(g, 0, sizeof(*g));
   g->gpu_id = 0xa8670005;
   g->gpu_rev = 0;
   g->csf_id = 0x40a0412;
   g->l2_features = 0x7120306;
   g->tiler_features = 0x809;
   g->mem_features = 0x301;
   g->mmu_features = 0x2830;           /* 48-bit VA, 40-bit PA */
   g->thread_features = 0x4010000;
   g->max_threads = 2048;
   g->thread_max_workgroup_size = 1024;
   g->thread_max_barrier_size = 1024;
   g->coherency_features = 0;
   g->texture_features[0] = 0xc1ffff9e;
   g->as_present = 0xff;
   g->selected_coherency = DRM_PANTHOR_GPU_COHERENCY_NONE;
   g->shader_present = 0x50005;
   g->l2_present = 1;
   g->tiler_present = 1;
   g->core_features = 0;               /* variant 0: "G610" in pan_model.c */
}

static uint64_t
ptf_ticks_24mhz(void)
{
   LARGE_INTEGER t, f;
   QueryPerformanceCounter(&t);
   QueryPerformanceFrequency(&f);
   return (uint64_t)((double)t.QuadPart * 24000000.0 / (double)f.QuadPart);
}

static int
ptf_dev_query(uint8_t *b)
{
   struct drm_panthor_dev_query *a = (void *)b;
   union {
      struct drm_panthor_gpu_info gpu;
      struct drm_panthor_csif_info csif;
      struct drm_panthor_timestamp_info ts;
      struct drm_panthor_group_priorities_info prio;
      struct drm_panthor_mmu_info mmu;
   } u;
   uint32_t n;

   memset(&u, 0, sizeof(u));
   switch (a->type) {
   case DRM_PANTHOR_DEV_QUERY_GPU_INFO:
      ptf_gpu_info(&u.gpu);
      n = sizeof(u.gpu);
      break;
   case DRM_PANTHOR_DEV_QUERY_CSIF_INFO:
      u.csif.csg_slot_count = 8;
      u.csif.cs_slot_count = 8;
      u.csif.cs_reg_count = 96;
      u.csif.scoreboard_slot_count = 8;
      u.csif.unpreserved_cs_reg_count = 4;
      n = sizeof(u.csif);
      break;
   case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO:
      /* The RK3588's architected timer, which the GPU's follows. */
      u.ts.timestamp_frequency = 24000000;
      u.ts.current_timestamp = ptf_ticks_24mhz();
      n = sizeof(u.ts);
      break;
   case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO:
      u.prio.allowed_mask = (1 << PANTHOR_GROUP_PRIORITY_LOW) | (1 << PANTHOR_GROUP_PRIORITY_MEDIUM);
      n = sizeof(u.prio);
      break;
   case DRM_PANTHOR_DEV_QUERY_MMU_INFO:
      u.mmu.page_size_bitmap = (1ull << 12) | (1ull << 21);
      n = sizeof(u.mmu);
      break;
   default:
      return -MK_EINVAL;
   }
   if (!a->pointer) {
      a->size = n;
      return 0;
   }
   /* An older caller's struct may be shorter, a newer one's longer. */
   memcpy(b + a->pointer, &u, MIN2(a->size, n));
   if (a->size > n)
      memset(b + a->pointer + n, 0, a->size - n);
   return 0;
}

static int
ptf_vm_bind(uint8_t *b)
{
   struct drm_panthor_vm_bind *a = (void *)b;
   struct ptf_vm *vm = ptf_vm(a->vm_id);
   unsigned waits = 0, signals = 0;

   if (!vm)
      return -MK_EINVAL;
   if (a->ops.count && a->ops.stride < sizeof(struct drm_panthor_vm_bind_op))
      return -MK_EINVAL;
   for (uint32_t i = 0; i < a->ops.count; i++) {
      struct drm_panthor_vm_bind_op *op = (void *)(b + a->ops.array + (size_t)i * a->ops.stride);
      uint32_t type = op->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
      int r;

      if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
         struct ptf_bo *bo = ptf_bo(op->bo_handle);
         if (op->flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE)
            return -MK_EINVAL;   /* uAPI 1.7: no sparse maps */
         if (!bo || !op->size || (op->size & 4095) || (op->bo_offset & 4095) ||
             op->bo_offset + op->size > bo->size)
            return -MK_EINVAL;
         if (op->flags & MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA) {
            /* In: the alignment; out: the address. */
            uint64_t align = op->va < 4096 ? 4096 : op->va;
            /* Chosen now, also for a deferred map. */
            if (!ptf_kmd_va() || (align & (align - 1)))
               return -MK_EINVAL;
            op->va = ptf_alloc_va(a->vm_id, op->size, align, vm->user_end);
            if (!op->va)
               return -MK_ENOMEM;
         } else {
            const struct ptf_map *o;
            if ((op->va & 4095) || op->va + op->size > vm->user_end)
               return -MK_EINVAL;
            if ((o = ptf_overlap(a->vm_id, op->va, op->size)) != NULL) {
               /* Mesa's own heap never reuses a range before unmapping it. */
               fprintf(stderr, "malikm-fake: g610: map 0x%llx+0x%llx over 0x%llx+0x%llx\n",
                       (unsigned long long)op->va, (unsigned long long)op->size,
                       (unsigned long long)o->va, (unsigned long long)o->size);
               return -MK_EINVAL;
            }
         }
         if ((r = ptf_map_add(a->vm_id, op->va, op->size, op->bo_handle, op->bo_offset,
                              op->flags)) != 0)
            return r;
      } else if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
         if ((op->va & 4095) || (op->size & 4095))
            return -MK_EINVAL;
         ptf_unmap(a->vm_id, op->va, op->size);
      } else if (type != DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
         return -MK_EINVAL;
      }
      if ((r = ptf_syncs(b, &op->syncs, &waits, &signals)) != 0)
         return r;
   }
   return 0;
}

static int
ptf_group_submit(uint8_t *b)
{
   struct drm_panthor_group_submit *a = (void *)b;
   uint32_t g = a->group_handle;

   if (!g || g > PTF_GROUPS || !ptf_groups[g - 1].used)
      return -MK_EINVAL;
   if (a->queue_submits.count && a->queue_submits.stride < sizeof(struct drm_panthor_queue_submit))
      return -MK_EINVAL;
   for (uint32_t i = 0; i < a->queue_submits.count; i++) {
      const struct drm_panthor_queue_submit *q =
         (const void *)(b + a->queue_submits.array + (size_t)i * a->queue_submits.stride);
      unsigned waits = 0, signals = 0;
      int r;

      if (q->queue_index >= ptf_groups[g - 1].queues || (q->stream_size & 7) ||
          (q->stream_size && (q->stream_addr & 63)))
         return -MK_EINVAL;
      if (q->stream_size) {
         /* The stream must lie in one mapping of the group's VM. */
         const struct ptf_map *mp = ptf_overlap(ptf_groups[g - 1].vm, q->stream_addr, 8);
         if (!mp || q->stream_addr + q->stream_size > mp->va + mp->size) {
            fprintf(stderr, "malikm-fake: g610: stream 0x%llx+%u is not mapped\n",
                    (unsigned long long)q->stream_addr, q->stream_size);
            return -MK_EINVAL;
         }
      }
      if ((r = ptf_syncs(b, &q->syncs, &waits, &signals)) != 0)
         return r;
      ptf_submits++;
      /* The stream ends in a cache flush, which moves LATEST_FLUSH_ID on. */
      if (ptf_flush_page)
         (*ptf_flush_page)++;
      if (ptf_submits <= 16 || (ptf_submits & 255) == 0)
         fprintf(stderr, "malikm-fake: submit %llu (g610) group %u queue %u stream=0x%llx size=%u "
                         "latest_flush=%u waits=%u signals=%u\n",
                 (unsigned long long)ptf_submits, g, q->queue_index,
                 (unsigned long long)q->stream_addr, q->stream_size, q->latest_flush, waits, signals);
   }
   return 0;
}

static int
ptf_heap_create(uint8_t *b)
{
   struct drm_panthor_tiler_heap_create *a = (void *)b;
   struct ptf_vm *vm = ptf_vm(a->vm_id);
   uint32_t i;

   /* panthor_heap.c's limits. */
   if (!vm || !a->initial_chunk_count || a->max_chunks < a->initial_chunk_count ||
       a->chunk_size < (128u << 10) || a->chunk_size > (8u << 20) ||
       (a->chunk_size & (a->chunk_size - 1)) || !a->target_in_flight)
      return -MK_EINVAL;
   for (i = 0; i < PTF_HEAPS && ptf_heaps[i].used; i++)
      ;
   if (i == PTF_HEAPS)
      return -MK_ENOMEM;
   /* The heap context and the first chunks are the kernel's, above the
    * user range of the VM. */
   uint64_t size = 4096 + (uint64_t)a->initial_chunk_count * a->chunk_size;
   void *cpu = VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
   if (!cpu)
      return -MK_ENOMEM;
   vm->kva = (vm->kva + a->chunk_size - 1) & ~((uint64_t)a->chunk_size - 1);
   ptf_heaps[i] = (struct ptf_heap){1, a->vm_id, cpu, vm->kva, size};
   a->handle = (a->vm_id << 16) | i;
   a->tiler_heap_ctx_gpu_va = vm->kva;
   a->first_heap_chunk_gpu_va = vm->kva + a->chunk_size;
   vm->kva += a->chunk_size + size;
   return 0;
}

static int
ptf_heap_destroy(uint32_t handle)
{
   uint32_t i = handle & 0xffff;
   if (i >= PTF_HEAPS || !ptf_heaps[i].used || ptf_heaps[i].vm != handle >> 16)
      return -MK_EINVAL;
   VirtualFree(ptf_heaps[i].cpu, 0, MEM_RELEASE);
   memset(&ptf_heaps[i], 0, sizeof(ptf_heaps[i]));
   return 0;
}

/* A wait with time left: poll, letting other threads in. */
static int
ptf_wait(uint8_t *b, uint32_t nr)
{
   const uint32_t *hs;
   const uint64_t *pts = NULL;
   uint32_t count, flags, *first;
   int64_t timeout;

   if (nr == MALIKM_NR_SYNCOBJ_WAIT) {
      struct drm_syncobj_wait *a = (void *)b;
      hs = (const uint32_t *)(b + a->handles);
      count = a->count_handles;
      flags = a->flags;
      timeout = a->timeout_nsec;
      first = &a->first_signaled;
   } else {
      struct drm_syncobj_timeline_wait *a = (void *)b;
      hs = (const uint32_t *)(b + a->handles);
      pts = (const uint64_t *)(b + a->points);
      count = a->count_handles;
      flags = a->flags;
      timeout = a->timeout_nsec;
      first = &a->first_signaled;
   }
   if (!count)
      return -MK_EINVAL;
   const ULONGLONG end = GetTickCount64() + (ULONGLONG)(timeout == MALIKM_TIMEOUT_INFINITE ? 0 :
                                                        (timeout + 999999) / 1000000);
   for (;;) {
      uint32_t ready = 0, f = UINT32_MAX;
      for (uint32_t i = 0; i < count; i++) {
         const struct ptf_so *o = ptf_so(hs[i]);
         if (!o)
            return -MK_EINVAL;
         /* WAIT_AVAILABLE: a fence for the point exists, which here is the
          * same as its being signalled. */
         if (ptf_so_ready(o, pts ? pts[i] : 0)) {
            ready++;
            if (f == UINT32_MAX)
               f = i;
         } else if (!(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) && !(pts && pts[i]) && !o->fence) {
            return -MK_EINVAL;   /* a binary syncobj nothing will signal, as on Linux */
         }
      }
      if ((flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) ? ready == count : ready > 0) {
         *first = f;
         return 0;
      }
      if (timeout == 0 || (timeout != MALIKM_TIMEOUT_INFINITE && GetTickCount64() >= end))
         return -MK_ETIME;
      ReleaseSRWLockExclusive(&fake_lock);
      Sleep(1);
      AcquireSRWLockExclusive(&fake_lock);
   }
}

static int
pt_fake_drm(uint32_t nr, uint8_t *b, uint32_t size)
{
   (void)size;
   switch (nr) {
   case MALIKM_NR_GET_CAP: {
      struct drm_get_cap *a = (void *)b;
      switch (a->capability) {
      case DRM_CAP_SYNCOBJ:
      case DRM_CAP_SYNCOBJ_TIMELINE:
         a->value = 1;
         return 0;
      case MALIKM_CAP_PANTHOR_KMD_VA:
         a->value = ptf_kmd_va();
         return 0;
      default:
         return -MK_EINVAL;
      }
   }
   case MALIKM_NR_PANTHOR_DEV_QUERY:
      return ptf_dev_query(b);
   case MALIKM_NR_PANTHOR_VM_CREATE: {
      struct drm_panthor_vm_create *a = (void *)b;
      uint32_t i;
      if (a->flags)
         return -MK_EINVAL;
      for (i = 0; i < PTF_VMS && ptf_vms[i].used; i++)
         ;
      if (i == PTF_VMS)
         return -MK_ENOMEM;
      /* 48-bit VA: user range at most the lower half, kernel objects above. */
      uint64_t end = a->user_va_range ? a->user_va_range : (1ull << 47);
      if (end > (1ull << 47))
         return -MK_EINVAL;
      ptf_vms[i] = (struct ptf_vm){1, end, (end + 0x1fffff) & ~0x1fffffull};
      a->id = i + 1;
      return 0;
   }
   case MALIKM_NR_PANTHOR_VM_DESTROY: {
      uint32_t id = ((struct drm_panthor_vm_destroy *)b)->id;
      if (!ptf_vm(id))
         return -MK_EINVAL;
      for (uint32_t i = 0; i < ptf_nmaps;)
         if (ptf_maps[i].vm == id)
            ptf_maps[i] = ptf_maps[--ptf_nmaps];
         else
            i++;
      memset(&ptf_vms[id - 1], 0, sizeof(ptf_vms[0]));
      return 0;
   }
   case MALIKM_NR_PANTHOR_VM_BIND:
      return ptf_vm_bind(b);
   case MALIKM_NR_PANTHOR_VM_GET_STATE: {
      struct drm_panthor_vm_get_state *a = (void *)b;
      if (!ptf_vm(a->vm_id))
         return -MK_EINVAL;
      a->state = DRM_PANTHOR_VM_STATE_USABLE;
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_CREATE: {
      struct drm_panthor_bo_create *a = (void *)b;
      uint64_t sz = (a->size + 4095) & ~4095ull;
      uint32_t h = 0;
      if (!sz || (a->flags & ~(uint32_t)(DRM_PANTHOR_BO_NO_MMAP | DRM_PANTHOR_BO_WB_MMAP)) ||
          (a->exclusive_vm_id && !ptf_vm(a->exclusive_vm_id)))
         return -MK_EINVAL;
      void *cpu = VirtualAlloc(NULL, (SIZE_T)sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (!cpu)
         return -MK_ENOMEM;
      for (uint32_t i = 0; i < ptf_bo_cap && !h; i++)
         if (!ptf_bos[i].cpu)
            h = i + 1;
      if (!h) {
         uint32_t was = ptf_bo_cap;
         if (ptf_grow((void **)&ptf_bos, &ptf_bo_cap, sizeof(*ptf_bos))) {
            VirtualFree(cpu, 0, MEM_RELEASE);
            return -MK_ENOMEM;
         }
         h = was + 1;
      }
      ptf_bos[h - 1] = (struct ptf_bo){cpu, sz, a->flags};
      a->size = sz;
      a->handle = h;
      /* MALIKM_FAKE_SHARED=1: the BO made inside d3d10umd's shared or
       * primary create stands for a runtime allocation, so d3d10umd marks
       * it shared (exports it) as on maliwddm. */
      if (fake_shared_on() && shared_next.mode && shared_next.mode != SHARED_OPEN && !shared_next.done) {
         shared_next.done = 1;
         shared_next.allocation = 0x40000000u | h;
      }
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_MMAP_OFFSET: {
      struct drm_panthor_bo_mmap_offset *a = (void *)b;
      struct ptf_bo *bo = ptf_bo(a->handle);
      if (!bo || (bo->flags & DRM_PANTHOR_BO_NO_MMAP))
         return -MK_EINVAL;
      a->offset = MALIKM_MMAP_OFFSET(a->handle);
      return 0;
   }
   case MALIKM_NR_GEM_CLOSE: {
      uint32_t h = ((struct drm_gem_close *)b)->handle;
      struct ptf_bo *bo = ptf_bo(h);
      if (!bo)
         return -MK_EINVAL;
      for (uint32_t i = 0; i < ptf_nmaps; i++)
         if (ptf_maps[i].bo == h)
            fprintf(stderr, "malikm-fake: g610: BO %u closed while still mapped at 0x%llx\n", h,
                    (unsigned long long)ptf_maps[i].va);
      VirtualFree(bo->cpu, 0, MEM_RELEASE);
      bo->cpu = NULL;
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_CREATE: {
      struct drm_panthor_group_create *a = (void *)b;
      uint32_t i;
      if (!ptf_vm(a->vm_id) || !a->queues.count || a->queues.count > 8 ||
          a->queues.stride < sizeof(struct drm_panthor_queue_create) ||
          a->priority > PANTHOR_GROUP_PRIORITY_MEDIUM ||
          (a->compute_core_mask & ~0x50005ull) || (a->fragment_core_mask & ~0x50005ull) ||
          (a->tiler_core_mask & ~1ull))
         return -MK_EINVAL;
      for (uint32_t q = 0; q < a->queues.count; q++) {
         const struct drm_panthor_queue_create *qc =
            (const void *)(b + a->queues.array + (size_t)q * a->queues.stride);
         uint32_t rb = qc->ringbuf_size;
         if (rb < 4096 || rb > (64u << 20) || (rb & (rb - 1)))
            return -MK_EINVAL;
      }
      for (i = 0; i < PTF_GROUPS && ptf_groups[i].used; i++)
         ;
      if (i == PTF_GROUPS)
         return -MK_ENOMEM;
      ptf_groups[i] = (struct ptf_group){1, a->vm_id, a->queues.count};
      a->group_handle = i + 1;
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_DESTROY: {
      uint32_t g = ((struct drm_panthor_group_destroy *)b)->group_handle;
      if (!g || g > PTF_GROUPS || !ptf_groups[g - 1].used)
         return -MK_EINVAL;
      memset(&ptf_groups[g - 1], 0, sizeof(ptf_groups[0]));
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_SUBMIT:
      return ptf_group_submit(b);
   case MALIKM_NR_PANTHOR_GROUP_GET_STATE: {
      struct drm_panthor_group_get_state *a = (void *)b;
      if (!a->group_handle || a->group_handle > PTF_GROUPS || !ptf_groups[a->group_handle - 1].used)
         return -MK_EINVAL;
      a->state = 0;
      a->fatal_queues = 0;
      return 0;
   }
   case MALIKM_NR_PANTHOR_TILER_HEAP_CREATE:
      return ptf_heap_create(b);
   case MALIKM_NR_PANTHOR_TILER_HEAP_DESTROY:
      return ptf_heap_destroy(((struct drm_panthor_tiler_heap_destroy *)b)->handle);
   case MALIKM_NR_PANTHOR_BO_SET_LABEL: {
      struct drm_panthor_bo_set_label *a = (void *)b;
      if (!ptf_bo(a->handle))
         return -MK_EINVAL;
      if (fake_trace() && a->label)
         fprintf(stderr, "malikm-fake: g610: BO %u is \"%s\"\n", a->handle, (const char *)(b + a->label));
      return 0;
   }
   case MALIKM_NR_PANTHOR_SET_USER_MMIO_OFFSET: {
      uint64_t off = ((struct drm_panthor_set_user_mmio_offset *)b)->offset;
      if (off != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT && off != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT)
         return -MK_EINVAL;
      ptf_mmio_offset = off;
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_SYNC: {
      struct drm_panthor_bo_sync *a = (void *)b;
      if (a->ops.count && a->ops.stride < sizeof(struct drm_panthor_bo_sync_op))
         return -MK_EINVAL;
      for (uint32_t i = 0; i < a->ops.count; i++) {
         const struct drm_panthor_bo_sync_op *op = (const void *)(b + a->ops.array + (size_t)i * a->ops.stride);
         const struct ptf_bo *bo = ptf_bo(op->handle);
         if (!bo || op->type > DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE ||
             op->offset + op->size > bo->size)
            return -MK_EINVAL;
      }
      return 0;   /* ordinary memory: nothing to clean */
   }
   case MALIKM_NR_PANTHOR_BO_QUERY_INFO: {
      struct drm_panthor_bo_query_info *a = (void *)b;
      const struct ptf_bo *bo = ptf_bo(a->handle);
      if (!bo)
         return -MK_EINVAL;
      a->extra_flags = 0;
      a->create_flags = bo->flags;
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_CREATE: {
      struct drm_syncobj_create *a = (void *)b;
      return ptf_so_new((a->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0, &a->handle);
   }
   case MALIKM_NR_SYNCOBJ_DESTROY: {
      struct ptf_so *o = ptf_so(((struct drm_syncobj_destroy *)b)->handle);
      if (!o)
         return -MK_EINVAL;
      memset(o, 0, sizeof(*o));
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_RESET:
   case MALIKM_NR_SYNCOBJ_SIGNAL: {
      struct drm_syncobj_array *a = (void *)b;
      const uint32_t *hs = (const uint32_t *)(b + a->handles);
      for (uint32_t i = 0; i < a->count_handles; i++)
         if (!ptf_so(hs[i]))
            return -MK_EINVAL;
      for (uint32_t i = 0; i < a->count_handles; i++) {
         struct ptf_so *o = ptf_so(hs[i]);
         if (nr == MALIKM_NR_SYNCOBJ_SIGNAL)
            o->fence = 1;
         else
            o->fence = 0, o->value = 0;
      }
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL:
   case MALIKM_NR_SYNCOBJ_QUERY: {
      struct drm_syncobj_timeline_array *a = (void *)b;
      const uint32_t *hs = (const uint32_t *)(b + a->handles);
      uint64_t *pts = (uint64_t *)(b + a->points);
      for (uint32_t i = 0; i < a->count_handles; i++) {
         struct ptf_so *o = ptf_so(hs[i]);
         if (!o)
            return -MK_EINVAL;
         if (nr == MALIKM_NR_SYNCOBJ_QUERY)
            pts[i] = o->value;
         else
            ptf_so_signal(o, pts[i]);
      }
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_TRANSFER: {
      struct drm_syncobj_transfer *a = (void *)b;
      struct ptf_so *src = ptf_so(a->src_handle), *dst = ptf_so(a->dst_handle);
      if (!src || !dst)
         return -MK_EINVAL;
      /* The source fence must exist; it is complete if it does. */
      if (!ptf_so_ready(src, a->src_point) && !(a->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT))
         return -MK_EINVAL;
      ptf_so_signal(dst, a->dst_point);
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_WAIT:
   case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT:
      return ptf_wait(b, nr);
   case MALIKM_NR_SYNCOBJ_EXPORT_SEQ: {
      MALIKM_SYNCOBJ_SEQ *q = (void *)b;
      const struct ptf_so *o = ptf_so(q->Handle);
      if (!o || !o->fence)
         return -MK_EINVAL;   /* no fence to export, as on Linux */
      q->Seq = 0;              /* and it is complete */
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_IMPORT_SEQ: {
      struct ptf_so *o = ptf_so(((MALIKM_SYNCOBJ_SEQ *)b)->Handle);
      if (!o)
         return -MK_EINVAL;
      o->fence = 1;
      return 0;
   }
   default:
      return -MK_ENOSYS;
   }
}

/* IOCTL_MALIKM_MAP on the emulated G610: a BO's memory, or the user MMIO
 * page (offset 0, see MALIKM_MMAP_USER_MMIO) whose first word is
 * LATEST_FLUSH_ID. */
static int
pt_fake_map(MALIKM_MAP *m)
{
   if (MALIKM_MMAP_HANDLE(m->Offset) == 0) {
      if (m->Offset != MALIKM_MMAP_USER_MMIO || m->Size > 4096)
         return -MK_EINVAL;
      if (!ptf_flush_page) {
         ptf_flush_page = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
         if (!ptf_flush_page)
            return -MK_ENOMEM;
      }
      m->Address = (uint64_t)(uintptr_t)ptf_flush_page;
      return 0;
   }
   struct ptf_bo *bo = ptf_bo(MALIKM_MMAP_HANDLE(m->Offset));
   if (!bo || (bo->flags & DRM_PANTHOR_BO_NO_MMAP) || m->Size > bo->size)
      return -MK_EINVAL;
   m->Address = (uint64_t)(uintptr_t)bo->cpu;
   return 0;
}

/* ---- Panthor over maliwddm (the Mali-G610's WDDM driver) ----
 *
 * Milestone M4, docs/G610-M4.md. The KMD has one GPU VM for every process
 * (WDDM 2.0 physical mode, as on the G52) and one group with one queue;
 * dxgkrnl orders the submissions. So, from Panthor's calls:
 *
 *   BO_CREATE        an allocation, as Panfrost's CREATE_BO on maliwddm
 *                    (shared surfaces and primaries included); its VA is
 *                    fixed by the KMD when it is created
 *   VM_BIND          nothing to do: a map answers the allocation's VA
 *                    (mesa-patches/0089's KMD-assigned VAs); a map at any
 *                    other VA is refused; unmaps are no-ops
 *   VM_CREATE        one VM, here; VM_GET_STATE asks the KMD
 *   GROUP_CREATE     a number here (one queue per group, as gallium makes
 *                    them); GROUP_GET_STATE says TIMEDOUT for a group made
 *                    before the last TDR
 *   GROUP_SUBMIT     one render of MW_CSF_COMMANDs, every live buffer in the
 *                    allocation list (as Panfrost's on maliwddm); the
 *                    group's queue state first (ptw_prologue), each
 *                    command stamped with the group's reset generation
 *   DEV_QUERY, TILER_HEAP_CREATE/DESTROY
 *                    MW_ESCAPE_CSF, carried as IOCTL_MALIKM_DRM carries them
 *   syncobjs         kept here: a point signals when the render it was
 *                    attached to completes (wseq, as the G52's binary
 *                    syncobjs); waits within a device are met by the queue's
 *                    order, a wait on another device's point waits for it
 *   LATEST_FLUSH_ID  a page of zeros: the KMD reads the register itself
 *
 * Under wddm_lock, with the device current (wddm_ioctl).
 */

/* The adapter is a CSF Mali (MW_ESCAPE_GPU_INFO's GPU_PROD_ID). */
static int
pt_wddm(void)
{
   return wddm_on() && !fake_on() && (wgpu.Valid & 1) &&
          MW_GPU_ARCH_MAJOR((uint32_t)wgpu.Value[0]) >= MW_GPU_ARCH_CSF;
}

struct ptw_point {
   uint64_t point, seq;
};

struct ptw_so {
   uint8_t used;
   uint8_t bin;                /* binary payload: 0 none, 1 signalled, 2 pending on bseq */
   uint8_t dev;                /* the device whose wseq bseq and the points count in */
   uint64_t bseq;
   uint64_t done;              /* timeline: every point up to this has signalled */
   uint32_t npend, cap;
   struct ptw_point *pend;     /* timeline points not known done, ascending */
};

#define PTW_GROUPS 256

static struct ptw_so *ptw_sos;
static uint32_t ptw_so_cap;
static struct {
   uint8_t used;
   uint8_t gen_ok;             /* gen is known (MW_CSF_OP_INFO answered) */
   uint32_t gen;               /* the KMD's reset generation when it was made */
   /* Its queue state (ptw_prologue): what the context's first stream set. */
   uint8_t scans;              /* streams looked at for it */
   uint8_t has_heap, has_exc;
   uint64_t heap;              /* HEAP_SET: the tiler heap context */
   uint64_t exc_addr;          /* SET_EXCEPTION_HANDLER (tiler OOM) */
   uint32_t exc_len;
   uint32_t pro_bo;            /* the BO the prologue is in, 0 none yet */
   unsigned pro_dev;           /* the device it belongs to */
   uint64_t pro_va;
   uint32_t pro_size;
} ptw_groups[PTW_GROUPS];
static void *ptw_flush_page;

static struct ptw_so *
ptw_so(uint32_t h)
{
   return h && h <= ptw_so_cap && ptw_sos[h - 1].used ? &ptw_sos[h - 1] : NULL;
}

/* Is submission seq of device dev done? No waiting. */
static int
ptw_seq_done(unsigned dev, uint64_t seq)
{
   struct wdev *was = wactive;
   int r;

   if (!seq)
      return 1;
   if (dev == (unsigned)(wactive - wdevs))
      return s_done(1, seq);
   wselect(&wdevs[dev]);
   r = s_done(1, seq);
   wselect(was);
   return r;
}

static void
ptw_refresh(struct ptw_so *o)
{
   uint32_t k = 0;

   while (k < o->npend && ptw_seq_done(o->dev, o->pend[k].seq)) {
      if (o->pend[k].point > o->done)
         o->done = o->pend[k].point;
      k++;
   }
   if (k) {
      memmove(o->pend, o->pend + k, (o->npend - k) * sizeof(o->pend[0]));
      o->npend -= k;
   }
}

static int
ptw_ready(struct ptw_so *o, uint64_t point)
{
   if (!point)
      return o->bin == 1 || (o->bin == 2 && ptw_seq_done(o->dev, o->bseq));
   ptw_refresh(o);
   return point <= o->done;
}

/* Has anything been submitted that will signal (o, point)? */
static int
ptw_submitted(const struct ptw_so *o, uint64_t point)
{
   if (!point)
      return o->bin != 0;
   return point <= o->done || (o->npend && o->pend[o->npend - 1].point >= point);
}

/* The submission (o, point) waits for, 0 if none is known. */
static uint64_t
ptw_seq_of(const struct ptw_so *o, uint64_t point)
{
   if (!point)
      return o->bin == 2 ? o->bseq : 0;
   for (uint32_t k = 0; k < o->npend; k++)
      if (o->pend[k].point >= point)
         return o->pend[k].seq;
   return 0;
}

/* (o, point) signals when submission seq of the current device is done; 0:
 * signalled now. */
static int
ptw_attach(struct ptw_so *o, uint64_t point, uint64_t seq)
{
   unsigned dev = (unsigned)(wactive - wdevs);

   if (seq && o->dev != dev && (o->bin == 2 || o->npend)) {
      /* Points of two devices in one syncobj: the older ones first. */
      ptw_refresh(o);
   }
   o->dev = (uint8_t)dev;
   if (!point) {
      o->bin = seq ? 2 : 1;
      o->bseq = seq;
      return 0;
   }
   if (!seq) {
      if (point > o->done)
         o->done = point;
      return 0;
   }
   if (o->npend && o->pend[o->npend - 1].point >= point) {
      /* Not a new point: the later submission covers it. */
      if (o->pend[o->npend - 1].seq < seq)
         o->pend[o->npend - 1].seq = seq;
      return 0;
   }
   if (o->npend == o->cap) {
      uint32_t cap = o->cap ? o->cap * 2 : 8;
      struct ptw_point *n = realloc(o->pend, cap * sizeof(*n));
      if (!n)
         return -MK_ENOMEM;
      o->pend = n;
      o->cap = cap;
   }
   o->pend[o->npend].point = point;
   o->pend[o->npend].seq = seq;
   o->npend++;
   return 0;
}

/* Wait until (o, point) is submitted (only if wait_submit) and signalled. */
static int
ptw_wait_one(struct ptw_so *o, uint64_t point, int wait_submit, ULONGLONG end, int infinite)
{
   for (;;) {
      if (ptw_ready(o, point))
         return 0;
      if (ptw_submitted(o, point)) {
         /* Its device's renders are in order: all of them done is enough. */
         int r = s_idle(1, o->dev);
         if (r < 0)
            return r;
         ptw_refresh(o);
         if (ptw_ready(o, point))
            return 0;
         continue;
      }
      if (!wait_submit)
         return -MK_EINVAL;
      if (!infinite && GetTickCount64() >= end)
         return -MK_ETIME;
      s_pause(1);
   }
}

static int
ptw_wait(const uint32_t *hs, const uint64_t *pts, uint32_t n, int64_t timeout, uint32_t flags,
         uint32_t *first)
{
   const int all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
   const int submit = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) != 0;
   const int avail = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;
   const int infinite = timeout == MALIKM_TIMEOUT_INFINITE;
   const ULONGLONG end = GetTickCount64() + (infinite ? 0 : (ULONGLONG)((timeout + 999999) / 1000000));

   if (!n)
      return -MK_EINVAL;
   for (;;) {
      uint32_t ready = 0, firsti = UINT32_MAX;
      for (uint32_t i = 0; i < n; i++) {
         struct ptw_so *o = ptw_so(hs[i]);
         uint64_t p = pts ? pts[i] : 0;
         if (!o)
            return -MK_EINVAL;
         if (avail ? ptw_submitted(o, p) : ptw_ready(o, p)) {
            ready++;
            if (firsti == UINT32_MAX)
               firsti = i;
         } else if (!ptw_submitted(o, p) && !submit && !avail) {
            return -MK_EINVAL;
         }
      }
      if (all ? ready == n : ready > 0) {
         if (first)
            *first = firsti;
         return 0;
      }
      if (timeout == 0)
         return -MK_ETIME;
      /* Submitted points: wait for their devices; then look again. */
      int waited = 0;
      for (uint32_t i = 0; i < n; i++) {
         struct ptw_so *o = ptw_so(hs[i]);
         uint64_t p = pts ? pts[i] : 0;
         if (!avail && ptw_submitted(o, p) && !ptw_ready(o, p)) {
            int r = ptw_wait_one(o, p, 0, end, infinite);
            if (r < 0)
               return r;
            waited = 1;
            if (!all)
               break;
         }
      }
      if (waited)
         continue;
      if (!infinite && GetTickCount64() >= end)
         return -MK_ETIME;
      s_pause(1);
   }
}

static int
ptw_so_new(int signalled, uint32_t *handle)
{
   uint32_t i;

   for (i = 0; i < ptw_so_cap && ptw_sos[i].used; i++)
      ;
   if (i == ptw_so_cap) {
      uint32_t cap = ptw_so_cap ? ptw_so_cap * 2 : 64;
      struct ptw_so *n = realloc(ptw_sos, cap * sizeof(*n));
      if (!n)
         return -MK_ENOMEM;
      memset(n + ptw_so_cap, 0, (cap - ptw_so_cap) * sizeof(*n));
      ptw_sos = n;
      ptw_so_cap = cap;
   }
   memset(&ptw_sos[i], 0, sizeof(ptw_sos[i]));
   ptw_sos[i].used = 1;
   ptw_sos[i].bin = signalled ? 1 : 0;
   ptw_sos[i].dev = (uint8_t)(wactive - wdevs);
   *handle = i + 1;
   return 0;
}

/* The signal operations of a submission or a bind: their points signal
 * with submission seq (0: now). */
static int
ptw_signal_ops(uint8_t *b, uint32_t len, const struct drm_panthor_obj_array *a, uint64_t seq)
{
   if (!a->count)
      return 0;
   if (a->stride < sizeof(struct drm_panthor_sync_op) || !a->array || a->array > len ||
       (uint64_t)a->count * a->stride > len - a->array)
      return -MK_EINVAL;
   for (uint32_t k = 0; k < a->count; k++) {
      const struct drm_panthor_sync_op *s = (const void *)(b + a->array + (size_t)k * a->stride);
      struct ptw_so *o = ptw_so(s->handle);
      uint64_t p = (s->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK) ==
                   DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ ? s->timeline_value : 0;
      if (!(s->flags & DRM_PANTHOR_SYNC_OP_SIGNAL))
         continue;
      if (!o)
         return -MK_EINVAL;
      int r = ptw_attach(o, p, seq);
      if (r)
         return r;
   }
   return 0;
}

/* The wait operations of a submission: a point of another device that is
 * not done yet is waited for on the CPU (the KMD's queue orders one
 * device's renders, not two devices'). */
static int
ptw_wait_ops(uint8_t *b, uint32_t len, const struct drm_panthor_obj_array *a)
{
   unsigned dev = (unsigned)(wactive - wdevs);

   if (!a->count)
      return 0;
   if (a->stride < sizeof(struct drm_panthor_sync_op) || !a->array || a->array > len ||
       (uint64_t)a->count * a->stride > len - a->array)
      return -MK_EINVAL;
   for (uint32_t k = 0; k < a->count; k++) {
      const struct drm_panthor_sync_op *s = (const void *)(b + a->array + (size_t)k * a->stride);
      struct ptw_so *o;
      uint64_t p;
      if (s->flags & DRM_PANTHOR_SYNC_OP_SIGNAL)
         continue;
      o = ptw_so(s->handle);
      if (!o)
         return -MK_EINVAL;
      p = (s->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK) ==
          DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ ? s->timeline_value : 0;
      if (o->dev != dev && ptw_submitted(o, p) && !ptw_ready(o, p)) {
         int r = ptw_wait_one(o, p, 0, 0, 1);
         if (r < 0)
            return r;
      }
   }
   return 0;
}

/* MW_ESCAPE_CSF: Op, and for OP_DRM the message (struct and arrays). */
static int
ptw_escape(uint32_t op, uint32_t nr, uint8_t *b, uint32_t len, MW_ESCAPE_CSF_DATA *out)
{
   size_t total = sizeof(MW_ESCAPE_CSF_DATA) + len;
   uint8_t *m = calloc(1, total);
   MW_ESCAPE_CSF_DATA *d = (MW_ESCAPE_CSF_DATA *)m;
   int r;

   if (!m)
      return -MK_ENOMEM;
   d->Code = MW_ESCAPE_CSF;
   d->Op = op;
   d->Nr = nr;
   d->Size = len;
   if (len)
      memcpy(m + sizeof(*d), b, len);
   if (w_escape(m, (UINT)total) < 0) {
      free(m);
      return -MK_EIO;
   }
   r = d->Result;
   if (len)
      memcpy(b, m + sizeof(*d), len);
   if (out)
      *out = *d;
   free(m);
   return r;
}

/* Up to MW_MAX_CSF_COMMANDS streams in one render; every live buffer in the
 * allocation list but the runtime's resources, as Panfrost's submissions on
 * maliwddm (wsubmit): a stream names no buffers, and at WDDM 1.3 VidMm pages
 * in only what the list names. */
static int
ptw_render(const MW_CSF_COMMAND *cmds, uint32_t n)
{
   static uint64_t mark;
   uint32_t nalloc = 0;
   NTSTATUS st;

   if ((size_t)n * sizeof(MW_CSF_COMMAND) > wcmd_size)
      return -MK_E2BIG;
   mark++;
   for (uint32_t i = 0; i < wbo_cap && nalloc < walloc_size; i++) {
      struct wbo *bo = &wbo[i];
      if (!bo->h || bo->released || bo->primary || bo->rt_resource || bo->listed == mark)
         continue;
      bo->listed = mark;
      memset(&walloc[nalloc], 0, sizeof(walloc[nalloc]));
      walloc[nalloc].hAllocation = bo->h;
      walloc[nalloc].WriteOperation = 1;
      nalloc++;
   }
   memcpy(wcmd, cmds, n * sizeof(MW_CSF_COMMAND));
   st = w_render((UINT)(n * sizeof(MW_CSF_COMMAND)), nalloc);
   if (st < 0) {
      if (trace_on())
         fprintf(stderr, "malikm-wddm: panthor render failed 0x%08lx\n", (unsigned long)st);
      return -MK_EIO;
   }
   wseq++;
   for (uint32_t i = 0; i < wbo_cap; i++)
      if (wbo[i].h && wbo[i].listed == mark)
         wbo[i].used = wseq;
   if (ddi.last_event && !ddi.last_unsignalled)
      wring_push(wseq, ddi.last_event);
   return 0;
}

/*
 * Each Panfrost context's queue state, again before each of its streams.
 *
 * Panthor gives every context a group of its own, and Panfrost sets that
 * group's queue up once, in csf_init_context's first stream: HEAP_SET (its
 * tiler heap context) and SET_EXCEPTION_HANDLER (its tiler OOM handler).
 * Both are state of the queue, not of a stream, and no later stream sets
 * them again. Over maliwddm every context of every process shares the KMD's
 * one queue, so each context's draws ran with the heap and the OOM handler
 * of whichever context was set up last; after that context went away (its
 * heap destroyed, its handler BO freed and reused), and after every KMD
 * reset (a new group, with no heap set at all), the next HEAP_OPERATION is
 * CS_INSTR_INVALID. The board (2026-12-16, 00b0e13): CsfCsFatal 0x3149
 * (0x49 CS_INSTR_INVALID, opcode 0x31 HEAP_OPERATION), MMU read faults in
 * the kernel range where the heaps are, and a TDR every 3 s.
 *
 * So the first stream of each group is read here (it is csf_init_context's,
 * a few MOVEs and those two instructions), what it set is kept, and every
 * later render of the group starts with a stream of the shim's own that
 * sets the same again (MOVE48 r72, HEAP_SET r72, MOVE48 r86, MOVE32 r88,
 * SET_EXCEPTION_HANDLER, as csf_init_context does). Those registers are free
 * between streams: Panfrost sets them only there.
 */
#define PTW_CS_MOVE48      1
#define PTW_CS_MOVE32      2
#define PTW_CS_SET_EXC     25
#define PTW_CS_HEAP_SET    48
#define PTW_CS_EXC_OOM     2       /* CS Exception Type: tiler OOM */
#define PTW_SCAN_STREAMS   2       /* the init stream is the group's first */
#define PTW_SCAN_INSTRS    1024

/* The CPU view of len bytes at GPU address va, if a mapped BO holds them. */
static const uint64_t *
ptw_cpu_at(uint64_t va, uint64_t len)
{
   for (uint32_t i = 0; i < wbo_cap; i++) {
      struct wbo *bo = &wbo[i];
      if (bo->h && bo->cpu && va >= bo->va && va - bo->va < bo->size && len <= bo->size - (va - bo->va))
         return (const uint64_t *)((uint8_t *)bo->cpu + (va - bo->va));
   }
   return NULL;
}

/* What a stream of group g sets of its queue's state. */
static void
ptw_scan(uint32_t g, uint64_t addr, uint32_t size)
{
   uint32_t regs[256] = {0};
   uint32_t n = size / 8 < PTW_SCAN_INSTRS ? size / 8 : PTW_SCAN_INSTRS;
   const uint64_t *ins = ptw_cpu_at(addr, (uint64_t)n * 8);

   ptw_groups[g].scans++;
   if (!ins) {
      static volatile LONG said = 0;
      if (InterlockedIncrement(&said) <= 8)
         DebugPrintf("panthor-wddm: group %u: stream 0x%llx not mapped, its queue state is not known\n", g + 1,
                     (unsigned long long)addr);
      return;
   }
   for (uint32_t i = 0; i < n; i++) {
      uint64_t v = ins[i];
      uint32_t opc = (uint32_t)(v >> 56), a = (uint32_t)(v >> 40) & 0xff;
      switch (opc) {
      case PTW_CS_MOVE48: {
         uint32_t r = (uint32_t)(v >> 48) & 0xff;
         regs[r] = (uint32_t)v;
         regs[(r + 1) & 0xff] = (uint32_t)(v >> 32) & 0xffff;
         break;
      }
      case PTW_CS_MOVE32:
         regs[(v >> 48) & 0xff] = (uint32_t)v;
         break;
      case PTW_CS_HEAP_SET:
         ptw_groups[g].heap = regs[a] | (uint64_t)regs[(a + 1) & 0xff] << 32;
         ptw_groups[g].has_heap = 1;
         break;
      case PTW_CS_SET_EXC:
         if ((v & 0xff) == PTW_CS_EXC_OOM) {
            ptw_groups[g].exc_addr = regs[a] | (uint64_t)regs[(a + 1) & 0xff] << 32;
            ptw_groups[g].exc_len = regs[(v >> 32) & 0xff];
            ptw_groups[g].has_exc = 1;
         }
         break;
      default:
         break;
      }
   }
}

/* The prologue of group g, made the first time it is needed: 1 and *c, or
 * 0 when the group's state is not known (its renders then go as before). */
static int
ptw_prologue(uint32_t g, MW_CSF_COMMAND *c)
{
   unsigned dev = (unsigned)(wactive - wdevs);

   if (!ptw_groups[g].has_heap && !ptw_groups[g].has_exc)
      return 0;
   if (ptw_groups[g].pro_bo && ptw_groups[g].pro_dev != dev)
      return 0;       /* another device's BO is not in this one's lists */
   if (!ptw_groups[g].pro_bo) {
      struct drm_panfrost_create_bo pf = {0};
      unsigned char saved[sizeof(shared_next)];
      struct wbo *bo;
      uint64_t *ins;
      uint32_t n = 0;
      int r;

      /* Not a resource's BO: a shared or primary creation the runtime
       * began waits for the BO Panfrost makes next. */
      memcpy(saved, &shared_next, sizeof(saved));
      memset(&shared_next, 0, sizeof(shared_next));
      pf.size = 4096;
      r = wddm_drm(MALIKM_NR_PANFROST_CREATE_BO, (uint8_t *)&pf, sizeof(pf));
      memcpy(&shared_next, saved, sizeof(saved));
      bo = r ? NULL : wddm_bo(pf.handle);
      if (bo && !bo->cpu)
         bo->cpu = w_lock(bo->h);
      if (!bo || !bo->cpu) {
         static volatile LONG said = 0;
         if (InterlockedIncrement(&said) <= 8)
            DebugPrintf("panthor-wddm: group %u: no BO for its queue state (%d)\n", g + 1, r);
         if (bo) {
            struct drm_gem_close gc = {pf.handle, 0};
            (void)wddm_drm(MALIKM_NR_GEM_CLOSE, (uint8_t *)&gc, sizeof(gc));
         }
         ptw_groups[g].has_heap = ptw_groups[g].has_exc = 0;
         return 0;
      }
      ins = bo->cpu;
      if (ptw_groups[g].has_heap) {
         ins[n++] = (uint64_t)PTW_CS_MOVE48 << 56 | 72ull << 48 | (ptw_groups[g].heap & 0xffffffffffffull);
         ins[n++] = (uint64_t)PTW_CS_HEAP_SET << 56 | 72ull << 40;
      }
      if (ptw_groups[g].has_exc) {
         ins[n++] = (uint64_t)PTW_CS_MOVE48 << 56 | 86ull << 48 | (ptw_groups[g].exc_addr & 0xffffffffffffull);
         ins[n++] = (uint64_t)PTW_CS_MOVE32 << 56 | 88ull << 48 | ptw_groups[g].exc_len;
         ins[n++] = (uint64_t)PTW_CS_SET_EXC << 56 | 86ull << 40 | 88ull << 32 | PTW_CS_EXC_OOM;
      }
      MemoryBarrier();
      ptw_groups[g].pro_bo = pf.handle;
      ptw_groups[g].pro_dev = dev;
      ptw_groups[g].pro_va = bo->va;
      ptw_groups[g].pro_size = n * 8;
   }
   memset(c, 0, sizeof(*c));
   c->Type = MW_CMD_CSF;
   c->StreamAddr = ptw_groups[g].pro_va;
   c->StreamSize = ptw_groups[g].pro_size;
   c->Gen = ptw_groups[g].gen_ok ? ptw_groups[g].gen + 1 : 0;
   return 1;
}

/* GROUP_DESTROY: the group's prologue BO goes (after its last render, as
 * every BO: GEM_CLOSE defers the destruction). */
static void
ptw_group_free(uint32_t g)
{
   if (ptw_groups[g].pro_bo && ptw_groups[g].pro_dev == (unsigned)(wactive - wdevs)) {
      struct drm_gem_close gc = {ptw_groups[g].pro_bo, 0};
      (void)wddm_drm(MALIKM_NR_GEM_CLOSE, (uint8_t *)&gc, sizeof(gc));
   }
   memset(&ptw_groups[g], 0, sizeof(ptw_groups[g]));
}

#define PTW_ARRAY_OK(len, a, elem) \
   (!(a)->count || ((a)->stride >= sizeof(elem) && (a)->array && (a)->array <= (len) && \
                    (uint64_t)(a)->count * (a)->stride <= (len) - (a)->array))

static int pt_wddm_drm_one(uint32_t nr, uint8_t *b, uint32_t size, uint32_t len);

/* Every Panthor call over maliwddm. A failure is logged (the first 32, and
 * not a wait's -ETIME): Panfrost asserts on several of them in a context's
 * re-initialization after a TDR (csf_cleanup_context, csf_init_context),
 * and the UMD log is where the board run shows which. */
static int
pt_wddm_drm(uint32_t nr, uint8_t *b, uint32_t size, uint32_t len)
{
   int r = pt_wddm_drm_one(nr, b, size, len);

   if (r && r != -MK_ETIME && nr != MALIKM_NR_GET_CAP) {
      static volatile LONG said = 0;
      if (InterlockedIncrement(&said) <= 32)
         DebugPrintf("panthor-wddm: call 0x%x failed: %d\n", nr, r);
   }
   return r;
}

static int
pt_wddm_drm_one(uint32_t nr, uint8_t *b, uint32_t size, uint32_t len)
{
   if (len < size)
      return -MK_EINVAL;
   switch (nr) {
   case MALIKM_NR_GET_CAP: {
      struct drm_get_cap *a = (void *)b;
      switch (a->capability) {
      case DRM_CAP_SYNCOBJ:
      case DRM_CAP_SYNCOBJ_TIMELINE:
      case MALIKM_CAP_PANTHOR_KMD_VA:
         a->value = 1;
         return 0;
      default:
         return -MK_EINVAL;
      }
   }
   case MALIKM_NR_PANTHOR_DEV_QUERY:
   case MALIKM_NR_PANTHOR_TILER_HEAP_CREATE:
   case MALIKM_NR_PANTHOR_TILER_HEAP_DESTROY:
   case MALIKM_NR_PANTHOR_VM_GET_STATE:
      return ptw_escape(MW_CSF_OP_DRM, nr, b, len, NULL);
   case MALIKM_NR_PANTHOR_VM_CREATE: {
      struct drm_panthor_vm_create *a = (void *)b;
      if (a->flags)
         return -MK_EINVAL;
      a->id = 1;
      /* What Mesa may hand out itself; with KMD VAs it hands out nothing. */
      a->user_va_range = 0x100000000ull;
      return 0;
   }
   case MALIKM_NR_PANTHOR_VM_DESTROY:
      return ((struct drm_panthor_vm_destroy *)b)->id == 1 ? 0 : -MK_EINVAL;
   case MALIKM_NR_PANTHOR_VM_BIND: {
      struct drm_panthor_vm_bind *a = (void *)b;
      if (a->vm_id != 1 || !PTW_ARRAY_OK(len, &a->ops, struct drm_panthor_vm_bind_op))
         return -MK_EINVAL;
      for (uint32_t i = 0; i < a->ops.count; i++) {
         struct drm_panthor_vm_bind_op *op = (void *)(b + a->ops.array + (size_t)i * a->ops.stride);
         uint32_t type = op->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
         if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
            struct wbo *bo = wddm_bo(op->bo_handle);
            if (!bo || op->bo_offset > bo->size || op->size > bo->size - op->bo_offset)
               return -MK_EINVAL;
            if (op->flags & MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA) {
               op->va = bo->va + op->bo_offset;
            } else if (op->va != bo->va + op->bo_offset) {
               static volatile LONG said = 0;
               if (InterlockedIncrement(&said) <= 8)
                  DebugPrintf("panthor-wddm: a map at VA 0x%llx, not the allocation's 0x%llx: refused\n",
                              (unsigned long long)op->va, (unsigned long long)(bo->va + op->bo_offset));
               return -MK_EINVAL;
            }
         } else if (type != DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP &&
                    type != DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
            return -MK_EINVAL;
         }
      }
      /* Done at once, after everything this device submitted (the waits
       * are met by the queue's order). */
      for (uint32_t i = 0; i < a->ops.count; i++) {
         struct drm_panthor_vm_bind_op *op = (void *)(b + a->ops.array + (size_t)i * a->ops.stride);
         int r = ptw_signal_ops(b, len, &op->syncs, wseq);
         if (r)
            return r;
      }
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_CREATE: {
      struct drm_panthor_bo_create *a = (void *)b;
      struct drm_panfrost_create_bo pf = {0};
      uint64_t sz = (a->size + 4095) & ~4095ull;
      int r;
      if (!a->size || sz > 0xFFFFF000ull)
         return -MK_EINVAL;
      /* Executable or not is a matter of the bind; the KMD maps every
       * allocation executable on a CSF Mali. */
      pf.size = (uint32_t)sz;
      pf.flags = 0;
      r = wddm_drm(MALIKM_NR_PANFROST_CREATE_BO, (uint8_t *)&pf, sizeof(pf));
      if (r)
         return r;
      a->handle = pf.handle;
      a->size = sz;
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_MMAP_OFFSET: {
      struct drm_panthor_bo_mmap_offset *a = (void *)b;
      if (!wddm_bo(a->handle))
         return -MK_ENOENT;
      a->offset = MALIKM_MMAP_OFFSET(a->handle);
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_QUERY_INFO: {
      struct drm_panthor_bo_query_info *a = (void *)b;
      if (!wddm_bo(a->handle))
         return -MK_ENOENT;
      a->extra_flags = 0;
      a->create_flags = 0;
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_SYNC:
   case MALIKM_NR_PANTHOR_BO_SET_LABEL:
   case MALIKM_NR_PANTHOR_SET_USER_MMIO_OFFSET:
      /* Allocations are write-combined for the CPU: nothing to clean. */
      return 0;
   case MALIKM_NR_GEM_CLOSE:
      return wddm_drm(nr, b, size);
   case MALIKM_NR_PANTHOR_GROUP_CREATE: {
      struct drm_panthor_group_create *a = (void *)b;
      MW_ESCAPE_CSF_DATA info = {0};
      uint32_t i;
      if (a->vm_id != 1 || a->queues.count != 1)
         return -MK_EINVAL;
      for (i = 0; i < PTW_GROUPS && ptw_groups[i].used; i++)
         ;
      if (i == PTW_GROUPS)
         return -MK_ENOSPC;
      memset(&ptw_groups[i], 0, sizeof(ptw_groups[i]));
      ptw_groups[i].gen_ok = ptw_escape(MW_CSF_OP_INFO, 0, NULL, 0, &info) == 0;
      ptw_groups[i].used = 1;
      ptw_groups[i].gen = info.ResetGen;
      a->group_handle = i + 1;
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_DESTROY: {
      uint32_t h = ((struct drm_panthor_group_destroy *)b)->group_handle;
      if (!h || h > PTW_GROUPS || !ptw_groups[h - 1].used)
         return -MK_EINVAL;
      ptw_group_free(h - 1);
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_GET_STATE: {
      struct drm_panthor_group_get_state *a = (void *)b;
      MW_ESCAPE_CSF_DATA info = {0};
      if (!a->group_handle || a->group_handle > PTW_GROUPS || !ptw_groups[a->group_handle - 1].used)
         return -MK_EINVAL;
      (void)ptw_escape(MW_CSF_OP_INFO, 0, NULL, 0, &info);
      a->state = info.ResetGen != ptw_groups[a->group_handle - 1].gen || (info.State & MW_CSF_STATE_HUNG)
                    ? DRM_PANTHOR_GROUP_STATE_TIMEDOUT : 0;
      a->fatal_queues = 0;
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_SUBMIT: {
      struct drm_panthor_group_submit *a = (void *)b;
      MW_CSF_COMMAND cmds[MW_MAX_CSF_COMMANDS];
      uint32_t n = 0;
      int r;
      if (!a->group_handle || a->group_handle > PTW_GROUPS || !ptw_groups[a->group_handle - 1].used ||
          !PTW_ARRAY_OK(len, &a->queue_submits, struct drm_panthor_queue_submit))
         return -MK_EINVAL;
      /* A group made before the KMD's last reset is dead, as a group
       * panthor killed: refused, so Panfrost asks GROUP_GET_STATE (TIMEDOUT)
       * and re-initializes the context, with a new group and a new tiler
       * heap. Accepted, it kept its old heap, which a full reset had freed:
       * on the board every frame faulted at the old heap's VA and dxgkrnl
       * reset again and again. Not refused while the KMD's group is only
       * hung: the TDR that resets it has not come yet, and a context made
       * now would be refused again after it. */
      {
         MW_ESCAPE_CSF_DATA info = {0};
         if (ptw_escape(MW_CSF_OP_INFO, 0, NULL, 0, &info) == 0 &&
             info.ResetGen != ptw_groups[a->group_handle - 1].gen) {
            static volatile LONG said = 0;
            if (InterlockedIncrement(&said) <= 8)
               DebugPrintf("panthor-wddm: group %u made before reset %u: refused, the context starts again\n",
                           a->group_handle, info.ResetGen);
            return -MK_EINVAL;
         }
      }
      for (uint32_t i = 0; i < a->queue_submits.count; i++) {
         const struct drm_panthor_queue_submit *qs =
            (const void *)(b + a->queue_submits.array + (size_t)i * a->queue_submits.stride);
         if (qs->queue_index != 0 || (qs->stream_size == 0) != (qs->stream_addr == 0) ||
             (qs->stream_addr & 63) || (qs->stream_size & 7))
            return -MK_EINVAL;
         r = ptw_wait_ops(b, len, &qs->syncs);
         if (r)
            return r;
      }
      {
         const uint32_t g = a->group_handle - 1;
         /* Every render of the group starts with its queue state (above).
          * The group's first stream is the one that sets it: read first,
          * so that it goes with its own prologue too. */
         uint32_t first = 0;
         for (uint32_t i = 0; i < a->queue_submits.count && ptw_groups[g].scans < PTW_SCAN_STREAMS &&
                               !ptw_groups[g].has_heap; i++) {
            const struct drm_panthor_queue_submit *qs =
               (const void *)(b + a->queue_submits.array + (size_t)i * a->queue_submits.stride);
            if (qs->stream_size)
               ptw_scan(g, qs->stream_addr, qs->stream_size);
         }
         first = ptw_prologue(g, &cmds[0]) ? 1 : 0;
         n = first;
         for (uint32_t i = 0; i < a->queue_submits.count; i++) {
            const struct drm_panthor_queue_submit *qs =
               (const void *)(b + a->queue_submits.array + (size_t)i * a->queue_submits.stride);
            if (!qs->stream_size)
               continue;
            memset(&cmds[n], 0, sizeof(cmds[n]));
            cmds[n].Type = MW_CMD_CSF;
            cmds[n].StreamAddr = qs->stream_addr;
            cmds[n].StreamSize = qs->stream_size;
            cmds[n].LatestFlush = qs->latest_flush;
            cmds[n].Gen = ptw_groups[g].gen_ok ? ptw_groups[g].gen + 1 : 0;
            if (++n == MW_MAX_CSF_COMMANDS) {
               r = ptw_render(cmds, n);
               if (r)
                  return r;
               n = first;      /* cmds[0], the prologue, stays */
            }
         }
         if (n == first)
            n = 0;              /* nothing after the prologue */
      }
      if (n) {
         r = ptw_render(cmds, n);
         if (r)
            return r;
      }
      /* Each signal goes with the last render made, or with what was
       * already submitted for a submission with no stream. */
      for (uint32_t i = 0; i < a->queue_submits.count; i++) {
         const struct drm_panthor_queue_submit *qs =
            (const void *)(b + a->queue_submits.array + (size_t)i * a->queue_submits.stride);
         r = ptw_signal_ops(b, len, &qs->syncs, wseq);
         if (r)
            return r;
      }
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_CREATE: {
      struct drm_syncobj_create *a = (void *)b;
      return ptw_so_new((a->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0, &a->handle);
   }
   case MALIKM_NR_SYNCOBJ_DESTROY: {
      struct ptw_so *o = ptw_so(((struct drm_syncobj_destroy *)b)->handle);
      if (!o)
         return -MK_EINVAL;
      free(o->pend);
      memset(o, 0, sizeof(*o));
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_RESET:
   case MALIKM_NR_SYNCOBJ_SIGNAL: {
      struct drm_syncobj_array *a = (void *)b;
      if ((uint64_t)a->count_handles * 4 > len || (a->count_handles && a->handles > len - (uint64_t)a->count_handles * 4))
         return -MK_EINVAL;
      const uint32_t *hs = (const uint32_t *)(b + a->handles);
      for (uint32_t i = 0; i < a->count_handles; i++)
         if (!ptw_so(hs[i]))
            return -MK_EINVAL;
      for (uint32_t i = 0; i < a->count_handles; i++) {
         struct ptw_so *o = ptw_so(hs[i]);
         o->bin = nr == MALIKM_NR_SYNCOBJ_SIGNAL ? 1 : 0;
         o->bseq = 0;
      }
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL: {
      struct drm_syncobj_timeline_array *a = (void *)b;
      if ((uint64_t)a->count_handles * 12 > len ||
          (a->count_handles && (a->handles > len - (uint64_t)a->count_handles * 4 ||
                                a->points > len - (uint64_t)a->count_handles * 8)))
         return -MK_EINVAL;
      const uint32_t *hs = (const uint32_t *)(b + a->handles);
      const uint64_t *ps = (const uint64_t *)(b + a->points);
      for (uint32_t i = 0; i < a->count_handles; i++)
         if (!ptw_so(hs[i]))
            return -MK_EINVAL;
      for (uint32_t i = 0; i < a->count_handles; i++)
         (void)ptw_attach(ptw_so(hs[i]), ps[i], 0);
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_WAIT: {
      struct drm_syncobj_wait *a = (void *)b;
      if ((uint64_t)a->count_handles * 4 > len || (a->count_handles && a->handles > len - (uint64_t)a->count_handles * 4))
         return -MK_EINVAL;
      return ptw_wait((const uint32_t *)(b + a->handles), NULL, a->count_handles, a->timeout_nsec, a->flags,
                      &a->first_signaled);
   }
   case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT: {
      struct drm_syncobj_timeline_wait *a = (void *)b;
      if ((uint64_t)a->count_handles * 12 > len ||
          (a->count_handles && (a->handles > len - (uint64_t)a->count_handles * 4 ||
                                a->points > len - (uint64_t)a->count_handles * 8)))
         return -MK_EINVAL;
      return ptw_wait((const uint32_t *)(b + a->handles), (const uint64_t *)(b + a->points), a->count_handles,
                      a->timeout_nsec, a->flags, &a->first_signaled);
   }
   case MALIKM_NR_SYNCOBJ_QUERY: {
      struct drm_syncobj_timeline_array *a = (void *)b;
      if ((uint64_t)a->count_handles * 12 > len ||
          (a->count_handles && (a->handles > len - (uint64_t)a->count_handles * 4 ||
                                a->points > len - (uint64_t)a->count_handles * 8)))
         return -MK_EINVAL;
      const uint32_t *hs = (const uint32_t *)(b + a->handles);
      uint64_t *ps = (uint64_t *)(b + a->points);
      for (uint32_t i = 0; i < a->count_handles; i++) {
         struct ptw_so *o = ptw_so(hs[i]);
         if (!o)
            return -MK_EINVAL;
         ptw_refresh(o);
         ps[i] = (a->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) && o->npend ? o->pend[o->npend - 1].point
                                                                                 : o->done;
      }
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_TRANSFER: {
      struct drm_syncobj_transfer *a = (void *)b;
      struct ptw_so *src = ptw_so(a->src_handle), *dst = ptw_so(a->dst_handle);
      uint64_t seq;
      if (!src || !dst)
         return -MK_EINVAL;
      if (ptw_ready(src, a->src_point)) {
         seq = 0;
      } else if (ptw_submitted(src, a->src_point)) {
         seq = ptw_seq_of(src, a->src_point);
         if (src->dev != (unsigned)(wactive - wdevs)) {
            /* Kept in the other device's count: wait for it instead. */
            int r = ptw_wait_one(src, a->src_point, 0, 0, 1);
            if (r < 0)
               return r;
            seq = 0;
         }
      } else if (a->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) {
         int r = ptw_wait_one(src, a->src_point, 1, 0, 1);
         if (r < 0)
            return r;
         seq = 0;
      } else {
         return -MK_EINVAL;
      }
      return ptw_attach(dst, a->dst_point, seq);
   }
   case MALIKM_NR_SYNCOBJ_EXPORT_SEQ: {
      MALIKM_SYNCOBJ_SEQ *q = (void *)b;
      struct ptw_so *o = ptw_so(q->Handle);
      if (!o)
         return -MK_EINVAL;
      if (o->bin) {
         q->Seq = o->bin == 2 && !ptw_seq_done(o->dev, o->bseq) ? o->bseq : 0;
         return 0;
      }
      /* A timeline: its newest point's fence, as Linux exports point 0 of
       * one (Panthor's attach of a shared BO exports the VM's timeline
       * syncobj after every submit). None ever attached: no fence. */
      ptw_refresh(o);
      if (o->npend) {
         q->Seq = o->pend[o->npend - 1].seq;
         return 0;
      }
      if (o->done) {
         q->Seq = 0;
         return 0;
      }
      return -MK_EINVAL;   /* no fence to export, as on Linux */
   }
   case MALIKM_NR_SYNCOBJ_IMPORT_SEQ: {
      MALIKM_SYNCOBJ_SEQ *q = (void *)b;
      struct ptw_so *o = ptw_so(q->Handle);
      if (!o)
         return -MK_EINVAL;
      return ptw_attach(o, 0, q->Seq == MALIKM_SEQ_LATEST ? wseq : q->Seq);
   }
   default:
      return -MK_ENOSYS;
   }
}

/* IOCTL_MALIKM_MAP of offset 0, the LATEST_FLUSH_ID page: zeros. A flush ID
 * of 0 never lets a flush be skipped, and the KMD uses its own reading. */
static int
pt_wddm_map(MALIKM_MAP *m)
{
   if (m->Offset != MALIKM_MMAP_USER_MMIO || m->Size > 4096)
      return -MK_EINVAL;
   if (!ptw_flush_page) {
      ptw_flush_page = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (!ptw_flush_page)
         return -MK_ENOMEM;
   }
   m->Address = (uint64_t)(uintptr_t)ptw_flush_page;
   return 0;
}

/* ---- dma-buf sync files (Panthor's implicit sync) ----
 *
 * Panfrost's Panthor backend reconciles its explicit syncs with the
 * implicit sync of a shared BO (one it exported or imported): before a
 * submit it takes the BO's fences (drmPrimeHandleToFD, then
 * DMA_BUF_IOCTL_EXPORT_SYNC_FILE on that fd, imported into a syncobj the
 * submit waits on). After the submit it puts the submit's fence into the
 * BO (drmSyncobjExportSyncFile, then DMA_BUF_IOCTL_IMPORT_SYNC_FILE). A
 * CPU wait does EXPORT_SYNC_FILE and sync_wait() (poll) on the result.
 * Without these every batch touching a shared BO failed, and DWM's
 * primary, which d3d10umd marks shared, was never drawn (board,
 * 2026-12-16).
 *
 * Here a shared BO is a runtime allocation; dxgkrnl orders the work of
 * different devices on it. So the sync file EXPORT_SYNC_FILE gives is
 * "everything the BO's device submitted so far": its seq, in sync_seq like
 * drmSyncobjExportSyncFile's, waited for in queue order by a submit and by
 * the poll hook on the CPU. IMPORT_SYNC_FILE has nothing to add. */

#define MK_DMA_BUF_EXPORT_SYNC_FILE_NR 2
#define MK_DMA_BUF_IMPORT_SYNC_FILE_NR 3
struct mk_dma_buf_sync_file {
   uint32_t flags;
   int32_t fd;
};

static int
fake_shared_on(void)
{
   static int on = -1;
   if (on < 0) {
      const char *e = getenv("MALIKM_FAKE_SHARED");
      on = e && *e && *e != '0';
   }
   return on;
}

static int
prime_fd_new(unsigned dev)
{
   int p = placeholder_fd();

   if (p < 0)
      return -1;
   AcquireSRWLockExclusive(&sync_lock);
   if (p < SYNC_FDS) {
      prime_fds[p] = 1;
      prime_dev[p] = (uint8_t)dev;
      sync_seq[p] = 0;
   }
   ReleaseSRWLockExclusive(&sync_lock);
   return p;
}

/* poll() on sync files from EXPORT_SYNC_FILE (win32-compat/poll.h): ready
 * when their device's submissions up to the seq are done. Other fds are
 * not supported, as before. */
static int
malikm_poll(struct pollfd *fds, unsigned long nfds, int timeout)
{
   const ULONGLONG end = GetTickCount64() + (timeout > 0 ? (ULONGLONG)timeout : 0);

   for (unsigned long i = 0; i < nfds; i++) {
      int fd = fds[i].fd;
      if (fd < 0 || fd >= SYNC_FDS || prime_fds[fd]) {
         errno = ENOSYS;
         return -1;
      }
   }
   for (;;) {
      int ready = 0;
      wlock(__func__);
      for (unsigned long i = 0; i < nfds; i++) {
         int fd = fds[i].fd;
         uint64_t seq1;
         AcquireSRWLockShared(&sync_lock);
         seq1 = sync_seq[fd];
         ReleaseSRWLockShared(&sync_lock);
         /* Unknown (not WDDM, or a seq of 0): nothing to wait for. */
         fds[i].revents = 0;
         if (seq1 <= 1 || !wddm_on() || ptw_seq_done(sync_dev[fd], seq1 - 1)) {
            fds[i].revents = (short)(fds[i].events & (POLLIN | POLLOUT));
            if (!fds[i].revents)
               fds[i].revents = POLLIN;
            ready++;
         }
      }
      if (ready || timeout == 0 || (timeout > 0 && GetTickCount64() >= end)) {
         wunlock();
         return ready;
      }
      wunlock();
      Sleep(1);
   }
}

static int
dmabuf_ioctl(int fd, unsigned long request, void *arg)
{
   struct mk_dma_buf_sync_file *a = arg;
   unsigned nr = request & 0xff, dev = 0;
   uint64_t seq = 0;
   int known, sfd;

   AcquireSRWLockShared(&sync_lock);
   known = fd >= 0 && fd < SYNC_FDS && prime_fds[fd];
   if (known)
      dev = prime_dev[fd];
   ReleaseSRWLockShared(&sync_lock);
   if (!known || !a || (nr != MK_DMA_BUF_EXPORT_SYNC_FILE_NR && nr != MK_DMA_BUF_IMPORT_SYNC_FILE_NR)) {
      errno = ENOTTY;
      return -1;
   }
   if (fake_on()) {
      static volatile LONG said = 0;
      if (InterlockedIncrement(&said) <= 8)
         fprintf(stderr, "malikm-fake: dma-buf %s sync file on fd %d\n",
                 nr == MK_DMA_BUF_IMPORT_SYNC_FILE_NR ? "import" : "export", fd);
   }
   if (nr == MK_DMA_BUF_IMPORT_SYNC_FILE_NR)
      return 0;        /* the submit's fence: dxgkrnl orders who comes next */
   if (wddm_on() && dev < WDEV_MAX) {
      wlock(__func__);
      if (wdevs[dev].used) {
         struct wdev *was = wactive;
         wselect(&wdevs[dev]);
         seq = wseq;
         wselect(was);
      }
      wunlock();
   }
   sfd = placeholder_fd();
   if (sfd < 0)
      return -1;
   AcquireSRWLockExclusive(&sync_lock);
   if (sfd < SYNC_FDS) {
      prime_fds[sfd] = 0;
      sync_dev[sfd] = (uint8_t)dev;
      /* seq + 1, as drmSyncobjExportSyncFile files it; 0 (unknown) imports
       * as "everything so far". */
      sync_seq[sfd] = seq ? seq + 1 : 0;
   }
   ReleaseSRWLockExclusive(&sync_lock);
   malikm_poll_hook = malikm_poll;
   a->fd = sfd;
   return 0;
}
