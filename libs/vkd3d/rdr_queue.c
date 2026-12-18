/* SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Opt-in diagnostics for the reproducible RDR.exe hang near Armadillo.
 * Record metadata only. Never retain a swapchain or query a semaphore
 * through a historical handle, which may be binary or already destroyed.
 */

#define VKD3D_DBG_CHANNEL VKD3D_DBG_CHANNEL_API
#include "vkd3d_private.h"

#define RDR_WAIT_NS 2000000000ull

struct rdr_semaphore
{
    uint64_t handle;
    uint64_t value;
    unsigned int batch;
    bool signal;
};

struct rdr_submit
{
    const char *kind;
    uint64_t execute;
    uint64_t present;
    uint64_t time_ns;
    unsigned int lists;
    unsigned int buffers;
    unsigned int count;
    struct rdr_semaphore semaphores[12];
    VkResult result;
    bool returned;
};

struct rdr_history
{
    struct rdr_submit entries[12];
    uint64_t count;
};

struct vkd3d_rdr_queue
{
    /* Readers can be the fence worker, wait thread or the application.
     * Never hold this lock across a driver call or logging. */
    spinlock_t lock;
    struct rdr_history history;
    bool dumped;

    /* Protect the live swapchain signal against concurrent destruction.
     * Only the fence worker updates the sample count. */
    pthread_mutex_t present_lock;
    VkSemaphore present_semaphore;
    bool track_present;
    bool geometry;
    /* Borrowed only inside the fence wait, protected by present_lock. */
    const struct vkd3d_rdr_probe *active_probe;
    uint64_t active_target;
    uint64_t samples;
    struct vkd3d_rdr_reference *reference;

    /* Only the submission thread touches the fields below after init. */
    uint64_t execute;
    uint64_t present;
    bool gate;
    VkSemaphore pending_semaphore;
    uint64_t pending_value;
    uint64_t gate_count;
};

void vkd3d_rdr_init(struct d3d12_command_queue *queue)
{
    const char *gpu = queue->device->device_info.properties2.properties.deviceName;
    char name[VKD3D_PATH_MAX], mode[32] = {0}, pace[32] = {0};
    bool gate, probe;

    if (queue->desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            !vkd3d_get_env_var("VKD3D_RDR_MODE", mode, sizeof(mode)) ||
            !vkd3d_get_program_name(name) || ascii_strcasecmp(name, "RDR.exe"))
        return;

    mode[sizeof(mode) - 1] = '\0';
    gate = !strcmp(mode, "gate");
    probe = !strcmp(mode, "probe");
    if (!gate && !probe && strcmp(mode, "diag"))
    {
        WARN("RDRQ unknown VKD3D_RDR_MODE, ignoring.\n");
        return;
    }
    if ((gate || probe) && !strstr(gpu, "MX250"))
    {
        WARN("RDRQ %s requires MX250, ignoring.\n", mode);
        return;
    }

    if (!(queue->rdr = vkd3d_calloc(1, sizeof(*queue->rdr))))
        return;
    spinlock_init(&queue->rdr->lock);
    queue->rdr->gate = gate;
    if (probe)
    {
        if (!pthread_mutex_init(&queue->rdr->present_lock, NULL))
            queue->rdr->track_present = true;
        else
            WARN("RDRQ post-present tracking unavailable.\n");
        if (queue->rdr->track_present && vkd3d_get_env_var("VKD3D_RDR_PACE", pace, sizeof(pace)))
        {
            pace[sizeof(pace) - 1] = '\0';
            queue->rdr->geometry = !strcmp(pace, "geometry");
        }
        if (!queue->vkd3d_queue->timestamp_bits || !vkd3d_rdr_probe_enabled(queue->device))
            WARN("RDRQ GPU timestamps unavailable on this device or queue.\n");
    }
    INFO("RDRQ mode=%s queue=%p gpu=%s timeline=%#"PRIx64".\n",
            mode, queue, gpu, (uint64_t)queue->vkd3d_queue->submission_timeline);
}

void vkd3d_rdr_destroy(struct vkd3d_rdr_queue *rdr)
{
    if (!rdr)
        return;
    if (rdr->track_present)
        pthread_mutex_destroy(&rdr->present_lock);
    vkd3d_free(rdr->reference);
    vkd3d_free(rdr);
}

void vkd3d_rdr_track_present(struct vkd3d_rdr_queue *rdr, VkSemaphore semaphore, bool destroy)
{
    if (!rdr->track_present)
        return;

    pthread_mutex_lock(&rdr->present_lock);
    if (!destroy || rdr->present_semaphore == semaphore)
        rdr->present_semaphore = destroy ? VK_NULL_HANDLE : semaphore;
    pthread_mutex_unlock(&rdr->present_lock);
}

static void rdr_copy_semaphores(struct rdr_submit *entry, unsigned int batch, bool signal,
        const VkSemaphoreSubmitInfo *infos, unsigned int count)
{
    struct rdr_semaphore *sem;
    unsigned int i;

    for (i = 0; i < count && entry->count + i < ARRAY_SIZE(entry->semaphores); i++)
    {
        sem = &entry->semaphores[entry->count + i];
        sem->handle = (uint64_t)infos[i].semaphore;
        sem->value = infos[i].value;
        sem->batch = batch;
        sem->signal = signal;
    }
    entry->count += count;
}

/* A single FIFO submission thread owns begin/end, including present callbacks.
 * Publish the entry before vkQueueSubmit2 in case that call itself stalls. */
void vkd3d_rdr_begin_submit(struct d3d12_command_queue *queue, const char *kind, uint64_t present,
        unsigned int lists, const VkSubmitInfo2 *submits, unsigned int count)
{
    struct vkd3d_rdr_queue *rdr = queue->rdr;
    struct rdr_history *history = &rdr->history;
    struct rdr_submit entry = {0};
    unsigned int i;

    if (present)
        rdr->present = present;
    entry.kind = kind;
    entry.present = rdr->present;
    entry.execute = rdr->execute;
    entry.lists = lists;
    entry.time_ns = vkd3d_get_current_time_ns();
    /* Preserve the timeline signals even when the wait list is truncated. */
    for (i = 0; i < count; i++)
    {
        entry.buffers += submits[i].commandBufferInfoCount;
        rdr_copy_semaphores(&entry, i, true, submits[i].pSignalSemaphoreInfos, submits[i].signalSemaphoreInfoCount);
    }
    for (i = 0; i < count; i++)
        rdr_copy_semaphores(&entry, i, false, submits[i].pWaitSemaphoreInfos, submits[i].waitSemaphoreInfoCount);

    spinlock_acquire(&rdr->lock);
    history->entries[history->count++ % ARRAY_SIZE(history->entries)] = entry;
    spinlock_release(&rdr->lock);
}

void vkd3d_rdr_end_submit(struct d3d12_command_queue *queue, VkResult vr)
{
    struct vkd3d_rdr_queue *rdr = queue->rdr;
    struct rdr_history *history = &rdr->history;
    struct rdr_submit *entry;

    spinlock_acquire(&rdr->lock);
    entry = &history->entries[(history->count - 1) % ARRAY_SIZE(history->entries)];
    entry->result = vr;
    entry->returned = true;
    spinlock_release(&rdr->lock);
}

static bool rdr_signals_target(const struct rdr_submit *entry, VkSemaphore semaphore, uint64_t target)
{
    return entry->returned && entry->result == VK_SUCCESS && entry->count && entry->semaphores[0].signal &&
            entry->semaphores[0].handle == (uint64_t)semaphore && entry->semaphores[0].value == target;
}

/* Called by the sole writer of the history, before recording this blit.
 * Only accept a single-list Execute, optionally followed by its flush. */
uint64_t vkd3d_rdr_geometry_target(const struct d3d12_command_queue *queue)
{
    const struct rdr_history *history = &queue->rdr->history;
    VkSemaphore timeline = queue->vkd3d_queue->submission_timeline;
    uint64_t target = queue->last_submission_timeline_value;
    const struct rdr_submit *last, *entry;

    if (!queue->rdr->geometry || !history->count || !target)
        return 0;
    last = entry = &history->entries[(history->count - 1) % ARRAY_SIZE(history->entries)];
    if (!strcmp(last->kind, "flush"))
    {
        if (history->count < 2 || !rdr_signals_target(last, timeline, target))
            return 0;
        entry = &history->entries[(history->count - 2) % ARRAY_SIZE(history->entries)];
        target--;
    }
    if (strcmp(entry->kind, "execute") || entry->lists != 1 || entry->execute != last->execute ||
            entry->present != last->present || !rdr_signals_target(entry, timeline, target))
        return 0;

    return target;
}

bool vkd3d_rdr_geometry_test(const struct d3d12_command_queue *queue, uint64_t target, unsigned int *draw)
{
    struct vkd3d_rdr_queue *rdr = queue->rdr;
    bool ready = false;

    if (!rdr->geometry || !target)
        return false;
    pthread_mutex_lock(&rdr->present_lock);
    if (rdr->active_probe && rdr->active_target == target)
        ready = vkd3d_rdr_probe_geometry_ready(queue->device, rdr->active_probe, draw);
    pthread_mutex_unlock(&rdr->present_lock);
    return ready;
}

static void rdr_log_counter(const struct d3d12_device *device, VkSemaphore semaphore)
{
    const struct vkd3d_vk_device_procs *vk_procs = &device->vk_procs;
    uint64_t value = 0;
    VkResult vr;

    vr = VK_CALL(vkGetSemaphoreCounterValue(device->vk_device, semaphore, &value));
    ERR("RDRQ counter=%#"PRIx64" query_vr=%d value=%"PRIu64".\n", (uint64_t)semaphore, vr, value);
}

static void rdr_log_present(const struct d3d12_command_queue *queue)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    struct vkd3d_rdr_queue *rdr = queue->rdr;
    uint64_t value = 0;
    VkSemaphore semaphore;
    VkResult vr;

    pthread_mutex_lock(&rdr->present_lock);
    if (!(semaphore = rdr->present_semaphore))
    {
        pthread_mutex_unlock(&rdr->present_lock);
        WARN("RDRQ post-present signal not tracked yet.\n");
        return;
    }
    vr = VK_CALL(vkGetSemaphoreCounterValue(queue->device->vk_device, semaphore, &value));
    pthread_mutex_unlock(&rdr->present_lock);
    ERR("RDRQ post-present counter=%#"PRIx64" query_vr=%d value=%"PRIu64".\n", (uint64_t)semaphore, vr, value);
}

static void rdr_dump(const struct d3d12_command_queue *queue, const char *source,
        const VkSemaphoreWaitInfo *wait, VkResult vr)
{
    const struct d3d12_device *device = queue->device;
    struct vkd3d_rdr_queue *rdr = queue->rdr;
    struct vkd3d_queue_family_info *family;
    struct rdr_history history;
    const struct rdr_submit *entry;
    const struct rdr_semaphore *sem;
    VkSemaphore timeline;
    bool first;
    uint64_t n;
    uint32_t i, j;

    spinlock_acquire(&rdr->lock);
    first = !rdr->dumped;
    if (first)
    {
        rdr->dumped = true;
        history = rdr->history;
    }
    spinlock_release(&rdr->lock);

    ERR("RDRQ stall source=%s queue=%p sem=%#"PRIx64" target=%"PRIu64" vr=%d.\n",
            source, queue, (uint64_t)wait->pSemaphores[0], wait->pValues[0], vr);
    if (first)
    {
        n = history.count > ARRAY_SIZE(history.entries) ? history.count - ARRAY_SIZE(history.entries) : 0;
        for (; n < history.count; n++)
        {
            entry = &history.entries[n % ARRAY_SIZE(history.entries)];
            ERR("RDRQ #%"PRIu64" %s time_ns=%"PRIu64" present=%"PRIu64" execute=%"PRIu64
                    " lists=%u buffers=%u returned=%u vr=%d sems=%u.\n",
                    n + 1, entry->kind, entry->time_ns, entry->present, entry->execute,
                    entry->lists, entry->buffers, (unsigned int)entry->returned, entry->result, entry->count);
            for (i = 0; i < entry->count && i < ARRAY_SIZE(entry->semaphores); i++)
            {
                sem = &entry->semaphores[i];
                ERR("RDRQ #%"PRIu64" batch=%u %s=%#"PRIx64" value=%"PRIu64".\n",
                        n + 1, sem->batch, sem->signal ? "signal" : "wait", sem->handle, sem->value);
            }
            if (entry->count > ARRAY_SIZE(entry->semaphores))
                ERR("RDRQ #%"PRIu64" semaphore list truncated.\n", n + 1);
        }
    }

    if (first)
        vkd3d_rdr_guard_report(device->rdr_guard, "stall");

    /* Flush metadata even if a driver query below fails to return. */
    vkd3d_dbg_flush();
    if (vr != VK_TIMEOUT)
        return;

    /* The caller owns the live wait object. Physical queue timelines are
     * device-owned and survive the fence worker. Counters are sampled, not atomic. */
    rdr_log_counter(device, wait->pSemaphores[0]);
    if (first)
    {
        for (i = 0; i < VKD3D_QUEUE_FAMILY_COUNT; i++)
        {
            if (!(device->unique_queue_mask & (1u << i)))
                continue;
            family = device->queue_families[i];
            for (j = 0; j < family->queue_count; j++)
            {
                timeline = family->queues[j]->submission_timeline;
                if (timeline != wait->pSemaphores[0])
                    rdr_log_counter(device, timeline);
            }
        }
    }
    vkd3d_dbg_flush();
}

VkResult vkd3d_rdr_wait(const struct d3d12_command_queue *queue, const char *source,
        const VkSemaphoreWaitInfo *wait, uint64_t timeout, struct vkd3d_rdr_probe *probe)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    struct vkd3d_rdr_queue *rdr = queue->rdr;
    VkResult vr;

    /* Only the DIRECT fence worker supplies a probe. Withdraw it before
     * returning the allocator reference or reading it for a stall dump. */
    if (probe && rdr->geometry)
    {
        pthread_mutex_lock(&rdr->present_lock);
        rdr->active_target = wait->pValues[0];
        rdr->active_probe = probe;
        pthread_mutex_unlock(&rdr->present_lock);
    }

    /* Preserve the original deadline for fault/breadcrumb runs. A diagnostic
     * timeout must never release resources that the GPU could still be using. */
    vr = VK_CALL(vkWaitSemaphores(queue->device->vk_device, wait, timeout == UINT64_MAX ? RDR_WAIT_NS : timeout));
    if (probe && rdr->geometry)
    {
        pthread_mutex_lock(&rdr->present_lock);
        rdr->active_probe = NULL;
        pthread_mutex_unlock(&rdr->present_lock);
    }
    if (vr == VK_SUCCESS && probe && !(rdr->samples++ % 1000))
        vkd3d_rdr_probe_sample(queue->device, probe, wait->pValues[0], false, NULL);
    else if (vr != VK_SUCCESS)
    {
        rdr_dump(queue, source, wait, vr);
        if (vr == VK_TIMEOUT && (rdr->track_present || probe))
        {
            if (rdr->track_present)
                rdr_log_present(queue);
            INFO("RDRQ probe target=%"PRIu64" recording=%u.\n", wait->pValues[0], (unsigned int)!!probe);
            /* Preserve the timeline evidence if the query read itself stalls. */
            vkd3d_dbg_flush();
            if (probe)
                vkd3d_rdr_probe_sample(queue->device, probe, wait->pValues[0], true, rdr->reference);
        }
        if (vr == VK_TIMEOUT && timeout == UINT64_MAX)
        {
            /* Distinguish slow progress from an unchanged prefix on the
             * same in-flight recording. Return immediately on recovery. */
            if (vkd3d_rdr_probe_focused(probe))
            {
                vr = VK_CALL(vkWaitSemaphores(queue->device->vk_device, wait, RDR_WAIT_NS));
                INFO("RDRQ recheck target=%"PRIu64" vr=%d.\n", wait->pValues[0], vr);
                vkd3d_dbg_flush();
                if (vr == VK_TIMEOUT)
                {
                    rdr_log_counter(queue->device, wait->pSemaphores[0]);
                    vkd3d_dbg_flush();
                    vkd3d_rdr_probe_sample(queue->device, probe, wait->pValues[0], true, rdr->reference);
                }
            }
            if (vr == VK_TIMEOUT)
                vr = VK_CALL(vkWaitSemaphores(queue->device->vk_device, wait, UINT64_MAX));
            INFO("RDRQ resumed source=%s vr=%d.\n", source, vr);
            vkd3d_dbg_flush();
        }
    }
    if (vr == VK_SUCCESS && queue->device->rdr_guard && wait->semaphoreCount == 1 &&
            wait->pSemaphores[0] == queue->vkd3d_queue->submission_timeline)
        vkd3d_rdr_guard_retire(queue->device->rdr_guard, wait->pSemaphores[0], wait->pValues[0]);

    /* Only the fence worker supplies a recording. Copy its metadata before
     * the allocator reference is released and only after actual success. */
    if (vr == VK_SUCCESS && probe)
        vkd3d_rdr_probe_completed(&rdr->reference, probe, wait->pValues[0]);
    return vr;
}

void vkd3d_rdr_blit_submitted(struct d3d12_command_queue *queue, unsigned int latency,
        const VkSemaphoreSubmitInfo *signal)
{
    struct vkd3d_rdr_queue *rdr = queue->rdr;

    /* Use the existing second blit batch's queue timeline. A swapchain
     * semaphore could be destroyed before the next ExecuteCommandLists. */
    if (rdr->gate && latency == 2 && signal->semaphore == queue->vkd3d_queue->submission_timeline)
    {
        rdr->pending_semaphore = signal->semaphore;
        rdr->pending_value = signal->value;
    }
    else
        rdr->pending_value = 0;
}

void vkd3d_rdr_before_execute(struct d3d12_command_queue *queue)
{
    const struct vkd3d_vk_device_procs *vk_procs = &queue->device->vk_procs;
    struct vkd3d_rdr_queue *rdr = queue->rdr;
    uint64_t value = rdr->pending_value;
    VkSemaphoreWaitInfo wait = {0};
    VkResult vr;

    rdr->execute++;
    rdr->pending_value = 0;
    if (!value || rdr->pending_semaphore != queue->vkd3d_queue->submission_timeline)
        return;

    /* One bounded host wait per successful blit, before acquiring the physical
     * queue. Present may return and the game can record the next frame. */
    wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    wait.semaphoreCount = 1;
    wait.pSemaphores = &rdr->pending_semaphore;
    wait.pValues = &value;
    vr = VK_CALL(vkWaitSemaphores(queue->device->vk_device, &wait, RDR_WAIT_NS));
    if (vr != VK_SUCCESS)
    {
        rdr->gate = false;
        ERR("RDRQ disabling gate for this queue after vr=%d.\n", vr);
        rdr_dump(queue, "gate", &wait, vr);
        return;
    }

    if (++rdr->gate_count == 1 || !(rdr->gate_count % 1000))
        INFO("RDRQ gate_count=%"PRIu64" present=%"PRIu64" target=%"PRIu64".\n",
                rdr->gate_count, rdr->present, value);
}
