#include <metal_stdlib>
using namespace metal;

// VP8's 4x4 inverse transform, the same arithmetic as idct_4x4_16 in
// utils/idct.c: the first pass truncates to int16 like the C temporaries do,
// and the result is rounded by 3 bits.
//
// One thread owns one whole block.  The blocks are independent, so there is
// nothing to share between threads - no threadgroup memory, no barriers - and
// a dispatch of N threads transforms N blocks laid out back to back.

constant int c1 = 20091;
constant int c2 = 35468;

kernel void idct_4x4(device short *blocks [[buffer(0)]],
                     constant uint &nblocks [[buffer(1)]],
                     uint gid [[thread_position_in_grid]])
{
    if (gid >= nblocks) {
        return;
    }
    device short *in = blocks + gid * 16;
    int v[16];
    short tmp[16];

    for (int i = 0; i < 16; i++) {
        v[i] = in[i];
    }
    for (int i = 0; i < 4; i++) {
        int a0 = v[0 + i] + v[8 + i];
        int a1 = v[0 + i] - v[8 + i];
        int a2 = ((v[4 + i] * c2) >> 16) - v[12 + i] - ((v[12 + i] * c1) >> 16);
        int a3 = v[4 + i] + ((v[4 + i] * c1) >> 16) + ((v[12 + i] * c2) >> 16);
        tmp[0 + i] = short(a0 + a3);
        tmp[12 + i] = short(a0 - a3);
        tmp[4 + i] = short(a1 + a2);
        tmp[8 + i] = short(a1 - a2);
    }
    for (int i = 0; i < 4; i++) {
        int t0 = tmp[i * 4 + 0], t1 = tmp[i * 4 + 1];
        int t2 = tmp[i * 4 + 2], t3 = tmp[i * 4 + 3];
        int a0 = t0 + t2;
        int a1 = t0 - t2;
        int a2 = ((t1 * c2) >> 16) - t3 - ((t3 * c1) >> 16);
        int a3 = t1 + ((t1 * c1) >> 16) + ((t3 * c2) >> 16);
        in[i * 4 + 0] = short((a0 + a3 + 4) >> 3);
        in[i * 4 + 3] = short((a0 - a3 + 4) >> 3);
        in[i * 4 + 1] = short((a1 + a2 + 4) >> 3);
        in[i * 4 + 2] = short((a1 - a2 + 4) >> 3);
    }
}
