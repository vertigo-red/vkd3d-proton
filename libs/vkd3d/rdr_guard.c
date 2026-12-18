/* SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Opt-in RDR.exe / Pascal experiment. Check CPU descriptor destinations
 * against the finite graphics tables of submitted work. A declaration is
 * an upper bound on the slots a draw may read, not a shader access trace.
 */
#define VKD3D_DBG_CHANNEL VKD3D_DBG_CHANNEL_API
#include "vkd3d_private.h"

#define RDR_GUARD_FLIGHTS 8
#define RDR_GUARD_HEAPS 4
#define RDR_GUARD_MAX_RANGE 4096u
#define RDR_GUARD_WORDS (2 * (1048576u + 4096u) / 64u)
#define RDR_GUARD_TIMEOUT_NS 250000000ull

/* Each map is private to the recording until submission. The allocator
 * retains the heaps. Numeric heap identities are never dereferenced. */
struct rdr_heap_map
{
    uintptr_t key;
    unsigned int base, count;
};

struct vkd3d_rdr_usage
{
    unsigned int draws, ranges, skipped, heaps, words;
    struct rdr_heap_map map[RDR_GUARD_HEAPS];
    uint64_t bits[RDR_GUARD_WORDS];
};

struct rdr_ticket
{
    VkSemaphore semaphore;
    uint64_t target;
    unsigned int slot;
};

struct rdr_flight
{
    struct rdr_ticket ticket;
    struct vkd3d_rdr_usage usage;
};

struct rdr_stats
{
    uint64_t submitted, tracked, missing, dropped, draws, ranges, skipped;
    uint64_t writes, active, matches, retired, waits, completed, errors, wait_us;
    bool disabled;
};

struct vkd3d_rdr_guard
{
    pthread_mutex_t lock;
    struct rdr_stats stats;
    struct rdr_flight flight[RDR_GUARD_FLIGHTS];
};

void vkd3d_rdr_guard_init(struct d3d12_device *device)
{
    struct vkd3d_rdr_guard *guard;
    char value[32] = {0};

    if (!vkd3d_get_env_var("VKD3D_RDR_GUARD", value, sizeof(value)) ||
            value[0] != '1' || value[1] || !vkd3d_rdr_probe_enabled(device))
        return;

    if (!d3d12_device_uses_descriptor_buffers(device) || d3d12_device_use_descriptor_heap(device) ||
            d3d12_device_use_embedded_mutable_descriptors(device) ||
            device->device_info.mutable_descriptor_features.mutableDescriptorType)
    {
        ERR("RDRQ guard unsupported descriptor path. Disabled.\n");
        return;
    }
    if (!(guard = vkd3d_calloc(1, sizeof(*guard))) || pthread_mutex_init(&guard->lock, NULL))
    {
        vkd3d_free(guard);
        ERR("RDRQ guard init failed. Disabled.\n");
        return;
    }
    device->rdr_guard = guard;
    INFO("RDRQ guard enabled graphics tables, descriptor buffers, timeout_ms=250.\n");
}

void vkd3d_rdr_guard_report(struct vkd3d_rdr_guard *guard, const char *reason)
{
    struct rdr_stats s;
    if (!guard)
        return;

    pthread_mutex_lock(&guard->lock);
    s = guard->stats;
    pthread_mutex_unlock(&guard->lock);
    INFO("RDRQ guard stats reason=%s submitted=%"PRIu64" tracked=%"PRIu64" missing=%"PRIu64
            " dropped=%"PRIu64" draws=%"PRIu64" ranges=%"PRIu64" skipped=%"PRIu64
            " writes=%"PRIu64" active=%"PRIu64" matches=%"PRIu64" retired=%"PRIu64" waits=%"PRIu64
            " completed=%"PRIu64" errors=%"PRIu64" wait_us=%"PRIu64" disabled=%u.\n",
            reason, s.submitted, s.tracked, s.missing, s.dropped, s.draws, s.ranges, s.skipped,
            s.writes, s.active, s.matches, s.retired, s.waits, s.completed, s.errors, s.wait_us, (unsigned int)s.disabled);
}

void vkd3d_rdr_guard_destroy(struct vkd3d_rdr_guard *guard)
{
    if (!guard)
        return;
    vkd3d_rdr_guard_report(guard, "exit");
    pthread_mutex_destroy(&guard->lock);
    vkd3d_free(guard);
}

void vkd3d_rdr_usage_reset(struct vkd3d_rdr_usage **usage)
{
    if (!*usage)
        *usage = vkd3d_calloc(1, sizeof(**usage));
    else
        memset(*usage, 0, offsetof(struct vkd3d_rdr_usage, bits) + (*usage)->words * sizeof(uint64_t));
}

static uint64_t rdr_word_mask(unsigned int offset, unsigned int last)
{
    unsigned int end = min(last - offset, 63u - (offset & 63u));
    return (UINT64_MAX >> (63u - end)) << (offset & 63u);
}

static bool rdr_mark_range(struct vkd3d_rdr_usage *usage, uintptr_t key, unsigned int size,
        uint64_t first, unsigned int count)
{
    unsigned int i, words, offset, last;
    struct rdr_heap_map *map;

    if (!key || !count || count > RDR_GUARD_MAX_RANGE || first >= size || count > size - first)
        return false;
    for (i = 0; i < usage->heaps; i++)
        if (usage->map[i].key == key)
            break;
    if (i == usage->heaps)
    {
        words = size / 64u + !!(size & 63u);
        if (i == RDR_GUARD_HEAPS || words > RDR_GUARD_WORDS - usage->words)
            return false;
        map = &usage->map[usage->heaps++];
        map->key = key;
        map->base = usage->words;
        map->count = size;
        usage->words += words;
    }
    map = &usage->map[i];
    if (map->count != size)
        return false;
    offset = (unsigned int)first;
    last = offset + count - 1;
    for (; offset <= last; offset = (offset | 63u) + 1)
        usage->bits[map->base + offset / 64u] |= rdr_word_mask(offset, last);
    return true;
}

void vkd3d_rdr_usage_draw(struct vkd3d_rdr_usage *usage, const struct d3d12_command_list *list)
{
    const struct vkd3d_pipeline_bindings *bindings = &list->graphics_bindings;
    const struct d3d12_root_signature *root = bindings->root_signature;
    const struct vkd3d_shader_descriptor_table *table;
    const struct vkd3d_shader_resource_binding *b;
    const struct d3d12_descriptor_heap *heap;
    unsigned int i, index;
    uint64_t mask, first;

    usage->draws++;
    if (!root)
        return;
    mask = root->descriptor_table_mask & list->rdr_graphics_tables;
    while (mask)
    {
        index = vkd3d_bitmask_iter64(&mask);
        table = &root->parameters[index].descriptor_table;
        for (i = 0; i < table->binding_count; i++)
        {
            b = &table->first_binding[i];
            /* Buffer, image and auxiliary bindings can describe the same range. */
            if (i && b[-1].descriptor_offset == b->descriptor_offset && b[-1].register_count == b->register_count)
                continue;
            heap = b->type == VKD3D_SHADER_DESCRIPTOR_TYPE_SAMPLER ?
                    list->descriptor_heap.buffers.sampler.heap : list->descriptor_heap.buffers.resource.heap;
            first = (uint64_t)bindings->descriptor_tables[index] + b->descriptor_offset;
            if (heap && rdr_mark_range(usage, (uintptr_t)heap, heap->desc.NumDescriptors, first, b->register_count))
                usage->ranges++;
            else
                usage->skipped++;
        }
    }
}

/* The submit thread publishes after vkQueueSubmit2 succeeds and before the
 * next Present handoff. Copy just the used words, never the probe pointer. */
void vkd3d_rdr_guard_publish(struct vkd3d_rdr_guard *guard, const struct vkd3d_rdr_usage *usage,
        VkSemaphore semaphore, uint64_t target)
{
    struct rdr_stats *s = &guard->stats;
    struct rdr_flight *f;
    unsigned int i;
    bool report;

    pthread_mutex_lock(&guard->lock);
    if (!usage)
        s->missing++;
    else
    {
        s->draws += usage->draws;
        s->ranges += usage->ranges;
        s->skipped += usage->skipped;
        if (usage->ranges && !s->disabled)
        {
            for (i = 0; i < RDR_GUARD_FLIGHTS; i++)
                if (!guard->flight[i].ticket.target)
                    break;
            if (i == RDR_GUARD_FLIGHTS || !semaphore || !target)
                s->dropped++;
            else
            {
                f = &guard->flight[i];
                f->ticket.semaphore = semaphore;
                f->ticket.target = target;
                memcpy(&f->usage, usage, offsetof(struct vkd3d_rdr_usage, bits) + usage->words * sizeof(uint64_t));
                s->tracked++;
            }
        }
    }
    s->submitted++;
    report = s->submitted == 1 || !(s->submitted % 120);
    pthread_mutex_unlock(&guard->lock);
    if (report)
        vkd3d_rdr_guard_report(guard, "submit");
}

void vkd3d_rdr_guard_retire(struct vkd3d_rdr_guard *guard, VkSemaphore semaphore, uint64_t completed)
{
    unsigned int i;

    pthread_mutex_lock(&guard->lock);
    for (i = 0; i < RDR_GUARD_FLIGHTS; i++)
    {
        struct rdr_ticket *t = &guard->flight[i].ticket;
        if (t->semaphore == semaphore && t->target <= completed)
            t->target = 0;
    }
    pthread_mutex_unlock(&guard->lock);
}

static bool rdr_intersects(const struct vkd3d_rdr_usage *usage, uintptr_t key, unsigned int offset,
        unsigned int count, unsigned int *slot)
{
    const struct rdr_heap_map *map;
    unsigned int i, last;
    uint64_t bits;
    for (i = 0; i < usage->heaps; i++)
    {
        map = &usage->map[i];
        if (map->key != key || offset >= map->count || !count)
            continue;
        last = offset + min(count, map->count - offset) - 1;
        for (; offset <= last; offset = (offset | 63u) + 1)
        {
            bits = usage->bits[map->base + offset / 64u] & rdr_word_mask(offset, last);
            if (bits)
            {
                *slot = (offset & ~63u) + vkd3d_bitmask_iter64(&bits);
                return true;
            }
        }
        break;
    }
    return false;
}

/* Never hold the diagnostics lock across a driver call. The physical queue
 * timelines live as long as the device. Match the highest target per queue. */
void vkd3d_rdr_guard_write(struct d3d12_device *device, vkd3d_cpu_descriptor_va_t dst,
        unsigned int count, const char *kind)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    struct vkd3d_rdr_guard *guard = device->rdr_guard;
    struct rdr_ticket tickets[RDR_GUARD_FLIGHTS];
    struct rdr_stats *s = &guard->stats;
    struct d3d12_desc_split d;
    unsigned int i, j, slot, n = 0;
    bool active = false;
    uint64_t before, start, elapsed, ordinal;
    VkSemaphoreWaitInfo wait = {0};
    VkResult vr;

    if (!dst || !count)
        return;
    d = d3d12_desc_decode_va(dst);
    if (!(d.heap->desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
        return;

    pthread_mutex_lock(&guard->lock);
    s->writes++;
    for (i = 0; !s->disabled && i < RDR_GUARD_FLIGHTS; i++)
    {
        const struct rdr_flight *f = &guard->flight[i];
        if (!f->ticket.target)
            continue;
        active = true;
        if (!rdr_intersects(&f->usage, (uintptr_t)d.heap, d.offset, count, &slot))
            continue;
        for (j = 0; j < n; j++)
            if (tickets[j].semaphore == f->ticket.semaphore)
                break;
        if (j == n || tickets[j].target < f->ticket.target)
        {
            tickets[j] = f->ticket;
            tickets[j].slot = slot;
            if (j == n)
                n++;
        }
    }
    s->active += active;
    s->matches += n;
    pthread_mutex_unlock(&guard->lock);

    wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    wait.semaphoreCount = 1;
    for (i = 0; i < n; i++)
    {
        struct rdr_ticket *t = &tickets[i];
        before = 0;
        vr = VK_CALL(vkGetSemaphoreCounterValue(device->vk_device, t->semaphore, &before));
        if (vr == VK_SUCCESS && before >= t->target)
        {
            vkd3d_rdr_guard_retire(guard, t->semaphore, before);
            pthread_mutex_lock(&guard->lock);
            s->retired++;
            pthread_mutex_unlock(&guard->lock);
            continue;
        }

        elapsed = ordinal = 0;
        if (vr == VK_SUCCESS)
        {
            pthread_mutex_lock(&guard->lock);
            if (!s->disabled)
                ordinal = ++s->waits;
            pthread_mutex_unlock(&guard->lock);
            if (!ordinal)
                return;
            wait.pSemaphores = &t->semaphore;
            wait.pValues = &t->target;
            start = vkd3d_get_current_time_ns();
            vr = VK_CALL(vkWaitSemaphores(device->vk_device, &wait, RDR_GUARD_TIMEOUT_NS));
            elapsed = (vkd3d_get_current_time_ns() - start) / 1000;
        }

        pthread_mutex_lock(&guard->lock);
        s->wait_us += elapsed;
        if (vr == VK_SUCCESS)
            s->completed++;
        else
        {
            s->errors++;
            s->disabled = true;
        }
        pthread_mutex_unlock(&guard->lock);
        if (ordinal <= 8 || !(ordinal % 120) || vr != VK_SUCCESS)
            INFO("RDRQ guard kind=%s heap_type=%u slot=%u dst=%u count=%u before=%"PRIu64
                    " target=%"PRIu64" wait=%"PRIu64" us=%"PRIu64" vr=%d.\n", kind,
                    (unsigned int)d.heap->desc.Type, t->slot, d.offset, count, before, t->target, ordinal, elapsed, vr);
        if (vr != VK_SUCCESS)
        {
            /* Stop the experiment. No fake signals, no change to the fence
             * worker, no indefinite wait on a game thread. */
            ERR("RDRQ guard disabled after query or wait error vr=%d. Continuing without protection.\n", vr);
            vkd3d_rdr_guard_report(guard, "error");
            vkd3d_dbg_flush();
            return;
        }
        vkd3d_rdr_guard_retire(guard, t->semaphore, t->target);
    }
}
