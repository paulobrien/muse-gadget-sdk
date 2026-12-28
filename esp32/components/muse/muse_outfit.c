/* SPDX-License-Identifier: Apache-2.0 */
#include "muse_outfit.h"
#include <math.h>

/* Same 24 hue buckets and garment weighting as the watch's accent_pair.
 * Work from the stable RGB565 still. No framebuffer, allocation or frame loop. */
static float score(const float *votes, int h)
{
    return 2 * votes[h] + votes[(h+23)%24] + votes[(h+1)%24];
}

static uint32_t pastel(int hue, float sat)
{
    uint32_t rgb = 0;
    for (int i = 0; i < 3; ++i) {
        int distance = (hue + 24 - 8*i) % 24;
        if (distance > 12) distance = 24 - distance;
        int fade = distance < 4 ? 0 : distance > 8 ? 4 : distance - 4;
        rgb = (rgb << 8) | (unsigned)lroundf(255 * (1 - sat * fade / 4));
    }
    return rgb;
}

muse_outfit_t muse_outfit_sample(const muse_avatar_pixels_t *image, const uint8_t *alpha)
{
    if (!image || !image->pixels || image->width < 1 || image->height < 1 ||
        image->width > MUSE_AVATAR_MAX_EDGE || image->height > MUSE_AVATAR_MAX_EDGE)
        return (muse_outfit_t){0};
    float votes[24] = {0};
    for (int y = 0; y < 24; ++y) for (int x = 0; x < 24; ++x) {
        int index = ((2*y+1)*image->height/48)*image->width + (2*x+1)*image->width/48;
        if (alpha && alpha[index] < 128) continue;
        uint16_t c = image->pixels[index];
        int r = (c>>11)*255/31, g = ((c>>5)&63)*255/63, b = (c&31)*255/31;
        int high = r > g ? r : g, low = r < g ? r : g;
        if (b > high) high = b;
        if (b < low) low = b;
        int delta = high - low;
        if (high < 42 || delta < 24) continue;
        float sat = (float)delta / high;
        float hue = high == r ? (float)(g-b)/delta :
                    high == g ? 2 + (float)(b-r)/delta : 4 + (float)(r-g)/delta;
        if (hue < 0) hue += 6;
        float weight = x >= 4 && x <= 19 && y >= 12 && y <= 21 ? 3 : 1;
        if (hue > 0.09f && hue < 0.72f && sat < 0.6f && r > g && g > b) weight *= 0.15f;
        votes[(int)lroundf(4*hue)%24] += weight * sat * sat * delta;
    }
    int main = 0, second = -1;
    for (int h = 1; h < 24; ++h) if (score(votes,h) > score(votes,main)) main = h;
    if (score(votes,main) == 0) return (muse_outfit_t){0};
    for (int h = 0; h < 24; ++h) {
        int d = (h-main+24)%24;
        if (d >= 4 && d <= 20 && (second < 0 || score(votes,h) > score(votes,second))) second = h;
    }
    if (score(votes,second) < 0.12f * score(votes,main)) second = (main+4)%24;
    return (muse_outfit_t){pastel(main,0.49f), pastel(second,0.38f)};
}

static uint32_t mix(uint32_t a, uint32_t b, int percent)
{
    uint32_t out = 0;
    for (int s = 0; s < 24; s += 8)
        out |= ((((a>>s)&255)*(100-percent) + ((b>>s)&255)*percent + 50)/100)<<s;
    return out;
}

/* Only recolour known UI roles. Preserve black, the art, warnings, mute,
 * recording, charge and connection states, and QR code contrast. */
uint32_t muse_outfit_map(muse_outfit_t pair, uint32_t legacy)
{
    uint32_t main = pair.main ? pair.main : 0xb5c9df;
    uint32_t second = pair.second ? pair.second : 0xbfe6e0;
    switch (legacy) {
    case 0xa77dff: return main;
    case 0xe07bff: return second;
    case 0xd8d2ff: return mix(main, 0xffffff, 68);
    case 0xf2efff: case 0xf0edf8: return mix(main, 0xffffff, 90);
    case 0x8b84a8: return mix(main, 0xc2c9d0, 65);
    case 0x51329a: return mix(0, main, 39);
    case 0x1d1733: return mix(0, main, 21);
    case 0x140f22: return mix(0, main, 16);
    case 0x1a1530: case 0x201a35: case 0x171321: case 0x211a32:
        return mix(0x111116, main, 11);
    /* Leave room for the dimmest blue ink after RGB565 quantisation. */
    case 0x2e2552: case 0x2a2345: return mix(0x111116, main, 19);
    case 0x3a3358: case 0x3a3052: return mix(0x111116, main, 29);
    default: return legacy;
    }
}
