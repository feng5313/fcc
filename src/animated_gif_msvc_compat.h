// animated_gif_msvc_compat.h — MSVC 兼容层（强制包含）
// AnimatedGIF 使用 GCC 内置 __builtin_bswap16，MSVC 用 _byteswap_ushort 替代
#pragma once
#include <stdlib.h>
#ifndef __builtin_bswap16
#define __builtin_bswap16(x) _byteswap_ushort((unsigned short)(x))
#endif
