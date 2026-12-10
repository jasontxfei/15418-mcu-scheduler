#ifndef SCHEDULER_SHARED_GREEDY_BATCH_H_
#define SCHEDULER_SHARED_GREEDY_BATCH_H_

#include <stdbool.h>
#include <stdint.h>

#include "fir.h"

#define BATCH_MAX_JOBS 32U
#define BATCH_POOL_SAMPLES 2048U
#define BATCH_OUTPUT_SAMPLES (BATCH_POOL_SAMPLES + BATCH_MAX_JOBS)
#define BATCH_GUARD 0xB15418A7U
#define BATCH_NOTIFY_CHANNEL 8U
#define BATCH_CLAIM_CHANNEL 9U
#define BATCH_INTERRUPT 8U
#define BATCH_NO_JOB UINT32_MAX

enum { kBatchM4Only = 0, kBatchM0Only = 1, kBatchGreedy = 2 };
enum { kBatchUnclaimed = 0, kBatchRunning = 1, kBatchDone = 2 };

typedef struct {
  FirPlan plan;
  uint32_t samples;
  uint32_t input_offset;
  uint32_t output_offset;
  volatile uint32_t state;
  volatile uint32_t owner;
  volatile uint32_t claims;
  volatile uint32_t start_tick;
  volatile uint32_t end_tick;
} BatchJob;

// Bounded shared-SRAM FIR batch arena; IPC channel 9 protects next_job claims.
typedef struct {
  uint32_t guard_begin;
  volatile uint32_t ready;
  volatile uint32_t epoch;
  uint32_t mode;
  uint32_t job_count;
  uint32_t total_samples;
  uint32_t kernel[2];
  uint32_t trace;
  volatile uint32_t next_job;
  volatile uint32_t done_epoch[2];
  volatile uint32_t completed[2];
  volatile uint32_t error[2];
  BatchJob jobs[BATCH_MAX_JOBS];
  int16_t input[BATCH_POOL_SAMPLES];
  int32_t output[BATCH_OUTPUT_SAMPLES];
  uint32_t guard_end;
} BatchSharedState;

extern BatchSharedState greedy_shared;

bool BatchWorkerInit(void);
void BatchWorkerLoop(void);
void BatchRunCore(uint32_t core);
bool BatchNotifyWorker(uint32_t epoch);
bool BatchWorkerFinished(uint32_t epoch);
int GreedyBenchmarkMain(void);

#endif  // SCHEDULER_SHARED_GREEDY_BATCH_H_
