/* SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * GPU progress sampling for RDR.exe. A timeout does not imply device loss,
 * so NV device-loss checkpoints cannot be read in this case.
 */

#define VKD3D_DBG_CHANNEL VKD3D_DBG_CHANNEL_API
#include "vkd3d_private.h"

#define RDR_QUERY_COUNT 512
#define RDR_MAX_POOLS 8

struct rdr_marker
{
    enum vkd3d_rdr_marker kind;
    unsigned int draw, x, y, z;
    uint64_t vs, ps, cs;
};

/* A recording outlives the D3D12 list object. Keep it with the allocator
 * and read it only while the matching fence still owns an allocator ref. */
struct vkd3d_rdr_probe
{
    struct vkd3d_rdr_probe *next;
    VkQueryPool pool;
    uint32_t submissions;
    unsigned int step, count, draws, skipped;
    struct rdr_marker markers[RDR_QUERY_COUNT];
};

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
    char step[16] = {0};
    VkResult vr;

    for (probe = allocator->rdr_probes; probe && probe->count; probe = probe->next)
        used++;

    if (!probe)
    {
        if (used == RDR_MAX_POOLS || !(probe = vkd3d_calloc(1, sizeof(*probe))))
            return;

        info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = RDR_QUERY_COUNT;
        if ((vr = VK_CALL(vkCreateQueryPool(list->device->vk_device, &info, NULL, &probe->pool))) != VK_SUCCESS)
        {
            WARN("RDRQ cannot create probe pool vr=%d.\n", vr);
            allocator->rdr_probe_enabled = false;
            vkd3d_free(probe);
            return;
        }

        probe->step = 32;
        if (vkd3d_get_env_var("VKD3D_RDR_STEP", step, sizeof(step)))
        {
            step[sizeof(step) - 1] = '\0';
            probe->step = strtoul(step, NULL, 10);
        }
        probe->next = allocator->rdr_probes;
        allocator->rdr_probes = probe;
    }

    /* The host reset makes every query unavailable even if the GPU never
     * reaches this list. The recorded reset also covers a replay of the list. */
    VK_CALL(vkResetQueryPool(list->device->vk_device, probe->pool, 0, RDR_QUERY_COUNT));
    VK_CALL(vkCmdResetQueryPool(list->cmd.vk_command_buffer, probe->pool, 0, RDR_QUERY_COUNT));
    probe->draws = probe->skipped = 0;
    probe->submissions = 0;
    list->rdr_probe = probe;
    vkd3d_rdr_mark(list, VKD3D_RDR_BEGIN, 0, 0, 0);
}

void vkd3d_rdr_probe_submitted(struct vkd3d_rdr_probe *probe)
{
    vkd3d_atomic_uint32_increment(&probe->submissions, vkd3d_memory_order_relaxed);
}

void vkd3d_rdr_mark(struct d3d12_command_list *list, enum vkd3d_rdr_marker kind,
        unsigned int x, unsigned int y, unsigned int z)
{
    const struct vkd3d_vk_device_procs *vk_procs = &list->device->vk_procs;
    const struct d3d12_pipeline_state *state = list->state;
    struct vkd3d_rdr_probe *probe = list->rdr_probe;
    struct rdr_marker *m;
    unsigned int i;

    if (kind != VKD3D_RDR_BEGIN && kind != VKD3D_RDR_END)
    {
        if (!probe->step)
            return;
        if (kind == VKD3D_RDR_DRAW || kind == VKD3D_RDR_INDEXED)
        {
            if (++probe->draws != 1 && probe->draws % probe->step)
                return;
        }
        /* A timestamp in a multiview pass can consume multiple queries.
         * Always reserve a final slot for the end of the command list. */
        if (probe->count >= RDR_QUERY_COUNT - 1 ||
                ((list->rendering_info.state_flags & VKD3D_RENDERING_ACTIVE) && list->rendering_info.info.viewMask))
        {
            probe->skipped++;
            return;
        }
    }

    m = &probe->markers[probe->count];
    memset(m, 0, sizeof(*m));
    m->kind = kind;
    m->draw = probe->draws;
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

    VK_CALL(vkCmdWriteTimestamp2(list->cmd.vk_command_buffer,
            kind == VKD3D_RDR_BEGIN ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            probe->pool, probe->count));
    probe->count++;
}

void vkd3d_rdr_probe_sample(const struct d3d12_device *device, const struct vkd3d_rdr_probe *probe,
        uint64_t target, bool stalled)
{
    static const char *const labels[] = {"begin", "draw", "indexed", "dispatch", "indirect", "end"};
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    uint64_t data[RDR_QUERY_COUNT][2] = {{0}};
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

    /* Never wait for unavailable queries. The driver can report VK_NOT_READY
     * while still returning valid availability bits for individual markers. */
    vr = VK_CALL(vkGetQueryPoolResults(device->vk_device, probe->pool, 0, probe->count,
            sizeof(data), data, sizeof(data[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT));
    if (vr != VK_SUCCESS && vr != VK_NOT_READY)
    {
        ERR("RDRQ probe target=%"PRIu64" read failed vr=%d.\n", target, vr);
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

    INFO("RDRQ probe target=%"PRIu64" stalled=%u step=%u ready=%u/%u prefix=%u skipped=%u vr=%d.\n",
            target, (unsigned int)stalled, probe->step, ready, probe->count, prefix, probe->skipped, vr);
    if (!stalled)
        return;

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
    vkd3d_dbg_flush();
}
