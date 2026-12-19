/* Raw 16-bit interleaved PCM to Xbox ADPCM (IMA ADPCM, 64 samples a channel a block: a 4-byte
 * header a channel - the first sample, the step index, a zero - then 32 bytes a channel, in 4-byte
 * runs of 8 nibbles a channel, low nibble first, of which the first 63 are the block's other samples:
 * the Xbox decodes 64 samples a block, header sample included, and skips the last nibble (RXDK
 * libdsound imaadpcm.cpp DecodeM16, format.h XBOX_ADPCM_SAMPLES_PER_BLOCK). The block is 36 bytes a
 * channel.
 *
 *     xbox_adpcm channels in.raw out.adpcm
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const int steps[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
    73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449,
    494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272,
    2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493,
    10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int index_step[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

typedef struct { int pred, index; } State;

static int encode(State *s, int sample) {
    int step = steps[s->index], diff = sample - s->pred, nib = 0, delta = step >> 3;
    if (diff < 0) { nib = 8; diff = -diff; }
    if (diff >= step) { nib |= 4; diff -= step; delta += step; }
    step >>= 1;
    if (diff >= step) { nib |= 2; diff -= step; delta += step; }
    step >>= 1;
    if (diff >= step) { nib |= 1; delta += step; }
    s->pred += (nib & 8) ? -delta : delta;
    if (s->pred > 32767) s->pred = 32767;
    if (s->pred < -32768) s->pred = -32768;
    s->index += index_step[nib];
    if (s->index < 0) s->index = 0;
    if (s->index > 88) s->index = 88;
    return nib;
}

int main(int argc, char **argv) {
    int ch, c, k;
    FILE *in, *out;
    long n;
    int16_t *pcm;
    State st[8];
    if (argc != 4 || (ch = atoi(argv[1])) < 1 || ch > 8) {
        fprintf(stderr, "xbox_adpcm channels in.raw out.adpcm\n");
        return 2;
    }
    in = fopen(argv[2], "rb");
    out = fopen(argv[3], "wb");
    if (!in || !out) return 1;
    fseek(in, 0, SEEK_END);
    n = ftell(in) / 2 / ch;
    fseek(in, 0, SEEK_SET);
    pcm = calloc((size_t)(n + 128) * ch, 2);
    if (fread(pcm, 2, (size_t)n * ch, in) != (size_t)n * ch) return 1;
    memset(st, 0, sizeof st);
    for (long at = 0; at < n; at += 64) {
        uint8_t block[36 * 8];
        for (c = 0; c < ch; ++c) {
            int16_t first = pcm[at * ch + c];
            st[c].pred = first;
            block[c * 4 + 0] = (uint8_t)(first & 0xFF);
            block[c * 4 + 1] = (uint8_t)((uint16_t)first >> 8);
            block[c * 4 + 2] = (uint8_t)st[c].index;
            block[c * 4 + 3] = 0;
        }
        /* 64 samples a channel after the header one: 8 runs of 8 samples, each 4 bytes a channel. */
        for (k = 0; k < 8; ++k) {
            for (c = 0; c < ch; ++c) {
                uint8_t *o = block + 4 * ch + (k * ch + c) * 4;
                int j;
                for (j = 0; j < 8; j += 2) {
                    long s0 = at + 1 + k * 8 + j;
                    int lo = encode(&st[c], pcm[s0 * ch + c]);
                    /* The 64th nibble is not played: left 0, the state not moved by it. */
                    int hi = (k == 7 && j == 6) ? 0 : encode(&st[c], pcm[(s0 + 1) * ch + c]);
                    o[j / 2] = (uint8_t)(lo | (hi << 4));
                }
            }
        }
        fwrite(block, 1, (size_t)36 * ch, out);
    }
    fclose(out);
    return 0;
}
