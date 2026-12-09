#pragma once

#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define SDIO_PROBE_MAGIC       0x53444950u
#define SDIO_PROBE_FAULT_SLOTS 64u
#define SDIO_PROBE_CARD_REGS   14u

enum sdio_probe_outcome
{
    SDIO_PROBE_SEMA_TIMEOUT = 1,
    SDIO_PROBE_ERROR_FLAGS  = 2,
    SDIO_PROBE_STATE_WAIT   = 3,
};

typedef struct
{
    uint32_t tick_ms;
    uint32_t cmd53_arg;
    uint32_t sta_isr;
    uint32_t sta_after;
    uint32_t resp1;
    uint32_t dcount_isr;
    uint32_t abort_resp;
    uint32_t abort_sta;
    uint32_t elapsed_cycles;
    uint16_t length;
    uint8_t  attempt;
    uint8_t  outcome;
} sdio_probe_fault_t;

typedef struct
{
    uint32_t magic;
    uint32_t ok[3][2][2];
    uint32_t failed[3][2][2];
    uint32_t cmd52_failed;
    uint32_t cmd52_last_error;
    uint32_t faults_recorded;
    sdio_probe_fault_t faults[SDIO_PROBE_FAULT_SLOTS];
    uint32_t card_snapshot_requested;
    uint32_t card_snapshots;
    uint32_t card_read_failures;
    uint32_t card_regs[SDIO_PROBE_CARD_REGS];
    uint32_t avd_below;
    uint32_t avd_recovered;
    uint32_t avd_last_tick_ms;
    uint32_t wlan_log_requested;
} sdio_probe_t;

extern volatile sdio_probe_t sdio_probe;

void sdio_probe_init(void);

#if defined(__cplusplus)
}
#endif
