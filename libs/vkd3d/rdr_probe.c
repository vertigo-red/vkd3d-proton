/* SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * GPU progress sampling for RDR.exe. A timeout does not imply device loss,
 * so NV device-loss checkpoints cannot be read in this case.
 */

#define VKD3D_DBG_CHANNEL VKD3D_DBG_CHANNEL_API
#include "vkd3d_private.h"

#define RDR_QUERY_COUNT 512
#define RDR_MAX_POOLS 8
#define RDR_FOCUS_RADIUS 80
#define RDR_MAX_DRAWS 8192
#define RDR_REFERENCE_MIN_DRAWS 1024

struct rdr_marker
{
    enum vkd3d_rdr_marker kind;
    unsigned int draw, x, y, z;
    uint64_t vs, ps, cs;
};

struct rdr_draw
{
    struct rdr_marker marker;
    int base;
    unsigned int first_instance, width, height, colors, depth, indirect, stride;
    uint64_t offset, size;
    uint64_t ib, vb, vb_offset, vb_size, vb_stride;
};

/* Owned by the DIRECT fence worker. The handles are just numbers for
 * comparison. Never retain or dereference a previous recording's objects. */
struct vkd3d_rdr_reference
{
    uint64_t target;
    unsigned int count;
    struct rdr_draw draws[RDR_MAX_DRAWS];
};

/* A recording outlives the D3D12 list object. Keep it with the allocator
 * and read it only while the matching fence still owns an allocator ref. */
struct vkd3d_rdr_probe
{
    struct vkd3d_rdr_probe *next;
    VkQueryPool pool;
    uint32_t submissions;
    unsigned int step, count, draws, skipped, focus;
    bool all;
    bool geometry, in_geometry;
    unsigned int geometry_index;
    unsigned int query_count;
    size_t marker_capacity;
    unsigned int detail_count;
    size_t detail_capacity;
    struct rdr_draw *details;
    struct rdr_marker *markers;
    struct vkd3d_rdr_usage *usage;
};

const struct vkd3d_rdr_usage *vkd3d_rdr_probe_usage(const struct vkd3d_rdr_probe *probe)
{
    return probe ? probe->usage : NULL;
}

bool vkd3d_rdr_probe_enabled(const struct d3d12_device *device)
{
    char name[VKD3D_PATH_MAX], mode[32] = {0};

    if (!vkd3d_get_env_var("VKD3D_RDR_MODE", mode, sizeof(mode)))
        return false;

    mode[sizeof(mode) - 1] = '\0';
    return !strcmp(mode, "probe") && !device->workarounds.tiler_suspend_resume &&
            device->device_info.vulkan_1_2_features.hostQueryReset &&
            strstr(device->device_info.properties2.properties.deviceName, "MX250") &&
            vkd3d_get_program_name(name) && !ascii_strcasecmp(name, "RDR.exe");
}

bool vkd3d_rdr_probe_focused(const struct vkd3d_rdr_probe *probe)
{
    return probe && (probe->focus || probe->all) && probe->step;
}

static bool rdr_in_focus(const struct vkd3d_rdr_probe *probe, unsigned int draw)
{
    if (probe->all)
        return draw <= RDR_MAX_DRAWS && (draw == 1 || !(draw % probe->step));
    return probe->focus && (uint64_t)draw + RDR_FOCUS_RADIUS >= probe->focus &&
            draw < probe->focus + RDR_FOCUS_RADIUS;
}

void vkd3d_rdr_probe_reset(struct d3d12_command_allocator *allocator, bool destroy)
{
    const struct vkd3d_vk_device_procs *vk_procs = &allocator->device->vk_procs;
    struct vkd3d_rdr_probe *probe, *next;

    for (probe = allocator->rdr_probes; probe; probe = next)
    {
        next = probe->next;
        if (destroy)
        {
            VK_CALL(vkDestroyQueryPool(allocator->device->vk_device, probe->pool, NULL));
            vkd3d_free(probe->usage);
            vkd3d_free(probe->details);
            vkd3d_free(probe->markers);
            vkd3d_free(probe);
        }
        else
            probe->count = 0;
    }
    if (destroy)
        allocator->rdr_probes = NULL;
}

void vkd3d_rdr_probe_begin(struct d3d12_command_list *list)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    struct d3d12_command_allocator *allocator = list->allocator;
    VkQueryPoolCreateInfo info = {0};
    struct vkd3d_rdr_probe *probe;
    unsigned int used = 0;
    char step[16] = {0}, focus[16] = {0}, pace[32] = {0}, *end;
    unsigned long center;
    VkResult vr;

    for (probe = allocator->rdr_probes; probe && probe->count; probe = probe->next)
        used++;

    if (!probe)
    {
        if (used == RDR_MAX_POOLS || !(probe = vkd3d_calloc(1, sizeof(*probe))))
            return;

        if (vkd3d_get_env_var("VKD3D_RDR_FOCUS", focus, sizeof(focus)))
        {
            focus[sizeof(focus) - 1] = '\0';
            probe->all = !strcmp(focus, "all");
            center = strtoul(focus, &end, 10);
            if (focus[0] >= '1' && focus[0] <= '9' && !*end && center <= RDR_MAX_DRAWS)
                probe->focus = center;
        }
        probe->step = probe->all ? 1 : 32;
        if (vkd3d_get_env_var("VKD3D_RDR_STEP", step, sizeof(step)))
        {
            step[sizeof(step) - 1] = '\0';
            probe->step = strtoul(step, NULL, 10);
        }

        if (vkd3d_get_env_var("VKD3D_RDR_PACE", pace, sizeof(pace)))
        {
            pace[sizeof(pace) - 1] = '\0';
            if (!strcmp(pace, "geometry"))
            {
                /* Do not collect per-draw details or periodic timestamps. */
                probe->geometry = true;
                probe->all = false;
                probe->focus = probe->step = 0;
            }
        }

        /* Reserve room for dispatches and the boundaries even when the
         * drawing portion exhausts its budget. Grow CPU storage on demand. */
        probe->query_count = RDR_QUERY_COUNT;
        if (probe->all && probe->step)
            probe->query_count += 2 * (RDR_MAX_DRAWS / probe->step + (probe->step != 1));
        if (!vkd3d_array_reserve((void **)&probe->markers, &probe->marker_capacity,
                RDR_QUERY_COUNT, sizeof(*probe->markers)))
        {
            vkd3d_free(probe);
            return;
        }
        info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = probe->query_count;
        if ((vr = VK_CALL(vkCreateQueryPool(list->device->vk_device, &info, NULL, &probe->pool))) != VK_SUCCESS)
        {
            WARN("RDRQ cannot create probe pool vr=%d.\n", vr);
            allocator->rdr_probe_enabled = false;
            vkd3d_free(probe->markers);
            vkd3d_free(probe);
            return;
        }
        probe->next = allocator->rdr_probes;
        allocator->rdr_probes = probe;
    }

    /* The host reset makes every query unavailable even if the GPU never
     * reaches this list. The recorded reset also covers a replay of the list. */
    VK_CALL(vkResetQueryPool(list->device->vk_device, probe->pool, 0, probe->query_count));
    VK_CALL(vkCmdResetQueryPool(list->cmd.vk_command_buffer, probe->pool, 0, probe->query_count));
    probe->draws = probe->skipped = probe->detail_count = 0;
    probe->in_geometry = false;
    probe->geometry_index = 0;
    probe->submissions = 0;
    list->rdr_graphics_tables = 0;
    if (list->device->rdr_guard)
        vkd3d_rdr_usage_reset(&probe->usage);
    list->rdr_probe = probe;
    vkd3d_rdr_mark(list, VKD3D_RDR_BEGIN, 0, 0, 0);
}

void vkd3d_rdr_probe_submitted(struct vkd3d_rdr_probe *probe)
{
    vkd3d_atomic_uint32_increment(&probe->submissions, vkd3d_memory_order_relaxed);
}

void vkd3d_rdr_probe_completed(struct vkd3d_rdr_reference **reference,
        struct vkd3d_rdr_probe *probe, uint64_t target)
{
    if (!probe->all || probe->draws < RDR_REFERENCE_MIN_DRAWS ||
            probe->detail_count != probe->draws ||
            vkd3d_atomic_uint32_load_explicit(&probe->submissions, vkd3d_memory_order_relaxed) != 1)
        return;
    if (!*reference && !(*reference = vkd3d_calloc(1, sizeof(**reference))))
        return;
    (*reference)->target = target;
    (*reference)->count = probe->detail_count;
    memcpy((*reference)->draws, probe->details, probe->detail_count * sizeof(*probe->details));
}

static void rdr_fill_marker(const struct d3d12_command_list *list, struct rdr_marker *m,
        enum vkd3d_rdr_marker kind, unsigned int draw, unsigned int x, unsigned int y, unsigned int z)
{
    const struct d3d12_pipeline_state *state = list->state;
    unsigned int i;

    memset(m, 0, sizeof(*m));
    m->kind = kind;
    m->draw = draw;
    m->x = x;
    m->y = y;
    m->z = z;
    if (state && kind != VKD3D_RDR_BEGIN && kind != VKD3D_RDR_END)
    {
        if (state->pipeline_type == VKD3D_PIPELINE_TYPE_COMPUTE)
            m->cs = state->compute.code.meta.hash;
        else if (state->pipeline_type == VKD3D_PIPELINE_TYPE_GRAPHICS)
        {
            for (i = 0; i < state->graphics.stage_count; i++)
            {
                if (state->graphics.stages[i].stage == VK_SHADER_STAGE_VERTEX_BIT)
                    m->vs = state->graphics.code[i].meta.hash;
                if (state->graphics.stages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
                    m->ps = state->graphics.code[i].meta.hash;
            }
        }
    }
}

static void rdr_write_marker(const struct d3d12_command_list *list, const struct rdr_marker *m)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    struct vkd3d_rdr_probe *probe = list->rdr_probe;

    /* A timestamp in a multiview pass can consume multiple queries.
     * Always reserve a final slot for the end of the command list. */
    if (m->kind != VKD3D_RDR_BEGIN && m->kind != VKD3D_RDR_END &&
            (probe->count >= probe->query_count - 1 ||
            ((list->rendering_info.state_flags & VKD3D_RENDERING_ACTIVE) && list->rendering_info.info.viewMask) ||
            !vkd3d_array_reserve((void **)&probe->markers, &probe->marker_capacity,
            probe->count + 2, sizeof(*probe->markers))))
    {
        probe->skipped++;
        return;
    }

    probe->markers[probe->count] = *m;
    VK_CALL(vkCmdWriteTimestamp2(list->cmd.vk_command_buffer,
            m->kind == VKD3D_RDR_BEGIN ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            probe->pool, probe->count));
    probe->count++;
}

void vkd3d_rdr_before_draw(struct d3d12_command_list *list, enum vkd3d_rdr_marker kind,
        unsigned int count, unsigned int instances, unsigned int first, int base, unsigned int first_instance)
{
    struct vkd3d_rdr_probe *probe = list->rdr_probe;
    unsigned int draw = probe->draws + 1;
    struct rdr_marker marker;
    struct rdr_draw *d;

    if (probe->usage)
        vkd3d_rdr_usage_draw(probe->usage, list);
    if (!vkd3d_rdr_probe_focused(probe))
        return;

    rdr_fill_marker(list, &marker, kind, draw, count, instances, first);
    if (rdr_in_focus(probe, draw))
        rdr_write_marker(list, &marker);

    /* The same pass may move outside the window. Keep CPU metadata even
     * between sparse timestamps, without mapping any game buffers. */
    if (draw > RDR_MAX_DRAWS || probe->detail_count != probe->draws ||
            !vkd3d_array_reserve((void **)&probe->details, &probe->detail_capacity, draw, sizeof(*probe->details)))
        return;
    d = &probe->details[probe->detail_count++];
    memset(d, 0, sizeof(*d));
    d->marker = marker;
    d->base = base;
    d->first_instance = first_instance;
    d->width = list->rendering_info.info.renderArea.extent.width;
    d->height = list->rendering_info.info.renderArea.extent.height;
    d->colors = list->rendering_info.info.colorAttachmentCount;
    d->depth = !!list->rendering_info.info.pDepthAttachment;
    d->indirect = list->predication.fallback_enabled;
    if (probe->all && list->dynamic_state.vertex_buffers[0])
    {
        d->vb = (uint64_t)list->dynamic_state.vertex_buffers[0];
        d->vb_offset = list->dynamic_state.vertex_offsets[0];
        d->vb_size = list->dynamic_state.vertex_sizes[0];
        d->vb_stride = list->dynamic_state.vertex_strides[0];
    }
    if (kind == VKD3D_RDR_BEFORE_INDEXED && list->index_buffer.buffer)
    {
        d->ib = (uint64_t)list->index_buffer.buffer;
        d->offset = list->index_buffer.offset;
        d->size = list->index_buffer.size;
        if (list->index_buffer.vk_type == VK_INDEX_TYPE_UINT16)
            d->stride = 2;
        else if (list->index_buffer.vk_type == VK_INDEX_TYPE_UINT32)
            d->stride = 4;
    }
}

/* Use the first operation outside each matching group as a conservative
 * boundary. A later group invalidates the previous candidate even if this
 * list ends before we can record another timestamp. Slot zero is BEGIN. */
static bool rdr_geometry_boundary(const struct d3d12_command_list *list, enum vkd3d_rdr_marker kind)
{
    struct vkd3d_rdr_probe *probe = list->rdr_probe;

    if (kind == VKD3D_RDR_DRAW || kind == VKD3D_RDR_INDEXED)
    {
        probe->draws++;
        if (list->rendering_info.info.renderArea.extent.width == 1920 &&
                list->rendering_info.info.renderArea.extent.height == 1080 &&
                list->rendering_info.info.colorAttachmentCount == 3 && list->rendering_info.info.pDepthAttachment)
        {
            probe->in_geometry = true;
            probe->geometry_index = 0;
            return false;
        }
    }

    if (!probe->in_geometry)
        return false;
    probe->in_geometry = false;
    probe->geometry_index = probe->count;
    return true;
}

/* Called with the recording pinned by the worker. Never wait on a query
 * or let a timestamp substitute for actual fence completion. */
bool vkd3d_rdr_probe_geometry_ready(const struct d3d12_device *device,
        const struct vkd3d_rdr_probe *probe, unsigned int *draw)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    unsigned int index = probe->geometry_index;
    uint64_t data[2] = {0};
    VkResult vr;

    if (!index || index + 1 >= probe->count || probe->skipped || probe->draws < RDR_REFERENCE_MIN_DRAWS ||
            probe->markers[probe->count - 1].kind != VKD3D_RDR_END ||
            vkd3d_atomic_uint32_load_explicit(&probe->submissions, vkd3d_memory_order_relaxed) != 1)
        return false;

    *draw = probe->markers[index].draw;
    vr = VK_CALL(vkGetQueryPoolResults(device->vk_device, probe->pool, index, 1, sizeof(data), data, sizeof(data),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT));
    return vr == VK_SUCCESS && data[1] &&
            vkd3d_atomic_uint32_load_explicit(&probe->submissions, vkd3d_memory_order_relaxed) == 1;
}

void vkd3d_rdr_mark(struct d3d12_command_list *list, enum vkd3d_rdr_marker kind,
        unsigned int x, unsigned int y, unsigned int z)
{
    struct vkd3d_rdr_probe *probe = list->rdr_probe;
    struct rdr_marker marker;

    if (probe->geometry && kind != VKD3D_RDR_BEGIN && kind != VKD3D_RDR_END)
    {
        if (!rdr_geometry_boundary(list, kind))
            return;
    }
    else if (kind != VKD3D_RDR_BEGIN && kind != VKD3D_RDR_END)
    {
        if (!probe->step)
            return;
        if (kind == VKD3D_RDR_DRAW || kind == VKD3D_RDR_INDEXED)
        {
            probe->draws++;
            if (probe->all && probe->draws > RDR_MAX_DRAWS)
            {
                if (!(probe->draws % probe->step))
                    probe->skipped += 2;
                return;
            }
            if (probe->draws != 1 && probe->draws % probe->step && !rdr_in_focus(probe, probe->draws))
                return;
        }
    }
    rdr_fill_marker(list, &marker, kind, probe->draws, x, y, z);
    rdr_write_marker(list, &marker);
}

static void rdr_compare_draw(const struct rdr_draw *d, const struct vkd3d_rdr_reference *ref)
{
    unsigned int pair = 0, args = 0, bindings = 0, match = 0, i;
    const struct rdr_draw *other;

    if (!d->marker.vs && !d->marker.ps)
        return;
    for (i = 0; i < ref->count; i++)
    {
        other = &ref->draws[i];
        if (d->marker.vs != other->marker.vs || d->marker.ps != other->marker.ps)
            continue;
        pair++;
        if (d->marker.kind != other->marker.kind || d->marker.x != other->marker.x ||
                d->marker.y != other->marker.y || d->marker.z != other->marker.z ||
                d->base != other->base || d->first_instance != other->first_instance ||
                d->indirect != other->indirect || d->width != other->width || d->height != other->height ||
                d->colors != other->colors || d->depth != other->depth)
            continue;
        args++;
        /* Missing buffers cannot establish a geometry match. Even equal
         * handles and ranges say nothing about the contents at draw time. */
        if (!d->vb || d->vb != other->vb || d->vb_offset != other->vb_offset ||
                d->vb_size != other->vb_size || d->vb_stride != other->vb_stride)
            continue;
        if (d->marker.kind == VKD3D_RDR_BEFORE_INDEXED && (!d->ib || !d->stride ||
                d->ib != other->ib || d->offset != other->offset ||
                d->size != other->size || d->stride != other->stride))
            continue;
        if (!bindings)
            match = other->marker.draw;
        bindings++;
    }

    ERR("RDRQ compare draw=%u ref_target=%"PRIu64" pair=%u args_area=%u bindings=%u first_match=%u"
            " vb0_offset=%"PRIu64" vb0_size=%"PRIu64" vb0_stride=%"PRIu64".\n",
            d->marker.draw, ref->target, pair, args, bindings, match, d->vb_offset, d->vb_size, d->vb_stride);
}

static void rdr_dump_draws(const struct vkd3d_rdr_probe *probe, unsigned int prefix,
        const struct vkd3d_rdr_reference *ref)
{
    const struct rdr_marker *m;
    const struct rdr_draw *d;
    unsigned int first, last, i;

    if (!prefix || prefix == probe->count || !probe->detail_count)
        return;
    if (probe->all)
        INFO("RDRQ reference target=%"PRIu64" draws=%u.\n",
                ref ? ref->target : (uint64_t)0, ref ? ref->count : 0u);
    first = probe->markers[prefix - 1].draw;
    first = first > 2 ? first - 2 : 1;
    last = probe->markers[prefix].draw;
    for (i = first; i <= probe->detail_count && i - first < 64 && i <= (uint64_t)last + 2; i++)
    {
        d = &probe->details[i - 1];
        m = &d->marker;
        ERR("RDRQ recorded draw=%u indexed=%u args=%u,%u,%u base=%d first_instance=%u predicated_indirect=%u"
                " area=%ux%u colors=%u depth=%u ib_offset=%"PRIu64" ib_size=%"PRIu64" stride=%u"
                " ib_required=%"PRIu64" vs=%016"PRIx64" ps=%016"PRIx64".\n", m->draw,
                (unsigned int)(m->kind == VKD3D_RDR_BEFORE_INDEXED), m->x, m->y, m->z, d->base,
                d->first_instance, d->indirect, d->width, d->height, d->colors, d->depth,
                d->offset, d->size, d->stride, ((uint64_t)m->z + m->x) * d->stride, m->vs, m->ps);
        if (probe->all && ref)
            rdr_compare_draw(d, ref);
    }
}

void vkd3d_rdr_probe_sample(const struct d3d12_device *device, struct vkd3d_rdr_probe *probe,
        uint64_t target, bool stalled, const struct vkd3d_rdr_reference *ref)
{
    static const char *const labels[] = {"begin", "draw", "indexed", "dispatch", "indirect", "end",
            "before-draw", "before-indexed"};
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    uint64_t (*data)[2];
    unsigned int i, ready = 0, prefix = 0;
    const struct rdr_marker *m;
    VkResult vr;

    /* On replay the previous execution might still be visible if the new
     * GPU-side reset never executes. Do not attribute stale progress. */
    if (vkd3d_atomic_uint32_load_explicit(&probe->submissions, vkd3d_memory_order_relaxed) != 1)
    {
        if (stalled)
            WARN("RDRQ probe target=%"PRIu64" replay, ignoring query results.\n", target);
        return;
    }

    if (!probe->count || !(data = vkd3d_calloc(probe->count, sizeof(*data))))
    {
        ERR("RDRQ probe target=%"PRIu64" no query result storage.\n", target);
        return;
    }
    /* Never wait for unavailable queries. The driver can report VK_NOT_READY
     * while still returning valid availability bits for individual markers. */
    vr = VK_CALL(vkGetQueryPoolResults(device->vk_device, probe->pool, 0, probe->count,
            probe->count * sizeof(*data), data, sizeof(*data),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT));
    if (vr != VK_SUCCESS && vr != VK_NOT_READY)
    {
        ERR("RDRQ probe target=%"PRIu64" read failed vr=%d.\n", target, vr);
        vkd3d_free(data);
        return;
    }

    for (i = 0; i < probe->count; i++)
    {
        if (data[i][1])
        {
            ready++;
            if (i == prefix)
                prefix++;
        }
    }

    INFO("RDRQ probe target=%"PRIu64" stalled=%u step=%u ready=%u/%u prefix=%u skipped=%u vr=%d"
            " focus=%u details=%u all=%u.\n", target, (unsigned int)stalled, probe->step, ready,
            probe->count, prefix, probe->skipped, vr, probe->focus, probe->detail_count, (unsigned int)probe->all);
    if (!stalled)
    {
        vkd3d_free(data);
        return;
    }

    for (i = 0; i < probe->count; i++)
    {
        if (i && i + 1 != probe->count && (i + 4 < prefix || i > prefix + 4) &&
                !!data[i][1] == !!data[i - 1][1])
            continue;
        m = &probe->markers[i];
        ERR("RDRQ marker=%u ready=%u kind=%s draw=%u args=%u,%u,%u vs=%016"PRIx64
                " ps=%016"PRIx64" cs=%016"PRIx64".\n", i, (unsigned int)!!data[i][1],
                labels[m->kind], m->draw, m->x, m->y, m->z, m->vs, m->ps, m->cs);
    }
    vkd3d_free(data);
    rdr_dump_draws(probe, prefix, ref);
    vkd3d_dbg_flush();
}
