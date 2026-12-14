TARGET = Gateway_Bootloader
BUILD_DIR = build

HAL_DIR = ../Gateway_FromZero/Drivers/STM32F4xx_HAL_Driver
CMSIS_DIR = ../Gateway_FromZero/Drivers/CMSIS

CC = arm-none-eabi-gcc
AS = arm-none-eabi-gcc -x assembler-with-cpp
OBJCOPY = arm-none-eabi-objcopy
SIZE = arm-none-eabi-size

MCU = -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard

DEFS = -DUSE_HAL_DRIVER -DSTM32F407xx

INCLUDES = \
	-ICore/Inc \
	-I$(HAL_DIR)/Inc \
	-I$(HAL_DIR)/Inc/Legacy \
	-I$(CMSIS_DIR)/Device/ST/STM32F4xx/Include \
	-I$(CMSIS_DIR)/Include

CFLAGS = $(MCU) $(DEFS) $(INCLUDES) -std=gnu11 -Os -ffunction-sections -fdata-sections -Wall -Wextra -MMD -MP
ASFLAGS = $(MCU) -c
LDFLAGS = $(MCU) -TSTM32F407VGTX_BOOT.ld --specs=nano.specs --specs=nosys.specs -Wl,-Map=$(BUILD_DIR)/$(TARGET).map,--cref -Wl,--gc-sections -static

C_SOURCES = \
	Core/Src/main.c \
	Core/Src/stm32f4xx_it.c \
	Core/Src/stm32f4xx_hal_msp.c \
	Core/Src/system_stm32f4xx.c \
	Core/Src/syscalls.c \
	Core/Src/sysmem.c \
	Core/Src/boot_flash.c \
	Core/Src/boot_meta.c \
	$(HAL_DIR)/Src/stm32f4xx_hal.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_cortex.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_dma.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_dma_ex.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_exti.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_flash.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_flash_ex.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_gpio.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_iwdg.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_pwr.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_pwr_ex.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_rcc.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_rcc_ex.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_spi.c \
	$(HAL_DIR)/Src/stm32f4xx_hal_uart.c

ASM_SOURCES = Core/Startup/startup_stm32f407vgtx.s

OBJECTS = $(addprefix $(BUILD_DIR)/,$(notdir $(C_SOURCES:.c=.o)))
vpath %.c $(sort $(dir $(C_SOURCES)))
OBJECTS += $(addprefix $(BUILD_DIR)/,$(notdir $(ASM_SOURCES:.s=.o)))
vpath %.s $(sort $(dir $(ASM_SOURCES)))

all: $(BUILD_DIR)/$(TARGET).elf $(BUILD_DIR)/$(TARGET).bin

$(BUILD_DIR):
	mkdir "$@"

$(BUILD_DIR)/%.o: %.c Makefile | $(BUILD_DIR)
	$(CC) -c $(CFLAGS) -Wa,-a,-ad,-alms=$(BUILD_DIR)/$(notdir $(<:.c=.lst)) $< -o $@

$(BUILD_DIR)/%.o: %.s Makefile | $(BUILD_DIR)
	$(AS) -c $(ASFLAGS) $< -o $@

$(BUILD_DIR)/$(TARGET).elf: $(OBJECTS) Makefile STM32F407VGTX_BOOT.ld
	$(CC) $(OBJECTS) $(LDFLAGS) -o $@
	$(SIZE) $@

$(BUILD_DIR)/$(TARGET).bin: $(BUILD_DIR)/$(TARGET).elf
	$(OBJCOPY) -O binary -S $< $@

clean:
	rm -rf $(BUILD_DIR)

-include $(wildcard $(BUILD_DIR)/*.d)
