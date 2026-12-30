#pragma once
// A face of a block that is not plain, kept to be drawn again (gbh_n64.cpp, MapRenderer.cpp)
#include <stdint.h>
struct N64Face
{
    const void* texture; // only while it is being kept
    uint8_t at[4][3];    // corners, in 1/64 of a block
    uint8_t uv[4][2];    // 0..255 over the 64 texels
    uint16_t tile;
    uint8_t count, colour;
    uint8_t turn;        // which way round its corners are when it is seen
    uint8_t wide, whole; // covers a little of its neighbours; to whole pixels
    uint8_t pad;
};
