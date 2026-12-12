#ifndef _SHIM_SYSTEM_GRAPHICS_H
#define _SHIM_SYSTEM_GRAPHICS_H

#include "halcompat.h"

/* hardware.h 只为兼容性引入它，这里给个最小定义即可 */
typedef enum {
	HAL_PIXEL_FORMAT_RGBA_8888 = 1,
} android_pixel_format_t;

#endif