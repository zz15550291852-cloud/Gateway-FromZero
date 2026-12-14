#ifndef GATEWAY_SD_H
#define GATEWAY_SD_H

#include <stdint.h>

typedef enum
{
    SD_STATE_PROBING = 0,
    SD_STATE_ONLINE,
    SD_STATE_NO_CARD,
    SD_STATE_CLK_FAIL,
    SD_STATE_IO_ERROR
} GatewaySdState;

typedef struct
{
    GatewaySdState state;
    uint8_t clock_ok;
    uint32_t archived_id;
    uint32_t sd_pending;
    uint32_t sd_gap_count;
    uint32_t truncations;
    uint32_t io_errors;
    uint32_t free_mb;
    uint32_t total_mb;
} GatewaySdSnapshot;

uint8_t GatewaySd_Start(void);
/* 仅由 netTask 在 !FlashLog_IsBusy() 时调用，负责驱动双向有界消息通道。 */
void GatewaySd_PollFromNetTask(void);
GatewaySdSnapshot GatewaySd_GetSnapshot(void);
const char *GatewaySd_StateName(GatewaySdState state);
uint32_t GatewaySd_GetStackSpace(void);

#endif /* GATEWAY_SD_H */
