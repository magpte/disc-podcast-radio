#pragma once

#include <stddef.h>
#include <stdint.h>

int fbdev_msa_available(void);
void fbdev_msa_copy_bytes(void *dst, const void *src, size_t bytes);
void fbdev_msa_rot180_pixels(uint32_t *dst, const uint32_t *src, size_t npixels);
void fbdev_mark_all_dirty(void);
