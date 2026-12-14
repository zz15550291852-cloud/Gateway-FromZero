#ifndef OTA_SHARED_H
#define OTA_SHARED_H

#include <stddef.h>
#include <stdint.h>

/* 片内 Flash 分区（STM32F407VGT6 1024KB） */
#define OTA_BOOT_ADDR          0x08000000UL
#define OTA_BOOT_SIZE          (48UL * 1024UL)  /* Sector 0, 1, 2 */
#define OTA_META_ADDR          0x0800C000UL
#define OTA_META_SIZE          (16UL * 1024UL)  /* Sector 3 */
#define OTA_APP_ADDR           0x08010000UL
#define OTA_APP_MAX_SIZE       (512UL * 1024UL) /* Sector 4..8 内前 512KB，与外置槽对齐 */

/* W25Q16JV 外部 Flash 分区（2048KB；末尾 0x1F8000 起 32KB 仍归循环日志） */
#define OTA_EXT_SLOT_A_ADDR    0x000000UL
#define OTA_EXT_SLOT_B_ADDR    0x080000UL
#define OTA_EXT_SLOT_SIZE      (512UL * 1024UL)
#define OTA_EXT_LOG_GUARD_ADDR 0x100000UL       /* 严禁 OTA 读写越过 1MB 边界 */

/* 元数据规范 */
#define OTA_META_MAGIC         0x4F544131UL     /* "OTA1" */
#define OTA_META_SLOT_SIZE     64UL
#define OTA_META_SLOTS         (OTA_META_SIZE / OTA_META_SLOT_SIZE)
#define OTA_MAX_BOOT_TRIALS    3U

/* 网络 OTA 协议常量（小端序） */
#define OTA_NET_DEFAULT_PORT   6000U
#define OTA_NET_MAGIC_REQ      0x5241544FUL     /* "OTAR" */
#define OTA_NET_MAGIC_HDR      0x4841544FUL     /* "OTAH" */
#define OTA_NET_MAGIC_GET      0x43544547UL     /* "GETC" */
#define OTA_NET_MAGIC_DATA     0x41544144UL     /* "DATA" */
#define OTA_NET_MAGIC_DONE     0x454E4F44UL     /* "DONE" */
#define OTA_NET_MAGIC_FAIL     0x4C494146UL     /* "FAIL" */
#define OTA_NET_CHUNK_SIZE     256U
#define OTA_MIN_IMAGE_SIZE     1024UL

#define OTA_MAKE_VERSION(major, minor, patch) \
    ((((uint32_t)(major) & 0xFFUL) << 16) | (((uint32_t)(minor) & 0xFFUL) << 8) | ((uint32_t)(patch) & 0xFFUL))
#define OTA_VER_MAJOR(v) (((uint32_t)(v) >> 16) & 0xFFU)
#define OTA_VER_MINOR(v) (((uint32_t)(v) >> 8) & 0xFFU)
#define OTA_VER_PATCH(v) ((uint32_t)(v) & 0xFFU)

typedef enum
{
    OTA_STATE_IDLE         = 0,
    OTA_STATE_PENDING_COPY = 1,
    OTA_STATE_TRIAL_BOOT   = 2,
    OTA_STATE_CONFIRMED    = 3,
    OTA_STATE_ROLLBACK     = 4
} OtaState;

typedef enum
{
    OTA_ERR_NONE           = 0,
    OTA_ERR_SLOT_A_CRC     = 1,
    OTA_ERR_SLOT_A_VECTOR  = 2,
    OTA_ERR_BACKUP_FAIL    = 3,
    OTA_ERR_PROGRAM_FAIL   = 4,
    OTA_ERR_APP_VERIFY     = 5,
    OTA_ERR_TRIAL_ROLLBACK = 6,
    OTA_ERR_ROLLBACK_FAIL  = 7
} OtaError;

typedef struct __attribute__((packed, aligned(4)))
{
    uint32_t magic;
    uint32_t seq;
    uint32_t state;
    uint32_t boot_attempts;
    uint32_t active_size;
    uint32_t active_crc32;
    uint32_t active_version;
    uint32_t pending_size;
    uint32_t pending_crc32;
    uint32_t pending_version;
    uint32_t backup_size;
    uint32_t backup_crc32;
    uint32_t backup_version;
    uint32_t last_error;
    uint32_t reserved;
    uint32_t meta_crc32;
} OtaMeta;

_Static_assert(sizeof(OtaMeta) == OTA_META_SLOT_SIZE, "OtaMeta must be 64 bytes");

typedef struct __attribute__((packed))
{
    uint32_t magic;
    uint32_t version;
    uint32_t image_size;
    uint32_t image_crc32;
    uint32_t chunk_size;
    uint32_t header_crc32;
} OtaNetHeader;

_Static_assert(sizeof(OtaNetHeader) == 24U, "OtaNetHeader must be 24 bytes");

typedef struct __attribute__((packed))
{
    uint32_t magic;
    uint32_t offset;
    uint32_t length;
} OtaChunkReq;

_Static_assert(sizeof(OtaChunkReq) == 12U, "OtaChunkReq must be 12 bytes");

typedef struct __attribute__((packed))
{
    uint32_t magic;
    uint32_t offset;
    uint32_t chunk_crc32;
} OtaChunkHeader;

_Static_assert(sizeof(OtaChunkHeader) == 12U, "OtaChunkHeader must be 12 bytes");

static inline uint32_t Ota_Crc32Begin(void)
{
    return 0xFFFFFFFFUL;
}

static inline uint32_t Ota_Crc32Update(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0; i < len; ++i)
    {
        crc ^= bytes[i];
        for (uint8_t bit = 0; bit < 8U; ++bit)
        {
            uint32_t mask = 0UL - (crc & 1UL);
            crc = (crc >> 1) ^ (0xEDB88320UL & mask);
        }
    }
    return crc;
}

static inline uint32_t Ota_Crc32End(uint32_t crc)
{
    return ~crc;
}

static inline uint32_t Ota_Crc32(const void *data, size_t len)
{
    return Ota_Crc32End(Ota_Crc32Update(Ota_Crc32Begin(), data, len));
}

static inline uint32_t Ota_MetaCalcCrc(const OtaMeta *meta)
{
    return Ota_Crc32(meta, offsetof(OtaMeta, meta_crc32));
}

static inline uint8_t Ota_IsVectorTableValid(uint32_t sp, uint32_t reset_handler)
{
    if (sp < 0x20000400UL || sp > 0x20020000UL || (sp & 0x3UL) != 0UL)
    {
        return 0U;
    }
    if (reset_handler < OTA_APP_ADDR ||
        reset_handler >= (OTA_APP_ADDR + OTA_APP_MAX_SIZE) ||
        (reset_handler & 0x1UL) != 1UL)
    {
        return 0U;
    }
    return 1U;
}

static inline const char *Ota_StateName(uint32_t state)
{
    switch (state)
    {
        case OTA_STATE_IDLE:         return "IDLE";
        case OTA_STATE_PENDING_COPY: return "PENDING_COPY";
        case OTA_STATE_TRIAL_BOOT:   return "TRIAL_BOOT";
        case OTA_STATE_CONFIRMED:    return "CONFIRMED";
        case OTA_STATE_ROLLBACK:     return "ROLLBACK";
        default:                     return "UNKNOWN";
    }
}

#endif /* OTA_SHARED_H */
