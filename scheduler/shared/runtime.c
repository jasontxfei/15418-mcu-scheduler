#include "runtime.h"
#include <string.h>

#ifndef MCU_HOST_TEST
#include "cy_pdl.h"
#endif

#ifndef MCU_HOST_TEST
__attribute__((section(".runtime_shared"), aligned(8), used))
#endif
rt_shared_t rt_shared;

_Static_assert(sizeof(rt_shared_t) <= 0x4000U, "runtime exceeds 16 KiB shared SRAM");

#ifdef MCU_HOST_TEST
#include <stdatomic.h>

static atomic_flag host_lock = ATOMIC_FLAG_INIT;
static _Atomic uint32_t host_ticks = 0U;

void rt_host_set_ticks(uint32_t ticks)
{
    atomic_store(&host_ticks, ticks);
}

static inline void rt_dmb(void)
{
    atomic_thread_fence(memory_order_seq_cst);
}

static inline uint32_t rt_now_ticks(void)
{
    return atomic_load(&host_ticks);
}

static inline void rt_nop(void) {}

static bool rt_lock_acquire(uint32_t core)
{
    (void)core;
    while (atomic_flag_test_and_set_explicit(&host_lock, memory_order_acquire))
    {
    }
    return true;
}

static void rt_lock_release(uint32_t core)
{
    (void)core;
    atomic_flag_clear_explicit(&host_lock, memory_order_release);
}
#else
_Static_assert(RT_NOTIFY_CHANNEL >= CY_IPC_CHAN_USER, "reserved notify channel");
_Static_assert(RT_CLAIM_CHANNEL >= CY_IPC_CHAN_USER, "reserved claim channel");

static inline void rt_dmb(void)
{
    __DMB();
}

static inline uint32_t rt_now_ticks(void)
{
    __DSB();
    return Cy_TCPWM_Counter_GetCounter(TCPWM0, 0U);
}

static inline void rt_nop(void)
{
    __NOP();
}

static bool rt_lock_acquire(uint32_t core)
{
    IPC_STRUCT_Type *lock = Cy_IPC_Drv_GetIpcBaseAddress(RT_CLAIM_CHANNEL);
    uint32_t attempt = 0U;
    while (Cy_IPC_Drv_LockAcquire(lock) != CY_IPC_DRV_SUCCESS)
    {
        if (++attempt == 200000U)
        {
            rt_shared.error[core] = 1U;
            return false;
        }
    }
    __DMB();
    return true;
}

static void rt_lock_release(uint32_t core)
{
    __DMB();
    IPC_STRUCT_Type *lock = Cy_IPC_Drv_GetIpcBaseAddress(RT_CLAIM_CHANNEL);
    if (Cy_IPC_Drv_LockRelease(lock, CY_IPC_NO_NOTIFICATION) != CY_IPC_DRV_SUCCESS)
    {
        rt_shared.error[core] = 2U;
    }
}
#endif

static bool is_eligible(uint32_t job_id, uint32_t core)
{
    return (rt_shared.jobs[job_id].eligible_mask & (1U << core)) != 0U;
}

static bool has_unclaimed_eligible_job(uint32_t core)
{
    for (uint32_t j = 0U; j < rt_shared.job_count; ++j)
    {
        if (rt_shared.jobs[j].state == RT_STATE_UNCLAIMED && is_eligible(j, core))
        {
            return true;
        }
    }
    return false;
}

// estimate the longest remaining dependency path from each job
// larger ranks give priority to work that could hold up later jobs
static void compute_upward_ranks(void)
{
    /* Assumes job IDs are in topological order (all predecessors < job_id). */
    for (uint32_t idx = rt_shared.job_count; idx > 0U; --idx)
    {
        const uint32_t j = idx - 1U;
        const rt_job_t *job = &rt_shared.jobs[j];
        uint32_t self_cost = (job->est_ticks[0] + job->est_ticks[1]) >> 1U;
        if (self_cost == 0U)
        {
            self_cost = 1U;
        }
        uint32_t max_succ = 0U;
        for (uint32_t k = 0U; k < job->succ_count; ++k)
        {
            const uint32_t s = rt_shared.edges[job->succ_start + k];
            if (rt_shared.job_rank[s] > max_succ)
            {
                max_succ = rt_shared.job_rank[s];
            }
        }
        rt_shared.job_rank[j] = self_cost + max_succ;
    }
}

// called while holding the queue lock; remove the job from the ready set
// remaining_m4_total tracks the estimated M4 cost of jobs not yet claimed
static void mark_claimed(uint32_t job_id, uint32_t core)
{
    rt_job_t *job = &rt_shared.jobs[job_id];
    if (job->state != RT_STATE_UNCLAIMED || job->claims != 0U || !is_eligible(job_id, core))
    {
        rt_shared.error[core] = 3U;
    }
    job->owner = (uint8_t)core;
    ++job->claims;
    job->state = RT_STATE_RUNNING;
    ++rt_shared.claimed_count;
    rt_shared.ready_mask &= ~(1UL << job_id);
    if (rt_shared.remaining_m4_total >= job->est_ticks[0])
    {
        rt_shared.remaining_m4_total -= job->est_ticks[0];
    }
    else
    {
        rt_shared.remaining_m4_total = 0U;
    }
}

static void execute_job(uint32_t id, uint32_t core)
{
    rt_job_t *job = &rt_shared.jobs[id];
    bool valid = true;

    if (rt_shared.trace != 0U)
    {
        rt_dmb();
        job->start_tick = rt_now_ticks();
    }

    switch (job->op)
    {
        case RT_OP_NOOP:
            break;

        case RT_OP_FIR:
            if (job->aux >= RT_MAX_FIR_PLANS ||
                job->samples > 1024U ||
                job->param < 0 ||
                job->input_offset > RT_FIR_POOL_SAMPLES ||
                job->samples > RT_FIR_POOL_SAMPLES - job->input_offset ||
                job->output_offset >= RT_MID_POOL_SAMPLES ||
                job->samples >= RT_MID_POOL_SAMPLES - job->output_offset ||
                rt_shared.plans[job->aux].tap_count == 0U ||
                rt_shared.plans[job->aux].tap_count > FIR_MAX_TAPS)
            {
                valid = false;
                break;
            }
            {
                const uint32_t hist = (uint32_t)job->param;
                if (hist > job->input_offset ||
                    (hist > 0U && hist >= rt_shared.plans[job->aux].tap_count))
                {
                    valid = false;
                    break;
                }
                if (hist == 0U)
                {
                    if (rt_shared.fir_kernel[core] == 0U)
                    {
                        fir_filter_scalar(&rt_shared.plans[job->aux],
                                          rt_shared.fir_in + job->input_offset,
                                          rt_shared.mid_buf + job->output_offset,
                                          job->samples);
                    }
                    else
                    {
                        fir_filter_dsp(&rt_shared.plans[job->aux],
                                       rt_shared.fir_in + job->input_offset,
                                       rt_shared.mid_buf + job->output_offset,
                                       job->samples);
                    }
                }
                else
                {
                    if (rt_shared.fir_kernel[core] == 0U)
                    {
                        fir_filter_halo_scalar(&rt_shared.plans[job->aux],
                                               rt_shared.fir_in + job->input_offset,
                                               hist,
                                               rt_shared.mid_buf + job->output_offset,
                                               job->samples);
                    }
                    else
                    {
                        fir_filter_halo_dsp(&rt_shared.plans[job->aux],
                                            rt_shared.fir_in + job->input_offset,
                                            hist,
                                            rt_shared.mid_buf + job->output_offset,
                                            job->samples);
                    }
                }
            }
            break;

        case RT_OP_FP32_BIQUAD:
            if (job->samples > 1024U ||
                job->input_offset > RT_FIR_POOL_SAMPLES ||
                job->samples > RT_FIR_POOL_SAMPLES - job->input_offset ||
                job->output_offset >= RT_MID_POOL_SAMPLES ||
                job->samples >= RT_MID_POOL_SAMPLES - job->output_offset)
            {
                valid = false;
                break;
            }
            fp32_biquad_i16_to_bits(rt_shared.fir_in + job->input_offset,
                                    rt_shared.mid_buf + job->output_offset,
                                    job->samples);
            break;

        case RT_OP_SORT:
            if (job->samples > 1024U ||
                job->input_offset > RT_FIR_POOL_SAMPLES ||
                job->samples > RT_FIR_POOL_SAMPLES - job->input_offset ||
                job->output_offset >= RT_MID_POOL_SAMPLES ||
                job->samples >= RT_MID_POOL_SAMPLES - job->output_offset)
            {
                valid = false;
                break;
            }
            sort_i16_to_i32(rt_shared.fir_in + job->input_offset,
                            rt_shared.mid_buf + job->output_offset,
                            job->samples);
            break;

        case RT_OP_THRESHOLD:
            if (job->input_offset > RT_MID_POOL_SAMPLES ||
                job->samples > RT_MID_POOL_SAMPLES - job->input_offset ||
                job->output_offset >= RT_MASK_POOL_SAMPLES ||
                job->samples >= RT_MASK_POOL_SAMPLES - job->output_offset)
            {
                valid = false;
                break;
            }
            if (rt_shared.thresh_kernel[core] == 0U)
            {
                threshold_scalar(rt_shared.mid_buf + job->input_offset,
                                 rt_shared.mask_buf + job->output_offset,
                                 job->samples,
                                 job->param);
            }
            else
            {
                threshold_fast(rt_shared.mid_buf + job->input_offset,
                               rt_shared.mask_buf + job->output_offset,
                               job->samples,
                               job->param);
            }
            break;

        case RT_OP_REDUCE:
            if (job->aux >= RT_MAX_REDUCE_OUT)
            {
                valid = false;
                break;
            }
            if (rt_shared.pred_count[id] > 0U)
            {
                uint32_t total = 0U;
                const uint32_t pstart = rt_shared.pred_start[id];
                const uint32_t pcount = rt_shared.pred_count[id];
                for (uint32_t k = 0U; k < pcount; ++k)
                {
                    const uint32_t pid = rt_shared.pred_edges[pstart + k];
                    if (pid >= rt_shared.job_count)
                    {
                        valid = false;
                        break;
                    }
                    const rt_job_t *pjob = &rt_shared.jobs[pid];
                    if (pjob->output_offset >= RT_MASK_POOL_SAMPLES ||
                        pjob->samples >= RT_MASK_POOL_SAMPLES - pjob->output_offset)
                    {
                        valid = false;
                        break;
                    }
                    total += mask_reduce_count(rt_shared.mask_buf + pjob->output_offset,
                                               pjob->samples);
                }
                if (valid)
                {
                    rt_shared.reduce_out[job->aux] = total;
                }
            }
            else
            {
                if (job->input_offset > RT_MASK_POOL_SAMPLES ||
                    job->samples > RT_MASK_POOL_SAMPLES - job->input_offset)
                {
                    valid = false;
                    break;
                }
                rt_shared.reduce_out[job->aux] = mask_reduce_count(
                    rt_shared.mask_buf + job->input_offset, job->samples);
            }
            break;

        default:
            valid = false;
            break;
    }

    if (!valid)
    {
        rt_shared.error[core] = 4U;
        return;
    }

    if (rt_shared.trace != 0U)
    {
        rt_dmb();
        job->end_tick = rt_now_ticks();
    }

    rt_dmb();
    job->state = RT_STATE_DONE;
    ++rt_shared.completed[core];

    if (rt_shared.has_deps != 0U &&
        (job->succ_count > 0U || rt_shared.pred_count[id] > 0U))
    {
        const bool use_lock = (rt_shared.policy != RT_POLICY_M0_ONLY &&
                               rt_shared.policy != RT_POLICY_M4_ONLY &&
                               rt_shared.m0_skipped == 0U);
        if (use_lock && !rt_lock_acquire(core))
        {
            return;
        }
        ++rt_shared.lock_acquires[core];

        const uint32_t pstart = rt_shared.pred_start[id];
        const uint32_t pcount = rt_shared.pred_count[id];
        for (uint32_t k = 0U; k < pcount; ++k)
        {
            const uint32_t pid = rt_shared.pred_edges[pstart + k];
            if (rt_shared.live_refs[pid] == 0U)
            {
                rt_shared.error[core] = 5U;
            }
            else
            {
                --rt_shared.live_refs[pid];
            }
        }

        const uint32_t sstart = job->succ_start;
        const uint32_t scount = job->succ_count;
        for (uint32_t k = 0U; k < scount; ++k)
        {
            const uint32_t sid = rt_shared.edges[sstart + k];
            rt_job_t *sjob = &rt_shared.jobs[sid];
            if (sjob->remaining_deps == 0U)
            {
                rt_shared.error[core] = 6U;
                continue;
            }
            --sjob->remaining_deps;
            if (sjob->remaining_deps == 0U)
            {
                if (rt_shared.pending_deps_jobs > 0U)
                {
                    --rt_shared.pending_deps_jobs;
                }
                rt_shared.ready_mask |= (1UL << sid);
                if (rt_shared.policy == RT_POLICY_STEAL)
                {
                    uint32_t target = core;
                    if (!is_eligible(sid, target))
                    {
                        target = 1U - core;
                    }
                    const uint32_t tail = rt_shared.q_tail[target];
                    if (tail < RT_MAX_JOBS)
                    {
                        rt_shared.queue_items[target][tail] = (uint8_t)sid;
                        rt_dmb();
                        rt_shared.q_tail[target] = tail + 1U;
                    }
                    else
                    {
                        rt_shared.error[core] = 7U;
                    }
                }
            }
        }

        if (use_lock)
        {
            rt_lock_release(core);
        }
    }
}

// load the job order already computed on the host; no placement search here
void rt_load_aot_plan(const uint8_t *m4_jobs, uint32_t m4_count,
                      const uint8_t *m0_jobs, uint32_t m0_count)
{
    if (m4_count > RT_MAX_JOBS)
    {
        m4_count = RT_MAX_JOBS;
    }
    if (m0_count > RT_MAX_JOBS)
    {
        m0_count = RT_MAX_JOBS;
    }
    for (uint32_t i = 0U; i < m4_count; ++i)
    {
        rt_shared.queue_items[0][i] = m4_jobs[i];
    }
    for (uint32_t i = 0U; i < m0_count; ++i)
    {
        rt_shared.queue_items[1][i] = m0_jobs[i];
    }
    rt_shared.q_head[0] = 0U;
    rt_shared.q_head[1] = 0U;
    rt_shared.q_tail[0] = m4_count;
    rt_shared.q_tail[1] = m0_count;
    rt_shared.m0_skipped = (m0_count == 0U) ? 1U : 0U;
}

void rt_reset_batch_state(uint32_t policy, uint32_t fir_k4, uint32_t fir_k0,
                          uint32_t thresh_k4, uint32_t thresh_k0,
                          uint32_t trace)
{
    rt_shared.policy = policy;
    rt_shared.fir_kernel[0] = fir_k4;
    rt_shared.fir_kernel[1] = fir_k0;
    rt_shared.thresh_kernel[0] = thresh_k4;
    rt_shared.thresh_kernel[1] = thresh_k0;
    rt_shared.trace = trace;

    rt_shared.ready_mask = 0U;
    rt_shared.claimed_count = 0U;
    rt_shared.m0_skipped = (policy == RT_POLICY_STATIC_AOT && rt_shared.q_tail[1] == 0U) ? 1U : 0U;
    rt_shared.m4_active_est_end = 0U;
    rt_shared.plan_ticks = 0U;
    rt_shared.remaining_m4_total = 0U;
    rt_shared.pending_deps_jobs = 0U;

    for (uint32_t c = 0U; c < 2U; ++c)
    {
        rt_shared.done_epoch[c] = 0U;
        rt_shared.completed[c] = 0U;
        rt_shared.error[c] = 0U;
        rt_shared.steals[c] = 0U;
        rt_shared.lock_acquires[c] = 0U;
        rt_shared.q_head[c] = 0U;
        // preserve the preloaded AOT lists; other policies rebuild their queues
        if (policy != RT_POLICY_STATIC_AOT)
        {
            rt_shared.q_tail[c] = 0U;
        }
    }

    for (uint32_t j = 0U; j < rt_shared.job_count; ++j)
    {
        rt_job_t *job = &rt_shared.jobs[j];
        job->state = RT_STATE_UNCLAIMED;
        job->owner = 0xFFU;
        job->claims = 0U;
        job->remaining_deps = rt_shared.initial_deps[j];
        rt_shared.live_refs[j] = rt_shared.initial_refs[j];
        rt_shared.job_rank[j] = 0U;
        if (trace != 0U)
        {
            job->start_tick = 0U;
            job->end_tick = 0U;
        }
        if (job->remaining_deps == 0U)
        {
            rt_shared.ready_mask |= (1UL << j);
        }
        else
        {
            ++rt_shared.pending_deps_jobs;
        }
        rt_shared.remaining_m4_total += job->est_ticks[0];
    }
}

//////////// STATIC ASSIGNMENT ////////////

// choose all job placements before execution; no redistribution afterward
static void plan_static_assignment(void)
{
    uint8_t order[RT_MAX_JOBS];
    const uint32_t n = rt_shared.job_count;
    for (uint32_t i = 0U; i < n; ++i)
    {
        order[i] = (uint8_t)i;
    }

    if (rt_shared.has_deps != 0U)
    {
        // prioritize long dependency paths so their successors can start sooner
        compute_upward_ranks();
        for (uint32_t i = 1U; i < n; ++i)
        {
            const uint8_t key = order[i];
            const uint32_t key_rank = rt_shared.job_rank[key];
            uint32_t pos = i;
            while (pos > 0U)
            {
                const uint8_t prev = order[pos - 1U];
                const uint32_t prev_rank = rt_shared.job_rank[prev];
                if (prev_rank > key_rank || (prev_rank == key_rank && prev < key))
                {
                    break;
                }
                order[pos] = prev;
                --pos;
            }
            order[pos] = key;
        }
    }
    else
    {
        // independent jobs: place expensive jobs first, using the slower-core cost
        for (uint32_t i = 1U; i < n; ++i)
        {
            const uint8_t key = order[i];
            const rt_job_t *kj = &rt_shared.jobs[key];
            const uint32_t kmax = (kj->est_ticks[0] > kj->est_ticks[1]) ?
                                  kj->est_ticks[0] : kj->est_ticks[1];
            uint32_t pos = i;
            while (pos > 0U)
            {
                const uint8_t prev = order[pos - 1U];
                const rt_job_t *pj = &rt_shared.jobs[prev];
                const uint32_t pmax = (pj->est_ticks[0] > pj->est_ticks[1]) ?
                                      pj->est_ticks[0] : pj->est_ticks[1];
                if (pmax > kmax || (pmax == kmax && prev < key))
                {
                    break;
                }
                order[pos] = prev;
                --pos;
            }
            order[pos] = key;
        }
    }

    // predicted finish times in relative timer ticks, not current hardware time
    uint32_t core_avail[2] = {0U, 0U};
    uint32_t pred_finish[RT_MAX_JOBS];
    uint8_t pred_core[RT_MAX_JOBS];
    memset(pred_finish, 0, sizeof(pred_finish));
    memset(pred_core, 0, sizeof(pred_core));

    for (uint32_t idx = 0U; idx < n; ++idx)
    {
        const uint32_t j = order[idx];
        const rt_job_t *job = &rt_shared.jobs[j];
        uint32_t finish[2] = {UINT32_MAX, UINT32_MAX};

        for (uint32_t c = 0U; c < 2U; ++c)
        {
            if (!is_eligible(j, c))
            {
                continue;
            }
            // a job must wait for both its core and all of its inputs to be ready
            uint32_t pred_ready = 0U;
            if (rt_shared.has_deps != 0U)
            {
                const uint32_t pstart = rt_shared.pred_start[j];
                const uint32_t pcount = rt_shared.pred_count[j];
                for (uint32_t k = 0U; k < pcount; ++k)
                {
                    const uint32_t pid = rt_shared.pred_edges[pstart + k];
                    uint32_t ready_t = pred_finish[pid];
                    // charge a handoff only when the producer ran on the other core
                    if (pred_core[pid] != c)
                    {
                        ready_t += rt_shared.handoff_cost_ticks;
                    }
                    if (ready_t > pred_ready)
                    {
                        pred_ready = ready_t;
                    }
                }
            }
            // M0+ wakeup is paid once, when assigning its first job
            const uint32_t coord = (c == 1U && rt_shared.q_tail[1] == 0U) ?
                                   rt_shared.wake_cost_ticks : 0U;
            const uint32_t start = (core_avail[c] > pred_ready) ?
                                   core_avail[c] : pred_ready;
            finish[c] = start + job->est_ticks[c] + coord;
        }

        // prefer the earliest predicted finish; ties go to M4
        const uint32_t best_c = (finish[0] <= finish[1]) ? 0U : 1U;
        const uint32_t tail = rt_shared.q_tail[best_c];
        rt_shared.queue_items[best_c][tail] = (uint8_t)j;
        rt_shared.q_tail[best_c] = tail + 1U;
        core_avail[best_c] = finish[best_c];
        pred_finish[j] = finish[best_c];
        pred_core[j] = (uint8_t)best_c;
    }

    if (rt_shared.q_tail[1] == 0U)
    {
        rt_shared.m0_skipped = 1U;
    }
}

//////////// WORK STEALING SETUP ////////////

// seed the queues without a cost model; workers can rebalance later
static void init_steal_deques(void)
{
    uint8_t m0_capable[RT_MAX_JOBS];
    uint32_t m0_cap_count = 0U;

    for (uint32_t j = 0U; j < rt_shared.job_count; ++j)
    {
        // only queue ready jobs; dependency completion will enqueue the rest
        if (rt_shared.jobs[j].remaining_deps != 0U)
        {
            continue;
        }
        if (!is_eligible(j, 1U))
        {
            rt_shared.queue_items[0][rt_shared.q_tail[0]++] = (uint8_t)j;
        }
        else
        {
            m0_capable[m0_cap_count++] = (uint8_t)j;
        }
    }

    // split movable work roughly in half; M4-only jobs were queued separately
    const uint32_t m4_share = (m0_cap_count + 1U) / 2U;
    for (uint32_t i = 0U; i < m0_cap_count; ++i)
    {
        const uint32_t target = (i < m4_share) ? 0U : 1U;
        rt_shared.queue_items[target][rt_shared.q_tail[target]++] = m0_capable[i];
    }
}

//////////// COST-AWARE SETUP ////////////

// build per-core preferences and check whether waking M0+ is worthwhile
static void prepare_cost_aware(void)
{
    if (rt_shared.has_deps != 0U)
    {
        compute_upward_ranks();
    }

    const uint32_t n = rt_shared.job_count;
    if (n == 0U)
    {
        rt_shared.m0_skipped = 1U;
        return;
    }

    /* Precompute scaled M0/M4 speed ratio once per job on M4 using 32-bit math
     * and run an O(n) early skip-offload gate before sorting. */
    uint32_t ratio[RT_MAX_JOBS];
    uint32_t total_m4 = 0U;
    uint32_t min_m0_plus_wake = UINT32_MAX;
    for (uint32_t j = 0U; j < n; ++j)
    {
        const uint32_t e4 = rt_shared.jobs[j].est_ticks[0];
        const uint32_t e0 = rt_shared.jobs[j].est_ticks[1];
        const uint32_t denom = (e4 > 0U) ? e4 : 1U;
        // ratio is M0+ time / M4 time, scaled by 1024 to avoid floating point
        // a large ratio means the job benefits more from running on M4
        if (e0 < (1U << 22U))
        {
            ratio[j] = (e0 << 10U) / denom;
        }
        // avoid overflowing the left shift for large estimates
        else
        {
            ratio[j] = e0 / ((denom >> 10U) + 1U);
        }
        total_m4 += e4;
        if (is_eligible(j, 1U))
        {
            const uint32_t m0_cost = e0 + rt_shared.wake_cost_ticks;
            if (m0_cost < min_m0_plus_wake)
            {
                min_m0_plus_wake = m0_cost;
            }
        }
        rt_shared.queue_items[0][j] = (uint8_t)j;
    }

    // skip M0+ if even its cheapest job cannot finish before solo M4
    // also skip when wakeup and claim costs consume the expected benefit
    if (min_m0_plus_wake >= total_m4 ||
        total_m4 <= rt_shared.wake_cost_ticks + (n * rt_shared.claim_cost_ticks) / 2U)
    {
        rt_shared.m0_skipped = 1U;
        return;
    }

    // M4 favors long dependency paths, then jobs with the largest speed advantage
    for (uint32_t i = 1U; i < n; ++i)
    {
        const uint8_t k4 = rt_shared.queue_items[0][i];
        const uint32_t kr4 = ratio[k4];
        const uint32_t drank = rt_shared.job_rank[k4];
        const uint32_t ke4 = rt_shared.jobs[k4].est_ticks[0];
        uint32_t p4 = i;
        while (p4 > 0U)
        {
            const uint8_t prev = rt_shared.queue_items[0][p4 - 1U];
            bool move = false;
            if (rt_shared.has_deps != 0U && drank != rt_shared.job_rank[prev])
            {
                move = (drank > rt_shared.job_rank[prev]);
            }
            else if (kr4 != ratio[prev])
            {
                move = (kr4 > ratio[prev]);
            }
            else if (ke4 != rt_shared.jobs[prev].est_ticks[0])
            {
                move = (ke4 > rt_shared.jobs[prev].est_ticks[0]);
            }
            else
            {
                move = (k4 < prev);
            }
            if (!move)
            {
                break;
            }
            rt_shared.queue_items[0][p4] = prev;
            --p4;
        }
        rt_shared.queue_items[0][p4] = k4;
    }

    // M0+ prefers the opposite end: jobs where its slowdown is relatively small
    if (rt_shared.has_deps == 0U)
    {
        for (uint32_t i = 0U; i < n; ++i)
        {
            rt_shared.queue_items[1][i] = rt_shared.queue_items[0][n - 1U - i];
        }
    }
    else
    {
        for (uint32_t i = 0U; i < n; ++i)
        {
            rt_shared.queue_items[1][i] = (uint8_t)i;
        }
        for (uint32_t i = 1U; i < n; ++i)
        {
            const uint8_t k0 = rt_shared.queue_items[1][i];
            const uint32_t kr0 = ratio[k0];
            const uint32_t ke0 = rt_shared.jobs[k0].est_ticks[1];
            uint32_t p0 = i;
            while (p0 > 0U)
            {
                const uint8_t prev = rt_shared.queue_items[1][p0 - 1U];
                bool move = false;
                if (kr0 != ratio[prev])
                {
                    move = (kr0 < ratio[prev]);
                }
                else if (ke0 != rt_shared.jobs[prev].est_ticks[1])
                {
                    move = (ke0 < rt_shared.jobs[prev].est_ticks[1]);
                }
                else
                {
                    move = (k0 < prev);
                }
                if (!move)
                {
                    break;
                }
                rt_shared.queue_items[1][p0] = prev;
                --p0;
            }
            rt_shared.queue_items[1][p0] = k0;
        }
    }
    rt_shared.q_head[0] = 0U;
    rt_shared.q_head[1] = 0U;
    rt_shared.q_tail[0] = n;
    rt_shared.q_tail[1] = n;

    /* Simulate two-cursor dynamic schedule with wake & per-job claim overhead
     * to decide whether waking M0+ can beat zero-lock solo M4 execution. */
    // this quick estimate does not simulate dependency release times or SRAM contention
    uint8_t sim_done[RT_MAX_JOBS];
    memset(sim_done, 0, n);
    uint32_t avail4 = 0U;
    uint32_t avail0 = rt_shared.wake_cost_ticks;
    uint32_t i4 = 0U, i0 = 0U, taken0 = 0U;
    const uint32_t claim = rt_shared.claim_cost_ticks;

    for (uint32_t step = 0U; step < n; ++step)
    {
        while (i4 < n && (sim_done[rt_shared.queue_items[0][i4]] ||
                          !is_eligible(rt_shared.queue_items[0][i4], 0U)))
        {
            ++i4;
        }
        while (i0 < n && (sim_done[rt_shared.queue_items[1][i0]] ||
                          !is_eligible(rt_shared.queue_items[1][i0], 1U)))
        {
            ++i0;
        }
        const bool can4 = (i4 < n);
        const bool can0 = (i0 < n);
        if (!can4 && !can0)
        {
            break;
        }
        if (can0 && (!can4 || avail0 <= avail4))
        {
            const uint32_t j0 = rt_shared.queue_items[1][i0];
            const uint32_t finish0 = avail0 + claim + rt_shared.jobs[j0].est_ticks[1];
            if (finish0 < total_m4)
            {
                sim_done[j0] = 1U;
                avail0 = finish0;
                ++taken0;
                continue;
            }
        }
        if (can4)
        {
            const uint32_t j4 = rt_shared.queue_items[0][i4];
            sim_done[j4] = 1U;
            avail4 += claim + rt_shared.jobs[j4].est_ticks[0];
        }
        else
        {
            const uint32_t j0 = rt_shared.queue_items[1][i0];
            sim_done[j0] = 1U;
            avail0 += claim + rt_shared.jobs[j0].est_ticks[1];
            ++taken0;
        }
    }

    // use solo M4 if this estimated two-core schedule has no completion-time benefit
    const uint32_t est_par = (taken0 > 0U && avail0 > avail4) ? avail0 : avail4;
    if (taken0 == 0U || est_par >= total_m4)
    {
        rt_shared.m0_skipped = 1U;
    }
}

//////////// POLICY DISPATCH ////////////

// M4 prepares the selected policy once per batch, then wakes M0+ if needed
bool rt_m4_prepare_and_start(uint32_t generation, bool *woke_m0_out)
{
    bool wake_m0 = false;
    rt_shared.plan_ticks = 0U;

    if (rt_shared.policy == RT_POLICY_M0_ONLY)
    {
        wake_m0 = true;
    }
    else if (rt_shared.policy == RT_POLICY_GREEDY)
    {
        wake_m0 = (rt_shared.job_count > 0U);
    }
    else if (rt_shared.policy == RT_POLICY_STATIC)
    {
        const uint32_t p0 = rt_now_ticks();
        plan_static_assignment();
        rt_shared.plan_ticks = rt_now_ticks() - p0;
        wake_m0 = (rt_shared.m0_skipped == 0U);
    }
    else if (rt_shared.policy == RT_POLICY_STEAL)
    {
        const uint32_t p0 = rt_now_ticks();
        init_steal_deques();
        rt_shared.plan_ticks = rt_now_ticks() - p0;
        wake_m0 = (rt_shared.q_tail[1] > 0U ||
                   rt_shared.has_deps != 0U ||
                   rt_shared.q_tail[0] > 1U);
    }
    else if (rt_shared.policy == RT_POLICY_COST_AWARE)
    {
        const uint32_t p0 = rt_now_ticks();
        prepare_cost_aware();
        rt_shared.plan_ticks = rt_now_ticks() - p0;
        wake_m0 = (rt_shared.m0_skipped == 0U);
    }
    // AOT already has its lists; it reuses the static execution loop below
    else if (rt_shared.policy == RT_POLICY_STATIC_AOT)
    {
        rt_shared.plan_ticks = 0U;
        wake_m0 = (rt_shared.q_tail[1] > 0U);
    }

    rt_dmb();
    rt_shared.epoch = generation;
    rt_dmb();

    if (woke_m0_out != NULL)
    {
        *woke_m0_out = wake_m0;
    }
#ifndef MCU_HOST_TEST
    if (wake_m0)
    {
        return rt_notify_worker(generation);
    }
#endif
    return true;
}

//////////// POLICY EXECUTION ////////////

// first available core takes the lowest-index ready job it is allowed to run
static void run_greedy_loop(uint32_t core)
{
    for (;;)
    {
        if (!rt_lock_acquire(core))
        {
            return;
        }
        ++rt_shared.lock_acquires[core];

        uint32_t picked = RT_NO_JOB;
        const uint32_t mask = rt_shared.ready_mask;
        for (uint32_t j = 0U; j < rt_shared.job_count; ++j)
        {
            if (((mask >> j) & 1U) != 0U && is_eligible(j, core))
            {
                picked = j;
                break;
            }
        }
        if (picked != RT_NO_JOB)
        {
            mark_claimed(picked, core);
        }
        const bool all_claimed = (rt_shared.claimed_count >= rt_shared.job_count);
        const bool more_for_me = (picked != RT_NO_JOB) ||
                                 (!all_claimed && has_unclaimed_eligible_job(core));
        rt_lock_release(core);

        // computation happens after releasing the lock so both cores can run
        if (picked != RT_NO_JOB)
        {
            execute_job(picked, core);
            if (rt_shared.error[core] != 0U)
            {
                return;
            }
        }
        else if (all_claimed || !more_for_me)
        {
            return;
        }
        // no ready job yet; another core may still be producing its inputs
        else
        {
            rt_nop();
        }
    }
}

// follow the fixed list from either on-board static planning or the host AOT plan
static void run_static_loop(uint32_t core)
{
    if (rt_shared.m0_skipped != 0U && core == 1U)
    {
        return;
    }
    const uint32_t count = rt_shared.q_tail[core];
    for (uint32_t i = 0U; i < count; ++i)
    {
        const uint32_t id = rt_shared.queue_items[core][i];
        rt_job_t *job = &rt_shared.jobs[id];
        // keep the assigned order, but wait until this job's predecessors finish
        if (rt_shared.has_deps != 0U)
        {
            uint32_t spins = 0U;
            while (job->remaining_deps > 0U)
            {
                rt_dmb();
                rt_nop();
                if (rt_shared.error[0] != 0U || rt_shared.error[1] != 0U ||
                    ++spins == 50000000U)
                {
                    rt_shared.error[core] = 8U;
                    return;
                }
            }
        }
        if (job->state != RT_STATE_UNCLAIMED || job->claims != 0U || !is_eligible(id, core))
        {
            rt_shared.error[core] = 3U;
            return;
        }
        // lists give exclusive ownership, so claiming needs no queue lock
        // execute_job still synchronizes dependency updates when required
        job->owner = (uint8_t)core;
        job->claims = 1U;
        job->state = RT_STATE_RUNNING;
        execute_job(id, core);
        if (rt_shared.error[core] != 0U)
        {
            return;
        }
    }
    if (core == 0U && rt_shared.m0_skipped != 0U)
    {
        rt_shared.claimed_count = rt_shared.job_count;
    }
}

// use local ready work first; steal an unstarted job when no local job can run
static void run_steal_loop(uint32_t core)
{
    const uint32_t other = 1U - core;
    for (;;)
    {
        if (!rt_lock_acquire(core))
        {
            return;
        }
        ++rt_shared.lock_acquires[core];

        uint32_t picked = RT_NO_JOB;
        uint32_t head = rt_shared.q_head[core];
        uint32_t tail = rt_shared.q_tail[core];
        if (head < tail)
        {
            /* Pop from front of own deque, skipping ineligible entries only if needed. */
            for (uint32_t idx = head; idx < tail; ++idx)
            {
                const uint32_t cand = rt_shared.queue_items[core][idx];
                if (is_eligible(cand, core))
                {
                    picked = cand;
                    for (uint32_t s = idx; s > head; --s)
                    {
                        rt_shared.queue_items[core][s] = rt_shared.queue_items[core][s - 1U];
                    }
                    rt_shared.q_head[core] = head + 1U;
                    break;
                }
            }
        }
        // take from the peer's back so it can keep working from its front
        if (picked == RT_NO_JOB)
        {
            const uint32_t ohead = rt_shared.q_head[other];
            const uint32_t otail = rt_shared.q_tail[other];
            if (ohead < otail)
            {
                for (uint32_t idx = otail; idx > ohead; --idx)
                {
                    const uint32_t pos = idx - 1U;
                    const uint32_t cand = rt_shared.queue_items[other][pos];
                    if (is_eligible(cand, core))
                    {
                        picked = cand;
                        for (uint32_t s = pos; s + 1U < otail; ++s)
                        {
                            rt_shared.queue_items[other][s] = rt_shared.queue_items[other][s + 1U];
                        }
                        rt_shared.q_tail[other] = otail - 1U;
                        ++rt_shared.steals[core];
                        break;
                    }
                }
            }
        }
        if (picked != RT_NO_JOB)
        {
            mark_claimed(picked, core);
        }
        const bool all_claimed = (rt_shared.claimed_count >= rt_shared.job_count);
        const bool more_for_me = (picked != RT_NO_JOB) ||
                                 (!all_claimed && has_unclaimed_eligible_job(core));
        rt_lock_release(core);

        // moving and claiming a job is protected; its computation is not locked
        if (picked != RT_NO_JOB)
        {
            execute_job(picked, core);
            if (rt_shared.error[core] != 0U)
            {
                return;
            }
        }
        else if (all_claimed || !more_for_me)
        {
            return;
        }
        else
        {
            rt_nop();
        }
    }
}

// claim ready jobs in each core's preference order, with a live M0+ tail check
static void run_cost_aware_loop(uint32_t core)
{
    if (rt_shared.m0_skipped != 0U)
    {
        if (core == 1U)
        {
            return;
        }
        /* Zero-lock fast path when M0+ offload was gated out. */
        for (uint32_t j = 0U; j < rt_shared.job_count; ++j)
        {
            rt_job_t *job = &rt_shared.jobs[j];
            job->owner = 0U;
            job->claims = 1U;
            job->state = RT_STATE_RUNNING;
            execute_job(j, 0U);
            if (rt_shared.error[0] != 0U)
            {
                return;
            }
        }
        rt_shared.claimed_count = rt_shared.job_count;
        return;
    }

    const uint32_t n = rt_shared.job_count;
    for (;;)
    {
        if (!rt_lock_acquire(core))
        {
            return;
        }
        ++rt_shared.lock_acquires[core];

        uint32_t picked = RT_NO_JOB;
        bool m0_declined_tail = false;
        const uint32_t mask = rt_shared.ready_mask;

        for (uint32_t i = 0U; i < n; ++i)
        {
            const uint32_t j = rt_shared.queue_items[core][i];
            if (((mask >> j) & 1U) != 0U && is_eligible(j, core))
            {
                picked = j;
                break;
            }
        }

        // avoid giving M0+ a job that would outlast the estimated remaining M4 work
        if (picked != RT_NO_JOB && core == 1U)
        {
            const uint32_t t_now = rt_now_ticks();
            // include the current M4 job only if its estimated finish is still ahead
            const int32_t m4_active = (int32_t)(rt_shared.m4_active_est_end - t_now);
            const uint32_t rem_m4 =
                (m4_active > 0 ? (uint32_t)m4_active : 0U) +
                rt_shared.remaining_m4_total;
            const uint32_t m0_finish = rt_shared.jobs[picked].est_ticks[1] +
                                       rt_shared.handoff_cost_ticks;
            if (m0_finish > rem_m4)
            {
                picked = RT_NO_JOB;
                m0_declined_tail = true;
            }
        }

        if (picked != RT_NO_JOB)
        {
            if (core == 0U)
            {
                rt_shared.m4_active_est_end =
                    rt_now_ticks() + rt_shared.jobs[picked].est_ticks[0];
            }
            mark_claimed(picked, core);
        }

        const bool all_claimed = (rt_shared.claimed_count >= rt_shared.job_count);
        // keep waiting if unfinished dependencies could release more useful work
        const bool pending_deps = (rt_shared.pending_deps_jobs > 0U);
        const bool more_for_me = (picked != RT_NO_JOB) ||
                                 (!all_claimed && !m0_declined_tail &&
                                  has_unclaimed_eligible_job(core));
        rt_lock_release(core);

        if (picked != RT_NO_JOB)
        {
            execute_job(picked, core);
            if (rt_shared.error[core] != 0U)
            {
                return;
            }
            if (core == 0U)
            {
                rt_shared.m4_active_est_end = rt_now_ticks();
            }
        }
        else if (all_claimed || (m0_declined_tail && !pending_deps) ||
                 (!more_for_me && !pending_deps))
        {
            return;
        }
        else
        {
            rt_nop();
        }
    }
}

// core 0 is M4, core 1 is M0+; every claimed job runs to completion
void rt_run_core(uint32_t core)
{
    if (rt_shared.policy == RT_POLICY_M0_ONLY ||
        rt_shared.policy == RT_POLICY_M4_ONLY)
    {
        for (uint32_t j = 0U; j < rt_shared.job_count; ++j)
        {
            rt_job_t *job = &rt_shared.jobs[j];
            job->owner = (uint8_t)core;
            job->claims = 1U;
            job->state = RT_STATE_RUNNING;
            execute_job(j, core);
            if (rt_shared.error[core] != 0U)
            {
                break;
            }
        }
        rt_shared.claimed_count = rt_shared.job_count;
    }
    else if (rt_shared.policy == RT_POLICY_GREEDY)
    {
        run_greedy_loop(core);
    }
    else if (rt_shared.policy == RT_POLICY_STATIC ||
             rt_shared.policy == RT_POLICY_STATIC_AOT)
    {
        run_static_loop(core);
    }
    else if (rt_shared.policy == RT_POLICY_STEAL)
    {
        run_steal_loop(core);
    }
    else if (rt_shared.policy == RT_POLICY_COST_AWARE)
    {
        run_cost_aware_loop(core);
    }
    else
    {
        rt_shared.error[core] = 9U;
    }

    rt_dmb();
    // publish completion for this batch only after all local work has finished
    rt_shared.done_epoch[core] = rt_shared.epoch;
    rt_dmb();
}

#ifndef MCU_HOST_TEST
#if defined(CORE_NAME_CM4_0)
bool rt_notify_worker(uint32_t epoch)
{
    __DMB();
    return Cy_IPC_Drv_SendMsgWord(
               Cy_IPC_Drv_GetIpcBaseAddress(RT_NOTIFY_CHANNEL),
               1UL << RT_INTERRUPT,
               epoch) == CY_IPC_DRV_SUCCESS;
}

bool rt_worker_finished(uint32_t epoch)
{
    if (Cy_IPC_Drv_IsLockAcquired(Cy_IPC_Drv_GetIpcBaseAddress(RT_NOTIFY_CHANNEL)))
    {
        return false;
    }
    __DMB();
    return rt_shared.done_epoch[1] == epoch;
}
#else
volatile uint32_t rworker_interrupts = 0U;
volatile uint32_t rworker_clock_hz = 0U;
volatile uint32_t rworker_error = 0U;
static volatile uint32_t pending = 0U;
static uint32_t last_epoch = 0U;

static void worker_interrupt(void)
{
    Cy_IPC_Drv_ClearInterrupt(Cy_IPC_Drv_GetIntrBaseAddr(RT_INTERRUPT),
                              0U, 1UL << RT_NOTIFY_CHANNEL);
    ++rworker_interrupts;
    pending = 1U;
    __DSB();
}

bool rt_worker_init(void)
{
    memset(&rt_shared, 0, sizeof(rt_shared));
    rt_shared.guard_begin = rt_shared.guard_end = RT_GUARD;
    rworker_clock_hz = Cy_SysClk_ClkSlowGetFrequency();
    static const cy_stc_sysint_t config = {
        .intrSrc = NvicMux2_IRQn,
        .cm0pSrc = cpuss_interrupts_ipc_8_IRQn,
        .intrPriority = 2U
    };
    if (Cy_IPC_Drv_IsLockAcquired(Cy_IPC_Drv_GetIpcBaseAddress(RT_NOTIFY_CHANNEL)) ||
        Cy_IPC_Drv_IsLockAcquired(Cy_IPC_Drv_GetIpcBaseAddress(RT_CLAIM_CHANNEL)) ||
        Cy_SysInt_Init(&config, worker_interrupt) != CY_SYSINT_SUCCESS)
    {
        rworker_error = 1U;
        return false;
    }
    IPC_INTR_STRUCT_Type *irq = Cy_IPC_Drv_GetIntrBaseAddr(RT_INTERRUPT);
    Cy_IPC_Drv_ClearInterrupt(irq, 0U, 1UL << RT_NOTIFY_CHANNEL);
    Cy_IPC_Drv_SetInterruptMask(irq, 0U, 1UL << RT_NOTIFY_CHANNEL);
    NVIC_ClearPendingIRQ(NvicMux2_IRQn);
    NVIC_EnableIRQ(NvicMux2_IRQn);
    __DMB();
    rt_shared.ready = 1U;
    return true;
}

static void run_message(void)
{
    uint32_t epoch = 0U;
    IPC_STRUCT_Type *notify = Cy_IPC_Drv_GetIpcBaseAddress(RT_NOTIFY_CHANNEL);
    if (Cy_IPC_Drv_ReadMsgWord(notify, &epoch) != CY_IPC_DRV_SUCCESS)
    {
        rworker_error = 2U;
        return;
    }
    __DMB();
    if (epoch <= last_epoch || epoch != rt_shared.epoch ||
        rt_shared.job_count > RT_MAX_JOBS ||
        rt_shared.policy == RT_POLICY_M4_ONLY ||
        rt_shared.policy > RT_POLICY_STATIC_AOT ||
        rt_shared.fir_kernel[1] > 1U ||
        rt_shared.thresh_kernel[1] > 1U)
    {
        rworker_error = 3U;
        rt_shared.error[1] = 10U;
        __DMB();
        rt_shared.done_epoch[1] = epoch;
    }
    else
    {
        last_epoch = epoch;
        rt_run_core(1U);
    }
    __DMB();
    if (Cy_IPC_Drv_LockRelease(notify, CY_IPC_NO_NOTIFICATION) != CY_IPC_DRV_SUCCESS)
    {
        rworker_error = 4U;
    }
}

void rt_worker_loop(void)
{
    for (;;)
    {
        __disable_irq();
        if (pending == 0U)
        {
            __DSB();
            __WFI();
        }
        __enable_irq();
        if (pending != 0U)
        {
            pending = 0U;
            run_message();
        }
    }
}
#endif
#endif
