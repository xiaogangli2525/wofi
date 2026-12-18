#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
bool badge_jpeg_decode(const uint8_t *data, size_t len, uint16_t *out);
