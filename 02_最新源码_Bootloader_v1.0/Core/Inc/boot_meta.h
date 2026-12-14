#ifndef BOOT_META_H
#define BOOT_META_H

#include "ota_shared.h"

uint8_t BootMeta_Load(OtaMeta *out);
uint8_t BootMeta_Save(const OtaMeta *meta);

#endif /* BOOT_META_H */
