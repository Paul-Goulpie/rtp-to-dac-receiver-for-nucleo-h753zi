/* Host test of the text oscilloscope: measurements and picture. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "scope.h"

#define N 4096u

static int failures;
#define CHECK(cond, ...) \
    do { if (!(cond)) { failures++; printf("  FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static int16_t x[N];
static uint8_t concealed[N];

static void sine(double freq, double amplitude, double phase)
{
    for (unsigned i = 0; i < N; i++) {
        x[i] = (int16_t)lrint(amplitude * 32767.0 * sin(phase + 2.0 * M_PI * freq * i / 48000.0));
    }
}

static void print(bool ascii)
{
    char row[SCOPE_ROW_SIZE];
    for (unsigned r = 0; r < SCOPE_ROWS; r++) {
        scope_row(row, r, ascii);
        puts(row);
    }
}

int main(void)
{
    scope_info_t s;
    static const double freqs[] = { 40, 100, 440, 997, 1000, 5000, 10000, 15000 };
    for (unsigned f = 0; f < sizeof(freqs) / sizeof(freqs[0]); f++) {
        char ref[SCOPE_ROWS][SCOPE_ROW_SIZE];
        unsigned diff = 0;
        for (unsigned p = 0; p < 16; p++) {
            sine(freqs[f], 0.7, p * 0.39);
            scope_analyse(x, N, &s);
            CHECK(s.triggered, "%g Hz: no trigger", freqs[f]);
            CHECK(s.period > 0 && fabs(48000.0 / s.period / freqs[f] - 1.0) < 0.005, "%g Hz: period %g",
                  freqs[f], s.period);
            CHECK(fabs(s.rms / 32767.0 - 0.7 / sqrt(2.0)) < 0.02, "%g Hz: rms %g", freqs[f], s.rms);
            /* The trigger must be on the rising zero crossing */
            double ph = p * 0.39 + 2.0 * M_PI * freqs[f] * (double)s.trigger / 48000.0;
            CHECK(fabs(sin(ph)) < 0.04 && cos(ph) > 0, "%g Hz: trigger phase %g", freqs[f], sin(ph));
            /* 1680 samples: widest window of the shell */
            scope_draw(x, NULL, N, s.trigger, fminf(3.0f * s.period, 1680.0f), 32768.0f);
            for (unsigned r = 0; r < SCOPE_ROWS; r++) {
                char row[SCOPE_ROW_SIZE];
                scope_row(row, r, true);
                if (p == 0) {
                    strcpy(ref[r], row);
                } else {
                    size_t a = strlen(ref[r]), b = strlen(row);
                    for (size_t c = 0; c < (a > b ? a : b); c++) {
                        diff += (c < a ? ref[r][c] : ' ') != (c < b ? row[c] : ' ');
                    }
                }
            }
        }
        printf("%6g Hz: ok, %.1f characters differ between pictures\n", freqs[f], diff / 15.0);
        CHECK(diff / 15.0 < 30.0, "%g Hz: the picture shakes", freqs[f]);
    }

    memset(x, 0, sizeof(x));
    scope_analyse(x, N, &s);
    CHECK(!s.triggered && s.period == 0.0f, "silence");
    scope_draw(x, NULL, N, 0, 100, 32768.0f);

    srand(1);
    for (unsigned i = 0; i < N; i++) {
        x[i] = (int16_t)(rand() % 40000 - 20000);
    }
    scope_analyse(x, N, &s);
    CHECK(s.triggered && s.period == 0.0f, "noise must not have a frequency");

    /* Full scale, whole buffer and beyond: no access out of bounds */
    for (unsigned i = 0; i < N; i++) {
        x[i] = (i / 48) % 2 ? 32767 : -32768;
    }
    scope_draw(x, concealed, N, 0.0f, (float)N + 100.0f, 32768.0f);
    scope_draw(x, concealed, N, (float)N - 5.0f, 100.0f, 327.0f);

    char marks[SCOPE_ROW_SIZE];
    sine(440, 0.7, 0);
    scope_analyse(x, N, &s);
    concealed[(unsigned)s.trigger + 168] = 1; /* middle of the window */
    scope_draw(x, concealed, N, s.trigger, 336.0f, 32768.0f);
    CHECK(scope_marks(marks) >= 35 && strlen(marks) <= 36, "concealment mark at %zu", strlen(marks));
    print(false);
    puts(marks);
    print(true);

    printf(failures ? "%d check(s) FAILED\n" : "scope tests passed\n", failures);
    return failures != 0;
}
