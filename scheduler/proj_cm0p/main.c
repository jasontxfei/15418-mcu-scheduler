/******************************************************************************
* File Name:   main.c
*
* Description: CM0+ board startup and worker loop dispatch per APP_MODE.
*
*******************************************************************************
* Copyright 2020-2024, Cypress Semiconductor Corporation (an Infineon company) or
* an affiliate of Cypress Semiconductor Corporation.  All rights reserved.
*
* This software, including source code, documentation and related
* materials ("Software") is owned by Cypress Semiconductor Corporation
* or one of its affiliates ("Cypress") and is protected by and subject to
* worldwide patent protection (United States and foreign),
* United States copyright laws and international treaty provisions.
* Therefore, you may use this Software only as provided in the license
* agreement accompanying the software package from which you
* obtained this Software ("EULA").
* If no EULA applies, Cypress hereby grants you a personal, non-exclusive,
* non-transferable license to copy, modify, and compile the Software
* source code solely for use in connection with Cypress's
* integrated circuit products.  Any reproduction, modification, translation,
* compilation, or representation of this Software except as specified
* above is prohibited without the express written permission of Cypress.
*
* Disclaimer: THIS SOFTWARE IS PROVIDED AS-IS, WITH NO WARRANTY OF ANY KIND,
* EXPRESS OR IMPLIED, INCLUDING, BUT NOT LIMITED TO, NONINFRINGEMENT, IMPLIED
* WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE. Cypress
* reserves the right to make changes to the Software without notice. Cypress
* does not assume any liability arising out of the application or use of the
* Software or any product or circuit described in the Software. Cypress does
* not authorize its products for use in any products where a malfunction or
* failure of the Cypress product may reasonably be expected to result in
* significant property damage, injury or death ("High Risk Product"). By
* including Cypress's product in a High Risk Product, the manufacturer
* of such system or application assumes all risk of such use and in doing
* so agrees to indemnify Cypress against all liability.
*******************************************************************************/

#include "cy_pdl.h"
#include "cybsp.h"

#if MCU_RUNTIME_BENCHMARK
#include "runtime.h"

int main(void) {
  if (cybsp_init() != CY_RSLT_SUCCESS) {
    for (;;) {
    }
  }
  if (!RtWorkerInit()) {
    for (;;) {
    }
  }
  __enable_irq();
  Cy_SysEnableCM4(CY_CORTEX_M4_APPL_ADDR);
  RtWorkerLoop();
}
#elif MCU_GREEDY_BENCHMARK
#include "greedy_batch.h"

int main(void) {
  if (cybsp_init() != CY_RSLT_SUCCESS) {
    for (;;) {
    }
  }
  if (!BatchWorkerInit()) {
    for (;;) {
    }
  }
  __enable_irq();
  Cy_SysEnableCM4(CY_CORTEX_M4_APPL_ADDR);
  BatchWorkerLoop();
}
#elif MCU_DISPATCH_BENCHMARK
#include "job_mailbox.h"

int main(void) {
  if (cybsp_init() != CY_RSLT_SUCCESS) {
    for (;;) {
    }
  }
  if (!JobWorkerInit()) {
    for (;;) {
    }
  }
  __enable_irq();
  Cy_SysEnableCM4(CY_CORTEX_M4_APPL_ADDR);
  JobWorkerLoop();
}
#else
volatile uint32_t baseline_m0_ready = 0U;
volatile uint32_t baseline_m0_clock_hz = 0U;

int main(void) {
  if (cybsp_init() != CY_RSLT_SUCCESS) {
    for (;;) {
    }
  }
  __enable_irq();
  baseline_m0_clock_hz = Cy_SysClk_ClkSlowGetFrequency();
  baseline_m0_ready = 1U;
  __DSB();
  Cy_SysEnableCM4(CY_CORTEX_M4_APPL_ADDR);
  // CPU sleep only; system deep sleep would halt M4 and shared timers.
  for (;;) {
    __WFI();
  }
}
#endif
