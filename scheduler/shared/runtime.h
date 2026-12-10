#ifndef SCHEDULER_SHARED_RUNTIME_H_
#define SCHEDULER_SHARED_RUNTIME_H_

#include <stdbool.h>
#include <stdint.h>

#include "fir.h"
#include "ops.h"

// the ready mask has one bit per job, so this batch limit is also 32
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

// Supported kernel opcodes dispatched per core inside ExecuteJob.
enum {
  kRtOpNoop = 0,
  kRtOpFir = 1,
  kRtOpThreshold = 2,
  kRtOpReduce = 3,
  kRtOpFp32Biquad = 4,
  kRtOpSort = 5
};

// Bitmask controlling which cores are allowed to execute a job.
enum {
  kRtCoreM4Bit = 1U,
  kRtCoreM0Bit = 2U,
  kRtCoreAny = 3U
};

// Scheduling policy identifiers selected per benchmark batch.
enum {
  kRtPolicyM4Only = 0,
  kRtPolicyM0Only = 1,
  kRtPolicyGreedy = 2,
  kRtPolicyStatic = 3,
  kRtPolicySteal = 4,
  kRtPolicyCostAware = 5,
  kRtPolicyStaticAot = 6
};

// Per-job execution lifecycle state.
enum {
  kRtStateUnclaimed = 0,
  kRtStateRunning = 1,
  kRtStateDone = 2
};

// Descriptor and telemetry record for one task within a runtime batch.
typedef struct {
  uint16_t samples;
  uint16_t input_offset;
  uint16_t output_offset;
  uint16_t aux;   // kRtOpFir: plan index; kRtOpReduce: reduce_out index.
  int32_t param;  // kRtOpFir: halo history_len; kRtOpThreshold: threshold.
  uint8_t op;
  uint8_t eligible_mask;
  uint8_t succ_start;  // start of this job's consumer IDs in edges[].
  uint8_t succ_count;
  volatile uint8_t state;
  volatile uint8_t owner;
  volatile uint8_t claims;
  volatile uint8_t remaining_deps;
  uint32_t est_ticks[2];  // Predicted cost in timer ticks: [0]=M4, [1]=M0+.
  volatile uint32_t start_tick;
  volatile uint32_t end_tick;
} RtJob;

// Shared SRAM arena placed at the identical NOLOAD address on both cores.
typedef struct {
  uint32_t guard_begin;
  volatile uint32_t ready;
  volatile uint32_t epoch;  // batch number used to reject stale messages.

  uint32_t policy;
  uint32_t job_count;
  uint32_t has_deps;
  uint32_t trace;
  uint32_t fir_kernel[2];
  uint32_t thresh_kernel[2];
  uint32_t wake_cost_ticks;
  uint32_t handoff_cost_ticks;
  uint32_t claim_cost_ticks;

  volatile uint32_t ready_mask;  // bit j: ready and unclaimed (dynamic policies).
  volatile uint32_t claimed_count;
  volatile uint32_t done_epoch[2];
  volatile uint32_t completed[2];
  volatile uint32_t error[2];
  volatile uint32_t steals[2];
  volatile uint32_t lock_acquires[2];
  volatile uint32_t m0_skipped;
  volatile uint32_t m4_active_est_end;
  volatile uint32_t plan_ticks;
  volatile uint32_t remaining_m4_total;  // cost-aware estimate of unclaimed work.
  volatile uint32_t pending_deps_jobs;

  uint8_t initial_deps[RT_MAX_JOBS];
  uint8_t initial_refs[RT_MAX_JOBS];
  volatile uint8_t live_refs[RT_MAX_JOBS];  // unfinished consumers per producer.
  uint8_t edges[RT_MAX_EDGES];
  uint8_t pred_start[RT_MAX_JOBS];
  uint8_t pred_count[RT_MAX_JOBS];
  uint8_t pred_edges[RT_MAX_EDGES];

  // static/AOT: fixed lists; stealing: deques; cost-aware: preference lists
  // each list holds up to 32 IDs, but the whole batch still has at most 32 jobs
  uint8_t queue_items[2][RT_MAX_JOBS];
  volatile uint32_t q_head[2];
  volatile uint32_t q_tail[2];
  uint32_t job_rank[RT_MAX_JOBS];

  FirPlan plans[RT_MAX_FIR_PLANS];
  RtJob jobs[RT_MAX_JOBS];
  int16_t fir_in[RT_FIR_POOL_SAMPLES];
  int32_t mid_buf[RT_MID_POOL_SAMPLES];
  uint8_t mask_buf[RT_MASK_POOL_SAMPLES];
  uint32_t reduce_out[RT_MAX_REDUCE_OUT];
  uint32_t guard_end;
} RtSharedState;

extern RtSharedState rt_shared;

// Resets batch counters and per-job dependency state prior to launch.
void RtResetBatchState(uint32_t policy, uint32_t fir_k4, uint32_t fir_k0,
                       uint32_t thresh_k4, uint32_t thresh_k0, uint32_t trace);

// Copies host-compiled per-core job sequences into the shared queue lists.
void RtLoadAotPlan(const uint8_t* m4_jobs, uint32_t m4_count,
                   const uint8_t* m0_jobs, uint32_t m0_count);

// runs M4 setup and publishes the batch; returns false if notification fails
// woke_m0_out records the decision to wake M0+, separately from success/failure
bool RtM4PrepareAndStart(uint32_t generation, bool* woke_m0_out);

// Executes the configured policy loop on |core| (0 = M4, 1 = M0+).
void RtRunCore(uint32_t core);

#ifndef MCU_HOST_TEST
bool RtWorkerInit(void);
void RtWorkerLoop(void);
bool RtNotifyWorker(uint32_t epoch);
bool RtWorkerFinished(uint32_t epoch);
int RuntimeBenchmarkMain(void);
#else
void RtHostSetTicks(uint32_t ticks);
#endif

#endif  // SCHEDULER_SHARED_RUNTIME_H_
