#ifndef SCHEDULER_SHARED_JOB_MAILBOX_H_
#define SCHEDULER_SHARED_JOB_MAILBOX_H_

#include <stdbool.h>
#include <stdint.h>

#include "fir.h"

#define JOB_MAX_SAMPLES 1024U
#define JOB_IPC_CHANNEL 8U
#define JOB_IPC_INTERRUPT 8U
#define JOB_GUARD 0xA15418B6U

enum { kJobFree = 0, kJobReady = 1, kJobRunning = 2, kJobDone = 3 };
enum { kJobOpNoop = 0, kJobOpFir = 1 };
enum { kJobOk = 0, kJobBusy = 1, kJobInvalid = 2, kJobRemoteError = 3 };

// Single-producer (M4), single-worker (M0+) shared-SRAM mailbox placed in the
// NOLOAD .runtime_shared region on both cores. Hardware IPC locks and memory
// barriers enforce publication ordering across cores.
typedef struct {
  uint32_t guard_begin;
  volatile uint32_t state;
  volatile uint32_t worker_ready;
  uint32_t sequence;
  uint32_t operation;
  uint32_t samples;
  uint32_t result;
  uint32_t worker_ticks;
  volatile uint32_t executions;
  FirPlan plan;
  int16_t input[JOB_MAX_SAMPLES];
  int32_t output[JOB_MAX_SAMPLES];
  uint32_t guard_end;
} JobMailbox;

typedef struct {
  uint32_t sequence;
  uint32_t result;
  uint32_t worker_ticks;
  uint32_t executions;
} JobCompletion;

extern JobMailbox runtime_mailbox;

// Submits one request while kJobFree; |sequence| must be strictly increasing.
uint32_t JobSubmit(uint32_t operation, uint32_t samples, uint32_t sequence);

// Non-blocking completion check for |sequence|; returns kJobBusy if active.
uint32_t JobTryCollect(uint32_t sequence, JobCompletion* completion);

// M0+ initialization and background-sleep worker loop.
bool JobWorkerInit(void);
void JobWorkerLoop(void);

#endif  // SCHEDULER_SHARED_JOB_MAILBOX_H_
