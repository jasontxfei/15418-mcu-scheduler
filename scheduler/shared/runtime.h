#ifndef MCU_SCHEDULER_RUNTIME_H
#define MCU_SCHEDULER_RUNTIME_H

#include "fir.h"
#include "ops.h"
#include <stdbool.h>
#include <stdint.h>

#define RT_MAX_JOBS 32U
#define RT_MAX_EDGES 64U
#define RT_MAX_FIR_PLANS 8U
#define RT_MAX_REDUCE_OUT 16U
#define RT_FIR_POOL_SAMPLES 2048U
#define RT_MID_POOL_SAMPLES (RT_FIR_POOL_SAMPLES + RT_MAX_JOBS)
#define RT_MASK_POOL_SAMPLES (1024U + RT_MAX_JOBS)

#define RT_GUARD 0x52544D36U
#define RT_NOTIFY_CHANNEL 8U
#define RT_CLAIM_CHANNEL 9U
#define RT_INTERRUPT 8U
#define RT_NO_JOB UINT32_MAX

enum
{
    RT_OP_NOOP = 0,
    RT_OP_FIR = 1,
    RT_OP_THRESHOLD = 2,
    RT_OP_REDUCE = 3,
    RT_OP_FP32_BIQUAD = 4,
    RT_OP_SORT = 5
};

enum
{
    RT_CORE_M4_BIT = 1U,
    RT_CORE_M0_BIT = 2U,
    RT_CORE_ANY = 3U
};

enum
{
    RT_POLICY_M4_ONLY = 0, // sequential reference
    RT_POLICY_M0_ONLY = 1, // per-core calibration
    RT_POLICY_GREEDY = 2, // first available eligible core
    RT_POLICY_STATIC = 3, // fixed assignment planned on M4
    RT_POLICY_STEAL = 4, // local queues with work stealing
    RT_POLICY_COST_AWARE = 5, // per-core preferences and a straggler check
    RT_POLICY_STATIC_AOT = 6 // fixed assignment computed on the host
};

enum
{
    RT_STATE_UNCLAIMED = 0,
    RT_STATE_RUNNING = 1,
    RT_STATE_DONE = 2
};

typedef struct
{
    uint16_t samples;
    uint16_t input_offset;
    uint16_t output_offset;
    uint16_t aux; /* RT_OP_FIR: plan index; RT_OP_REDUCE: reduce_out index. */
    int32_t param; /* RT_OP_THRESHOLD: signed threshold value. */
    uint8_t op;
    uint8_t eligible_mask;
    uint8_t succ_start;
    uint8_t succ_count;
    volatile uint8_t state;
    volatile uint8_t owner;
    volatile uint8_t claims;
    volatile uint8_t remaining_deps;
    // predicted execution cost in common timer ticks: [0] M4, [1] M0+
    uint32_t est_ticks[2];
    volatile uint32_t start_tick;
    volatile uint32_t end_tick;
} rt_job_t;

typedef struct
{
    uint32_t guard_begin;
    volatile uint32_t ready;
    volatile uint32_t epoch;

    uint32_t policy;
    uint32_t job_count;
    uint32_t has_deps;
    uint32_t trace;
    uint32_t fir_kernel[2];
    uint32_t thresh_kernel[2];
    uint32_t wake_cost_ticks;
    uint32_t handoff_cost_ticks;
    uint32_t claim_cost_ticks;

    // bit j is set when job j is ready and has not been claimed
    volatile uint32_t ready_mask;
    volatile uint32_t claimed_count;
    volatile uint32_t done_epoch[2];
    volatile uint32_t completed[2];
    volatile uint32_t error[2];
    volatile uint32_t steals[2];
    volatile uint32_t lock_acquires[2];
    volatile uint32_t m0_skipped;
    volatile uint32_t m4_active_est_end;
    volatile uint32_t plan_ticks;
    // estimated M4 cost of unclaimed jobs; excludes the active M4 job
    volatile uint32_t remaining_m4_total;
    volatile uint32_t pending_deps_jobs;

    uint8_t initial_deps[RT_MAX_JOBS];
    uint8_t initial_refs[RT_MAX_JOBS];
    volatile uint8_t live_refs[RT_MAX_JOBS];
    uint8_t edges[RT_MAX_EDGES];
    uint8_t pred_start[RT_MAX_JOBS];
    uint8_t pred_count[RT_MAX_JOBS];
    uint8_t pred_edges[RT_MAX_EDGES];

    // static/AOT: fixed job lists; steal: deques; cost-aware: preference lists
    uint8_t queue_items[2][RT_MAX_JOBS];
    volatile uint32_t q_head[2];
    volatile uint32_t q_tail[2];
    // estimated longest remaining path, used to prioritize dependency chains
    uint32_t job_rank[RT_MAX_JOBS];

    fir_plan_t plans[RT_MAX_FIR_PLANS];
    rt_job_t jobs[RT_MAX_JOBS];
    int16_t fir_in[RT_FIR_POOL_SAMPLES];
    int32_t mid_buf[RT_MID_POOL_SAMPLES];
    uint8_t mask_buf[RT_MASK_POOL_SAMPLES];
    uint32_t reduce_out[RT_MAX_REDUCE_OUT];
    uint32_t guard_end;
} rt_shared_t;

extern rt_shared_t rt_shared;

/* Host-testable core runtime entry points.
 * Reset/prepare fills descriptors, edges, plans, and buffers while idle.
 * rt_m4_prepare_and_start() performs policy planning / queue init, wakes M0+
 * when appropriate, and returns whether M0+ was woken.
 * rt_run_core() executes the assigned policy loop on core (0 = M4, 1 = M0+). */
void rt_reset_batch_state(uint32_t policy, uint32_t fir_k4, uint32_t fir_k0,
                          uint32_t thresh_k4, uint32_t thresh_k0,
                          uint32_t trace);
void rt_load_aot_plan(const uint8_t *m4_jobs, uint32_t m4_count,
                      const uint8_t *m0_jobs, uint32_t m0_count);
bool rt_m4_prepare_and_start(uint32_t generation, bool *woke_m0_out);
void rt_run_core(uint32_t core);

#ifndef MCU_HOST_TEST
bool rt_worker_init(void);
void rt_worker_loop(void);
bool rt_notify_worker(uint32_t epoch);
bool rt_worker_finished(uint32_t epoch);
int runtime_benchmark_main(void);
#else
void rt_host_set_ticks(uint32_t ticks);
#endif

#endif
