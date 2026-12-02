#include <platform/texture.h>
#include <cstring>

namespace pf { namespace texture {

uint32_t levelBytes(Format format, uint32_t width, uint32_t height, uint32_t level)
{
    return levelUnits(format, width, level) * levelUnits(format, height, level) * unitBytes(format);
}

uint32_t levelOffset(Format format, uint32_t width, uint32_t height, uint32_t level)
{
    uint32_t offset = 0;
    for (uint32_t l = 0; l < level; ++l)
        offset += levelBytes(format, width, height, l);
    return offset;
}

uint32_t chainBytes(Format format, uint32_t width, uint32_t height, uint32_t levels)
{
    return levelOffset(format, width, height, levels);
}

// Measured on psp2gxt output: faces of mipmapped cubes larger than 512 bytes start on 2 KB boundaries, other
// faces follow each other directly.
uint32_t faceStride(Format format, uint32_t width, uint32_t height, uint32_t levels)
{
    const uint32_t bytes = chainBytes(format, width, height, levels);
    return (levels > 1 && bytes > 512) ? (bytes + 2047) & ~2047u : bytes;
}

// Cube textures as the GPU reads them (a descriptor's mip count field is levels - 1, never the "no mips" value):
// every face is laid out as if it had every level down to 1 x 1 (block formats: a block at least), and starts on a
// 2 KB boundary when it is at least 32 x 32 (block formats, 8-bit), 16 x 16 (16- and 32-bit) or 8 x 8 (64-bit), else
// on 4 bytes. With packed faces a one-level DXT1 256 cube showed the bytes of the texture after it on the device.
uint32_t gpuCubeFaceStride(Format format, uint32_t width, uint32_t height)
{
    uint32_t bytes = 0;
    for (uint32_t w = width, h = height; w && h; w /= 2, h /= 2)
        bytes += (isBlock(format) ? ((w + 3) / 4) * ((h + 3) / 4) : w * h) * unitBytes(format);
    const uint32_t bits = isBlock(format) ? 0 : unitBytes(format) * 8;
    const bool align2k = (width >= 32 && height >= 32 && (isBlock(format) || bits <= 8))
                      || (width >= 16 && height >= 16 && (bits == 16 || bits == 32))
                      || (width >= 8 && height >= 8 && bits == 64);
    return align2k ? (bytes + 2047) & ~2047u : (bytes + 3) & ~3u;
}

uint32_t totalBytes(Format format, uint32_t width, uint32_t height, uint32_t levels, bool cube)
{
    return cube ? 5 * faceStride(format, width, height, levels) + chainBytes(format, width, height, levels)
                : chainBytes(format, width, height, levels);
}

uint32_t levelPitch(Format format, uint32_t width, uint32_t level)
{
    return levelUnits(format, width, level) * unitBytes(format);
}

namespace
{

// Spreads the low 16 bits of v to the even bits.
inline uint32_t spread(uint32_t v)
{
    v &= 0xffff;
    v = (v | (v << 8)) & 0x00ff00ff;
    v = (v | (v << 4)) & 0x0f0f0f0f;
    v = (v | (v << 2)) & 0x33333333;
    v = (v | (v << 1)) & 0x55555555;
    return v;
}

inline uint32_t log2(uint32_t v)
{
    uint32_t n = 0;
    while ((1u << n) < v)
        ++n;
    return n;
}

}

uint32_t swizzleIndex(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    const uint32_t minSize = w < h ? w : h;
    const uint32_t k = log2(minSize);
    const uint32_t mask = minSize - 1;
    const uint32_t tile = w > h ? x >> k : y >> k;
    return (tile << (2 * k)) | spread(y & mask) | (spread(x & mask) << 1);
}

namespace
{

template <uint32_t Unit>
inline void copyUnit(uint8_t* to, const uint8_t* from)
{
    memcpy(to, from, Unit);
}

// Power-of-two levels: per row the y bits and tile, per texel the x bits by incrementing over the odd bit positions.
template <uint32_t Unit, bool Swizzle>
void convertPow2(uint32_t w, uint32_t h, uint8_t* linear, const uint8_t* linearIn, uint32_t pitch, uint8_t* swizzled,
                 const uint8_t* swizzledIn)
{
    const uint32_t minSize = w < h ? w : h;
    const uint32_t k = log2(minSize);
    const uint32_t mask = minSize - 1;
    const uint32_t tileUnits = minSize * minSize;
    const uint32_t xBits = 0xAAAAAAAAu & (tileUnits - 1);
    for (uint32_t y = 0; y < h; ++y)
    {
        const size_t rowOffset = size_t(y) * pitch;
        const uint32_t yPart = spread(y & mask) | (w > h ? 0 : (y >> k) << (2 * k));
        for (uint32_t x0 = 0; x0 < w; x0 += minSize)
        {
            const uint32_t tile = yPart | (w > h ? (x0 >> k) << (2 * k) : 0);
            uint32_t xPart = 0;
            for (uint32_t x = x0; x < x0 + minSize; ++x)
            {
                const size_t s = size_t(tile | xPart) * Unit;
                const size_t l = rowOffset + size_t(x) * Unit;
                if (Swizzle)
                    copyUnit<Unit>(swizzled + s, linearIn + l);
                else
                    copyUnit<Unit>(linear + l, swizzledIn + s);
                xPart = ((xPart | ~xBits) + 1) & xBits;
            }
        }
    }
}

template <bool Swizzle>
bool convertFast(uint32_t unit, uint32_t w, uint32_t h, uint8_t* linear, const uint8_t* linearIn, uint32_t pitch,
                 uint8_t* swizzled, const uint8_t* swizzledIn)
{
    if ((w & (w - 1)) || (h & (h - 1)))
        return false;
    switch (unit)
    {
    case 4: convertPow2<4, Swizzle>(w, h, linear, linearIn, pitch, swizzled, swizzledIn); return true;
    case 8: convertPow2<8, Swizzle>(w, h, linear, linearIn, pitch, swizzled, swizzledIn); return true;
    case 16: convertPow2<16, Swizzle>(w, h, linear, linearIn, pitch, swizzled, swizzledIn); return true;
    default: return false;
    }
}

}

void swizzleLevel(Format format, uint32_t width, uint32_t height, uint32_t level, const void* src, uint32_t pitch,
                  void* dst)
{
    const uint32_t w = levelUnits(format, width, level), h = levelUnits(format, height, level);
    const uint32_t unit = unitBytes(format);
    const uint8_t* in = static_cast<const uint8_t*>(src);
    uint8_t* out = static_cast<uint8_t*>(dst);
    if (convertFast<true>(unit, w, h, nullptr, in, pitch, out, nullptr))
        return;
    for (uint32_t y = 0; y < h; ++y)
    {
        const uint8_t* row = in + size_t(y) * pitch;
        for (uint32_t x = 0; x < w; ++x)
            memcpy(out + size_t(swizzleIndex(x, y, w, h)) * unit, row + size_t(x) * unit, unit);
    }
}

void unswizzleLevel(Format format, uint32_t width, uint32_t height, uint32_t level, const void* src, void* dst,
                    uint32_t pitch)
{
    const uint32_t w = levelUnits(format, width, level), h = levelUnits(format, height, level);
    const uint32_t unit = unitBytes(format);
    const uint8_t* in = static_cast<const uint8_t*>(src);
    uint8_t* out = static_cast<uint8_t*>(dst);
    if (convertFast<false>(unit, w, h, out, nullptr, pitch, nullptr, in))
        return;
    for (uint32_t y = 0; y < h; ++y)
    {
        uint8_t* row = out + size_t(y) * pitch;
        for (uint32_t x = 0; x < w; ++x)
            memcpy(row + size_t(x) * unit, in + size_t(swizzleIndex(x, y, w, h)) * unit, unit);
    }
}

namespace
{

inline uint32_t rgb565(uint16_t c)
{
    const uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    return ((r << 3) | (r >> 2)) | ((g << 2) | (g >> 4)) << 8 | ((b << 3) | (b >> 2)) << 16;
}

inline uint32_t mix(uint32_t a, uint32_t b, uint32_t wa, uint32_t wb, uint32_t d)
{
    uint32_t out = 0;
    for (uint32_t shift = 0; shift < 24; shift += 8)
        out |= ((((a >> shift) & 255) * wa + ((b >> shift) & 255) * wb) / d) << shift;
    return out;
}

// Colours of a BC1 colour block (alpha set); 3-colour mode with transparent black only when allowed.
void blockColors(const uint8_t* block, bool threeColor, uint32_t colors[4])
{
    const uint16_t c0 = uint16_t(block[0] | block[1] << 8), c1 = uint16_t(block[2] | block[3] << 8);
    const uint32_t a = rgb565(c0), b = rgb565(c1);
    colors[0] = a | 0xff000000u;
    colors[1] = b | 0xff000000u;
    if (c0 > c1 || !threeColor)
    {
        colors[2] = mix(a, b, 2, 1, 3) | 0xff000000u;
        colors[3] = mix(a, b, 1, 2, 3) | 0xff000000u;
    }
    else
    {
        colors[2] = mix(a, b, 1, 1, 2) | 0xff000000u;
        colors[3] = 0;
    }
}

}

void decodeLevel(Format format, uint32_t width, uint32_t height, uint32_t level, const void* src, uint32_t pitch,
                 uint32_t* rgba)
{
    const uint32_t w = levelDim(width, level), h = levelDim(height, level);
    const uint8_t* in = static_cast<const uint8_t*>(src);
    if (format == FormatARGB8888)
    {
        for (uint32_t y = 0; y < h; ++y)
        {
            const uint8_t* row = in + size_t(y) * pitch;
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint8_t* p = row + x * 4;
                rgba[size_t(y) * w + x] = uint32_t(p[2]) | uint32_t(p[1]) << 8 | uint32_t(p[0]) << 16 | uint32_t(p[3]) << 24;
            }
        }
        return;
    }
    if (!isBlock(format))
        return;
    const uint32_t bw = levelUnits(format, width, level), bh = levelUnits(format, height, level);
    for (uint32_t by = 0; by < bh; ++by)
    {
        for (uint32_t bx = 0; bx < bw; ++bx)
        {
            const uint8_t* block = in + size_t(by) * pitch + size_t(bx) * unitBytes(format);
            const uint8_t* color = format == FormatBC1 ? block : block + 8;
            uint32_t alphas[8] = {};
            uint64_t alphaBits = 0;
            if (format == FormatBC3)
            {
                const uint32_t a0 = block[0], a1 = block[1];
                alphas[0] = a0;
                alphas[1] = a1;
                for (uint32_t k = 1; k < 7; ++k)
                    alphas[k + 1] = a0 > a1 ? ((7 - k) * a0 + k * a1) / 7 : k < 5 ? ((5 - k) * a0 + k * a1) / 5 : 0;
                if (a0 <= a1)
                    alphas[7] = 255;
                for (uint32_t k = 0; k < 6; ++k)
                    alphaBits |= uint64_t(block[2 + k]) << (8 * k);
            }
            uint32_t colors[4];
            blockColors(color, format == FormatBC1, colors);
            const uint32_t bits = uint32_t(color[4]) | uint32_t(color[5]) << 8 | uint32_t(color[6]) << 16
                                | uint32_t(color[7]) << 24;
            for (uint32_t py = 0; py < 4; ++py)
            {
                for (uint32_t px = 0; px < 4; ++px)
                {
                    const uint32_t x = bx * 4 + px, y = by * 4 + py;
                    if (x >= w || y >= h)
                        continue;
                    const uint32_t i = py * 4 + px;
                    uint32_t c = colors[(bits >> (2 * i)) & 3];
                    if (format == FormatBC2)
                    {
                        const uint32_t a4 = (block[i / 2] >> ((i & 1) * 4)) & 15;
                        c = (c & 0x00ffffffu) | (a4 * 17) << 24;
                    }
                    else if (format == FormatBC3)
                    {
                        c = (c & 0x00ffffffu) | alphas[(alphaBits >> (3 * i)) & 7] << 24;
                    }
                    rgba[size_t(y) * w + x] = c;
                }
            }
        }
    }
}

uint8_t minAlpha(Format format, uint32_t width, uint32_t height, uint32_t level, const void* src, uint32_t pitch)
{
    const uint32_t w = levelDim(width, level), h = levelDim(height, level);
    const uint8_t* in = static_cast<const uint8_t*>(src);
    uint32_t lowest = 255;
    if (format == FormatARGB8888)
    {
        for (uint32_t y = 0; y < h && lowest; ++y)
        {
            const uint8_t* row = in + size_t(y) * pitch;
            for (uint32_t x = 0; x < w; ++x)
                lowest = row[x * 4 + 3] < lowest ? row[x * 4 + 3] : lowest;
        }
        return uint8_t(lowest);
    }
    if (!isBlock(format))
        return 0;
    const uint32_t bw = levelUnits(format, width, level), bh = levelUnits(format, height, level);
    for (uint32_t by = 0; by < bh && lowest; ++by)
    {
        for (uint32_t bx = 0; bx < bw && lowest; ++bx)
        {
            const uint8_t* block = in + size_t(by) * pitch + size_t(bx) * unitBytes(format);
            const uint8_t* color = format == FormatBC1 ? block : block + 8;
            const uint16_t c0 = uint16_t(color[0] | color[1] << 8), c1 = uint16_t(color[2] | color[3] << 8);
            const bool threeColor = format == FormatBC1 && c0 <= c1;
            const uint32_t bits = uint32_t(color[4]) | uint32_t(color[5]) << 8 | uint32_t(color[6]) << 16
                                | uint32_t(color[7]) << 24;
            uint32_t alphas[8] = {};
            uint64_t alphaBits = 0;
            if (format == FormatBC3)
            {
                const uint32_t a0 = block[0], a1 = block[1];
                alphas[0] = a0;
                alphas[1] = a1;
                for (uint32_t k = 1; k < 7; ++k)
                    alphas[k + 1] = a0 > a1 ? ((7 - k) * a0 + k * a1) / 7 : k < 5 ? ((5 - k) * a0 + k * a1) / 5 : 0;
                if (a0 <= a1)
                    alphas[7] = 255;
                for (uint32_t k = 0; k < 6; ++k)
                    alphaBits |= uint64_t(block[2 + k]) << (8 * k);
            }
            for (uint32_t i = 0; i < 16; ++i)
            {
                if (bx * 4 + (i & 3) >= w || by * 4 + (i >> 2) >= h)
                    continue;
                uint32_t a = 255;
                if (format == FormatBC2)
                    a = ((block[i / 2] >> ((i & 1) * 4)) & 15) * 17;
                else if (format == FormatBC3)
                    a = alphas[(alphaBits >> (3 * i)) & 7];
                else if (threeColor && ((bits >> (2 * i)) & 3) == 3)
                    a = 0;
                lowest = a < lowest ? a : lowest;
            }
        }
    }
    return uint8_t(lowest);
}

}}
