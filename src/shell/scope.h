/*
 * Text oscilloscope: measures a block of samples and draws it as characters.
 * Portable code, also built by the host tests.
 */
#ifndef SCOPE_H
#define SCOPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCOPE_COLS     70u /* characters */
#define SCOPE_ROWS     17u
#define SCOPE_DIVS     7u  /* horizontal divisions */
#define SCOPE_ROW_SIZE (3u * SCOPE_COLS + 1u)

typedef struct {
    int32_t min;
    int32_t max;
    float   rms;      /* around the mean */
    float   period;   /* samples, 0 when the signal is not periodic */
    float   trigger;  /* position of the first usable rising edge */
    bool    triggered;
} scope_info_t;

void scope_analyse(const int16_t *x, uint32_t n, scope_info_t *info);

/*
 * Draw 'span' samples from position 'start'; 'full' is the value at the top
 * edge. concealed[i] != 0 marks synthetic samples (may be NULL).
 */
void scope_draw(const int16_t *x, const uint8_t *concealed, uint32_t n, float start, float span,
                float full);

/* Text of one row, trailing blanks removed. buf holds SCOPE_ROW_SIZE bytes. */
size_t scope_row(char *buf, uint32_t row, bool ascii);

/* '~' under the columns with concealed samples. Returns 0 if there are none. */
size_t scope_marks(char *buf);

#endif
