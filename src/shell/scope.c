#include "scope.h"

#include <math.h>
#include <string.h>

#define DOTS_X  (2u * SCOPE_COLS) /* a Braille character is 2 x 4 dots */
#define DOTS_Y  (4u * SCOPE_ROWS)
#define TAPS    8                 /* on each side of the interpolated point */
#define PI_F    3.14159265f
#define SILENCE 16                /* peak to peak: below one 12-bit DAC step */

static uint8_t s_cell[SCOPE_ROWS][SCOPE_COLS]; /* Braille dot masks */
static bool    s_mark[SCOPE_COLS];

/*
 * Band-limited interpolation (Hann-windowed sinc): straight lines between
 * samples would turn a 10 kHz sine into an irregular triangle.
 */
static float value_at(const int16_t *x, uint32_t n, float t)
{
    int32_t i = (int32_t)floorf(t);
    float   f = t - (float)i;
    if (i < TAPS - 1 || i + TAPS >= (int32_t)n || f < 1e-4f) {
        i = i < 0 ? 0 : (i >= (int32_t)n ? (int32_t)n - 1 : i);
        return (float)x[i];
    }
    float s = sinf(PI_F * f) / PI_F; /* sin(pi (f - k)) = +-sin(pi f) */
    float sum = 0.0f, norm = 0.0f;
    for (int32_t k = 1 - TAPS; k <= TAPS; k++) {
        float d = f - (float)k;
        float w = s / d * (0.5f + 0.5f * cosf(PI_F * d / (float)TAPS));
        w = (k & 1) ? -w : w;
        sum  += w * (float)x[i + k];
        norm += w;
    }
    return sum / norm;
}

void scope_analyse(const int16_t *x, uint32_t n, scope_info_t *info)
{
    int32_t lo = x[0], hi = x[0];
    int64_t sum = 0, squares = 0;
    for (uint32_t i = 0; i < n; i++) {
        int32_t v = x[i];
        lo = v < lo ? v : lo;
        hi = v > hi ? v : hi;
        sum += v;
        squares += (int64_t)v * v;
    }
    float mean = (float)sum / (float)n;
    float var  = (float)squares / (float)n - mean * mean;

    memset(info, 0, sizeof(*info));
    info->min = lo;
    info->max = hi;
    info->rms = var > 0.0f ? sqrtf(var) : 0.0f;
    if (hi - lo < SILENCE) {
        return;
    }

    /* Rising edges through the middle, confirmed by a hysteresis */
    float mid  = 0.5f * (float)(lo + hi);
    float hyst = (float)(hi - lo) / 16.0f;
    float edge = 0.0f, first = 0.0f, last = 0.0f, shortest = 1e9f, longest = 0.0f;
    uint32_t edges = 0;
    bool armed = false, crossed = false;
    for (uint32_t i = TAPS; i + TAPS < n; i++) {
        float a = (float)x[i - 1u] - mid;
        float b = (float)x[i] - mid;
        if (b < -hyst) {
            armed = true;
            crossed = false;
        }
        if (armed && a < 0.0f && b >= 0.0f) {
            edge = (float)(i - 1u) + a / (a - b);
            crossed = true;
        }
        if (crossed && b > hyst) {
            if (edges++ == 0u) {
                first = edge;
            } else {
                shortest = fminf(shortest, edge - last);
                longest  = fmaxf(longest, edge - last);
            }
            last = edge;
            armed = false;
            crossed = false;
        }
    }
    if (edges == 0u) {
        return;
    }
    info->triggered = true;
    if (edges >= 3u) {
        float period = (last - first) / (float)(edges - 1u);
        if (longest - shortest < 0.05f * period + 0.3f) {
            info->period = period;
        }
    }

    /* Refine the trigger point, so that the picture does not shake */
    float a = floorf(first), b = a + 1.0f;
    for (uint32_t i = 0; i < 8u; i++) {
        float m = 0.5f * (a + b);
        if (value_at(x, n, m) < mid) {
            a = m;
        } else {
            b = m;
        }
    }
    info->trigger = 0.5f * (a + b);
}

static int32_t dot_row(float v, float full)
{
    float y = (1.0f - v / full) * 0.5f * (float)(DOTS_Y - 1u) + 0.5f;
    return y < 0.0f ? 0 : (y >= (float)DOTS_Y ? (int32_t)DOTS_Y - 1 : (int32_t)y);
}

static void vertical_line(uint32_t col, int32_t from, int32_t to)
{
    static const uint8_t masks[2][4] = { { 0x01, 0x02, 0x04, 0x40 }, { 0x08, 0x10, 0x20, 0x80 } };
    for (int32_t y = from; y <= to; y++) {
        s_cell[y / 4][col / 2u] |= masks[col & 1u][y % 4];
    }
}

void scope_draw(const int16_t *x, const uint8_t *concealed, uint32_t n, float start, float span,
                float full)
{
    const float step = span / (float)DOTS_X;
    float prev = value_at(x, n, start);

    memset(s_cell, 0, sizeof(s_cell));
    memset(s_mark, 0, sizeof(s_mark));
    for (uint32_t c = 0; c < DOTS_X; c++) {
        float t  = start + step * (float)c;
        float v  = value_at(x, n, t);
        /* Join the previous point at mid-height, include every sample between */
        float lo = fminf(v, c != 0u ? 0.5f * (prev + v) : v);
        float hi = fmaxf(v, c != 0u ? 0.5f * (prev + v) : v);
        float next = value_at(x, n, t + step);
        lo = fminf(lo, 0.5f * (v + next));
        hi = fmaxf(hi, 0.5f * (v + next));
        for (uint32_t i = (uint32_t)ceilf(t); i < n && (float)i < t + step; i++) {
            if (step >= 1.0f) {
                lo = fminf(lo, (float)x[i]);
                hi = fmaxf(hi, (float)x[i]);
            }
            if (concealed != NULL && concealed[i] != 0u) {
                s_mark[c / 2u] = true;
            }
        }
        vertical_line(c, dot_row(hi, full), dot_row(lo, full));
        prev = v;
    }
}

size_t scope_row(char *buf, uint32_t row, bool ascii)
{
    size_t n = 0, end = 0;
    for (uint32_t c = 0; c < SCOPE_COLS; c++) {
        uint8_t m = s_cell[row][c];
        bool    div = c % (SCOPE_COLS / SCOPE_DIVS) == 0u;
        if (m == 0u) {
            char blank = row == SCOPE_ROWS / 2u ? (div ? '+' : '-') : (div && row % 2u == 0u ? '.' : ' ');
            buf[n++] = blank;
            if (blank != ' ') {
                end = n;
            }
            continue;
        }
        if (ascii) {
            buf[n++] = '*';
        } else { /* UTF-8 of U+2800 + m */
            buf[n++] = (char)0xE2;
            buf[n++] = (char)(0xA0u | (m >> 6));
            buf[n++] = (char)(0x80u | (m & 0x3Fu));
        }
        end = n;
    }
    buf[end] = '\0';
    return end;
}

size_t scope_marks(char *buf)
{
    size_t end = 0;
    for (uint32_t c = 0; c < SCOPE_COLS; c++) {
        buf[c] = s_mark[c] ? '~' : ' ';
        if (s_mark[c]) {
            end = c + 1u;
        }
    }
    buf[end] = '\0';
    return end;
}
