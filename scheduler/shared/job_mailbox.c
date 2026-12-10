#include "job_mailbox.h"

#include <string.h>

#include "cy_pdl.h"

__attribute__((section(".runtime_shared"), aligned(8), used))
JobMailbox runtime_mailbox;

_Static_assert(sizeof(JobMailbox) <= 0x4000U, "mailbox exceeds shared SRAM");
_Static_assert(JOB_IPC_CHANNEL >= CY_IPC_CHAN_USER, "reserved IPC channel");

static IPC_STRUCT_Type* Channel(void) {
  return Cy_IPC_Drv_GetIpcBaseAddress(JOB_IPC_CHANNEL);
}

#if defined(CORE_NAME_CM4_0)
uint32_t JobSubmit(uint32_t operation, uint32_t samples, uint32_t sequence) {
  if (runtime_mailbox.worker_ready != 1U) {
    return kJobInvalid;
  }
  if (runtime_mailbox.state != kJobFree ||
      Cy_IPC_Drv_IsLockAcquired(Channel())) {
    return kJobBusy;
  }
  if (sequence == 0U || sequence <= runtime_mailbox.sequence ||
      samples > JOB_MAX_SAMPLES || operation > kJobOpFir ||
      (operation == kJobOpNoop && samples != 0U)) {
    return kJobInvalid;
  }
  runtime_mailbox.sequence = sequence;
  runtime_mailbox.operation = operation;
  runtime_mailbox.samples = samples;
  runtime_mailbox.result = kJobOk;
  __DMB();
  runtime_mailbox.state = kJobReady;
  __DMB();
  if (Cy_IPC_Drv_SendMsgPtr(Channel(), 1UL << JOB_IPC_INTERRUPT,
                            &runtime_mailbox) != CY_IPC_DRV_SUCCESS) {
    runtime_mailbox.state = kJobFree;
    return kJobBusy;
  }
  return kJobOk;
}

uint32_t JobTryCollect(uint32_t sequence, JobCompletion* completion) {
  if (completion == NULL) {
    return kJobInvalid;
  }
  if (Cy_IPC_Drv_IsLockAcquired(Channel())) {
    return kJobBusy;
  }
  __DMB();
  if (runtime_mailbox.state != kJobDone ||
      runtime_mailbox.sequence != sequence ||
      runtime_mailbox.guard_begin != JOB_GUARD ||
      runtime_mailbox.guard_end != JOB_GUARD) {
    return kJobInvalid;
  }
  completion->sequence = runtime_mailbox.sequence;
  completion->result = runtime_mailbox.result;
  completion->worker_ticks = runtime_mailbox.worker_ticks;
  completion->executions = runtime_mailbox.executions;
  const uint32_t result = runtime_mailbox.result;
  __DMB();
  runtime_mailbox.state = kJobFree;
  return (result == kJobOk) ? kJobOk : kJobRemoteError;
}
#else
volatile uint32_t rworker_interrupts = 0U;
volatile uint32_t rworker_sleep_entries = 0U;
volatile uint32_t rworker_clock_hz = 0U;
volatile uint32_t rworker_error = 0U;
static volatile uint32_t pending = 0U;
static uint32_t last_sequence = 0U;

static void WorkerInterrupt(void) {
  Cy_IPC_Drv_ClearInterrupt(Cy_IPC_Drv_GetIntrBaseAddr(JOB_IPC_INTERRUPT), 0U,
                            1UL << JOB_IPC_CHANNEL);
  ++rworker_interrupts;
  pending = 1U;
  __DSB();
}

bool JobWorkerInit(void) {
  memset(&runtime_mailbox, 0, sizeof(runtime_mailbox));
  runtime_mailbox.guard_begin = JOB_GUARD;
  runtime_mailbox.guard_end = JOB_GUARD;
  rworker_clock_hz = Cy_SysClk_ClkSlowGetFrequency();
  static const cy_stc_sysint_t kInterruptConfig = {
      .intrSrc = NvicMux2_IRQn,
      .cm0pSrc = cpuss_interrupts_ipc_8_IRQn,
      .intrPriority = 2U};
  if (Cy_IPC_Drv_IsLockAcquired(Channel()) ||
      Cy_SysInt_Init(&kInterruptConfig, WorkerInterrupt) != CY_SYSINT_SUCCESS) {
    rworker_error = 1U;
    return false;
  }
  IPC_INTR_STRUCT_Type* interrupt =
      Cy_IPC_Drv_GetIntrBaseAddr(JOB_IPC_INTERRUPT);
  Cy_IPC_Drv_ClearInterrupt(interrupt, 0U, 1UL << JOB_IPC_CHANNEL);
  Cy_IPC_Drv_SetInterruptMask(interrupt, 0U, 1UL << JOB_IPC_CHANNEL);
  NVIC_ClearPendingIRQ(NvicMux2_IRQn);
  NVIC_EnableIRQ(NvicMux2_IRQn);
  __DMB();
  runtime_mailbox.worker_ready = 1U;
  return true;
}

static void ExecuteOne(void) {
  void* message = NULL;
  if (Cy_IPC_Drv_ReadMsgPtr(Channel(), &message) != CY_IPC_DRV_SUCCESS) {
    rworker_error = 2U;
    return;
  }
  __DMB();
  uint32_t result = kJobOk;
  if (message != &runtime_mailbox || runtime_mailbox.state != kJobReady ||
      runtime_mailbox.sequence <= last_sequence ||
      runtime_mailbox.guard_begin != JOB_GUARD ||
      runtime_mailbox.guard_end != JOB_GUARD ||
      runtime_mailbox.samples > JOB_MAX_SAMPLES ||
      runtime_mailbox.operation > kJobOpFir) {
    result = kJobInvalid;
  }
  runtime_mailbox.state = kJobRunning;
  if (result == kJobOk && runtime_mailbox.operation == kJobOpFir) {
    uint32_t magnitude = 0U;
    const uint32_t taps = runtime_mailbox.plan.tap_count;
    if (taps == 0U || taps > FIR_MAX_TAPS) {
      result = kJobInvalid;
    } else {
      for (uint32_t k = 0U; k < taps; ++k) {
        const int32_t c = runtime_mailbox.plan.coefficients[k];
        magnitude += (uint32_t)(c < 0 ? -c : c);
      }
      if (magnitude > FIR_MAX_COEFFICIENT_L1) {
        result = kJobInvalid;
      }
    }
  }
  const uint32_t start = Cy_TCPWM_Counter_GetCounter(TCPWM0, 0U);
  if (result == kJobOk && runtime_mailbox.operation == kJobOpFir) {
    FirFilterScalar(&runtime_mailbox.plan, runtime_mailbox.input,
                    runtime_mailbox.output, runtime_mailbox.samples);
  }
  __DSB();
  runtime_mailbox.worker_ticks =
      Cy_TCPWM_Counter_GetCounter(TCPWM0, 0U) - start;
  if (result == kJobOk) {
    ++runtime_mailbox.executions;
    last_sequence = runtime_mailbox.sequence;
  }
  runtime_mailbox.result = result;
  __DMB();
  runtime_mailbox.state = kJobDone;
  __DMB();
  if (Cy_IPC_Drv_LockRelease(Channel(), CY_IPC_NO_NOTIFICATION) !=
      CY_IPC_DRV_SUCCESS) {
    rworker_error = 3U;
  }
}

void JobWorkerLoop(void) {
  for (;;) {
    // Mask interrupts across pending check to avoid lost wakeups before WFI.
    __disable_irq();
    if (pending == 0U) {
      ++rworker_sleep_entries;
      __DSB();
      __WFI();
    }
    __enable_irq();
    if (pending != 0U) {
      pending = 0U;
      ExecuteOne();
    }
  }
}
#endif
