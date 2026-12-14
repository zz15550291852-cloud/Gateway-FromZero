#ifndef GATEWAY_COMMAND_H
#define GATEWAY_COMMAND_H

#include <stddef.h>
#include <stdint.h>

uint16_t ExecuteGatewayCommand(const uint8_t *text, size_t length,
                                      char *reply, size_t capacity);

#endif
