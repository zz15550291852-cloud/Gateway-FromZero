#include "gateway_display.h"
#include "gateway_diagnostics.h"
#include "gateway_rtc.h"
#include "gateway_sd.h"
#include "cmsis_os.h"
#include <stdio.h>
#include <string.h>

#define OLED_ADDRESS (0x3CU << 1)
#define OLED_ROWS 8U
#define OLED_COLUMNS 21U
#define OLED_WIDTH 128U

/* 5×7 字形按列保存。状态页只需要字母、数字和少量标点。 */
static const uint8_t letters[26][5] = {
    {0x7E,0x11,0x11,0x11,0x7E}, {0x7F,0x49,0x49,0x49,0x36},
    {0x3E,0x41,0x41,0x41,0x22}, {0x7F,0x41,0x41,0x22,0x1C},
    {0x7F,0x49,0x49,0x49,0x41}, {0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A}, {0x7F,0x08,0x08,0x08,0x7F},
    {0x00,0x41,0x7F,0x41,0x00}, {0x20,0x40,0x41,0x3F,0x01},
    {0x7F,0x08,0x14,0x22,0x41}, {0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F}, {0x7F,0x04,0x08,0x10,0x7F},
    {0x3E,0x41,0x41,0x41,0x3E}, {0x7F,0x09,0x09,0x09,0x06},
    {0x3E,0x41,0x51,0x21,0x5E}, {0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7F,0x01,0x01},
    {0x3F,0x40,0x40,0x40,0x3F}, {0x1F,0x20,0x40,0x20,0x1F},
    {0x7F,0x20,0x18,0x20,0x7F}, {0x63,0x14,0x08,0x14,0x63},
    {0x03,0x04,0x78,0x04,0x03}, {0x61,0x51,0x49,0x45,0x43},
};

static const uint8_t digits[10][5] = {
    {0x3E,0x51,0x49,0x45,0x3E}, {0x00,0x42,0x7F,0x40,0x00},
    {0x62,0x51,0x49,0x49,0x46}, {0x22,0x41,0x49,0x49,0x36},
    {0x18,0x14,0x12,0x7F,0x10}, {0x2F,0x49,0x49,0x49,0x31},
    {0x3E,0x49,0x49,0x49,0x32}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x26,0x49,0x49,0x49,0x3E},
};

static osThreadId_t display_task;

static const uint8_t *Glyph(char character)
{
    static const uint8_t space[5] = {0};
    static const uint8_t colon[5] = {0,0x36,0x36,0,0};
    static const uint8_t dash[5] = {0x08,0x08,0x08,0x08,0x08};
    static const uint8_t underscore[5] = {0x40,0x40,0x40,0x40,0x40};
    static const uint8_t dot[5] = {0x00,0x60,0x60,0x00,0x00};
    if (character >= 'a' && character <= 'z') character -= 'a' - 'A';
    if (character >= 'A' && character <= 'Z') return letters[character - 'A'];
    if (character >= '0' && character <= '9') return digits[character - '0'];
    if (character == ':') return colon;
    if (character == '-') return dash;
    if (character == '_') return underscore;
    if (character == '.') return dot;
    return space;
}

typedef char DisplayRows[OLED_ROWS][OLED_COLUMNS + 1U];

static void FormatRows(DisplayRows rows)
{
    const GatewayDiagnosticSnapshot state = GatewayDiagnostics_GetSnapshot();
    const GatewayRtcStatus rtc = GatewayRtc_GetStatus();
    const char *link = state.link == GATEWAY_LINK_UP ? "UP  " :
                       state.link == GATEWAY_LINK_DOWN ? "DOWN" : "----";
    const char *mqtt = state.mqtt_online ? "ON" : "OFF";
    const char *reason = state.mqtt_fault ? state.mqtt_fault : "NONE";

    snprintf(rows[0], sizeof(rows[0]), "LINK:%s MQTT:%s", link, mqtt);
    char line[40];
    if (rtc.time_valid)
    {
        GatewayDateTime dt;
        GatewayRtc_UtcToDateTime(rtc.utc_sec + 8UL * 3600UL, &dt);
        snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u",
                 (unsigned int)(dt.year % 10000U), (unsigned int)(dt.month % 100U),
                 (unsigned int)(dt.day % 100U), (unsigned int)(dt.hour % 100U),
                 (unsigned int)(dt.minute % 100U), (unsigned int)(dt.second % 100U));
    }
    else
    {
        snprintf(line, sizeof(line), "TIME: %s",
                 rtc.lse_ready ? "UNSYNC" : "LSE_FAIL");
    }
    snprintf(rows[1], sizeof(rows[1]), "%.*s", (int)OLED_COLUMNS, line);

    snprintf(line, sizeof(line), "RST:%.7s B:%u W:%u",
             state.reset_cause, (unsigned int)state.boot_count,
             (unsigned int)state.iwdg_reset_count);
    snprintf(rows[2], sizeof(rows[2]), "%.*s", (int)OLED_COLUMNS, line);
    snprintf(rows[3], sizeof(rows[3]), "LAST: %.15s", reason);
    GatewaySdSnapshot sd = GatewaySd_GetSnapshot();
    snprintf(line, sizeof(line), "FL:%lu SD:%s",
             (unsigned long)state.flash_pending, GatewaySd_StateName(sd.state));
    snprintf(rows[4], sizeof(rows[4]), "%.*s", (int)OLED_COLUMNS, line);
    memcpy(rows[5], "STACK MIN FREE BYTES", sizeof("STACK MIN FREE BYTES"));
    if (state.stack_ready)
    {
        snprintf(rows[6], sizeof(rows[6]), "LED:%lu SAMPLE:%lu",
                 (unsigned long)state.led_stack, (unsigned long)state.sample_stack);
        snprintf(rows[7], sizeof(rows[7]), "NET:%lu WDG:%lu",
                 (unsigned long)state.network_stack, (unsigned long)state.watchdog_stack);
    }
    else
    {
        memcpy(rows[6], "MEASURING", sizeof("MEASURING"));
    }
}

/* 当 I2C1 因电源毛刺或从机锁死在 BUSY/拉低 SDA 时，发送 9-SCL 脉冲 + STOP 并复位外设。 */
static void RecoverI2cBus(I2C_HandleTypeDef *bus)
{
    if (bus == NULL || bus->Instance != I2C1)
    {
        return;
    }

    (void)HAL_I2C_DeInit(bus);

    __HAL_RCC_GPIOB_CLK_ENABLE();
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8 | GPIO_PIN_9, GPIO_PIN_SET);
    GPIO_InitTypeDef gpio = {0};
    gpio.Pin = GPIO_PIN_8 | GPIO_PIN_9;
    gpio.Mode = GPIO_MODE_OUTPUT_OD;
    gpio.Pull = GPIO_PULLUP;
    gpio.Speed = GPIO_SPEED_FREQ_LOW;
    HAL_GPIO_Init(GPIOB, &gpio);

    for (uint8_t pulse = 0U; pulse < 9U; ++pulse)
    {
        if (HAL_GPIO_ReadPin(GPIOB, GPIO_PIN_9) == GPIO_PIN_SET)
        {
            break;
        }
        HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_RESET);
        osDelay(1U);
        HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_SET);
        osDelay(1U);
    }

    /* 构造完整 STOP 条件：SCL=0 -> SDA=0 -> SCL=1 -> SDA=1。 */
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_RESET);
    osDelay(1U);
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_9, GPIO_PIN_RESET);
    osDelay(1U);
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_SET);
    osDelay(1U);
    HAL_GPIO_WritePin(GPIOB, GPIO_PIN_9, GPIO_PIN_SET);
    osDelay(1U);

    __HAL_RCC_I2C1_FORCE_RESET();
    osDelay(1U);
    __HAL_RCC_I2C1_RELEASE_RESET();

    (void)HAL_I2C_Init(bus);
}

static HAL_StatusTypeDef Send(I2C_HandleTypeDef *bus, uint8_t *data, uint16_t length)
{
    return HAL_I2C_Master_Transmit(bus, OLED_ADDRESS, data, length, 60U);
}

static HAL_StatusTypeDef InitDisplay(I2C_HandleTypeDef *bus)
{
    uint8_t commands[] = {
        0x00, 0xAE, 0xD5, 0x80, 0xA8, 0x3F, 0xD3, 0x00, 0x40,
        0x8D, 0x14, 0x20, 0x02, 0xA1, 0xC8, 0xDA, 0x12,
        0x81, 0x7F, 0xD9, 0xF1, 0xDB, 0x30, 0xA4, 0xA6, 0x2E,
    };
    return Send(bus, commands, sizeof(commands));
}

static HAL_StatusTypeDef WriteRow(I2C_HandleTypeDef *bus, uint8_t row, const char *text)
{
    uint8_t position[] = {0x00, (uint8_t)(0xB0U | row), 0x00, 0x10};
    uint8_t pixels[OLED_WIDTH + 1U] = {0x40};

    for (uint8_t column = 0; column < OLED_COLUMNS && text[column]; ++column)
    {
        memcpy(&pixels[1U + column * 6U], Glyph(text[column]), 5U);
    }
    HAL_StatusTypeDef status = Send(bus, position, sizeof(position));
    if (status != HAL_OK) return status;
    return Send(bus, pixels, sizeof(pixels));
}

static void Display_Run(void *argument)
{
    I2C_HandleTypeDef *bus = argument;
    static DisplayRows previous;
    uint8_t initialized = 0;

    memset(previous, 0, sizeof(previous));

    /* 给屏幕留上电时间，I²C 访问全部在此任务中完成。 */
    osDelay(200);
    for (;;)
    {
        const uint8_t redraw = !initialized;
        if (redraw)
        {
            if (__HAL_I2C_GET_FLAG(bus, I2C_FLAG_BUSY) != RESET)
            {
                RecoverI2cBus(bus);
            }
            initialized = InitDisplay(bus) == HAL_OK;
            if (!initialized)
            {
                RecoverI2cBus(bus);
                initialized = InitDisplay(bus) == HAL_OK;
            }
        }
        if (initialized)
        {
            DisplayRows rows = {{0}};
            FormatRows(rows);
            for (uint8_t row = 0; row < OLED_ROWS; ++row)
            {
                if (redraw || memcmp(rows[row], previous[row], sizeof(rows[row])) != 0)
                {
                    if (WriteRow(bus, row, rows[row]) != HAL_OK)
                    {
                        initialized = 0;
                        break;
                    }
                    memcpy(previous[row], rows[row], sizeof(rows[row]));
                }
            }
            if (redraw && initialized)
            {
                uint8_t on[] = {0x00, 0xAF};
                initialized = Send(bus, on, sizeof(on)) == HAL_OK;
            }
            if (!initialized)
            {
                memset(previous, 0, sizeof(previous));
                RecoverI2cBus(bus);
            }
        }
        osDelay(1000);
    }
}

uint8_t GatewayDisplay_Start(I2C_HandleTypeDef *bus)
{
    static const osThreadAttr_t attributes = {
        .name = "displayTask",
        .stack_size = 2048U,
        .priority = osPriorityLow,
    };
    display_task = osThreadNew(Display_Run, bus, &attributes);
    return display_task != NULL;
}

uint32_t GatewayDisplay_GetStackSpace(void)
{
    return display_task != NULL ? osThreadGetStackSpace(display_task) : 0U;
}
