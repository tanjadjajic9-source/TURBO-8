// Painter.hlsl - Xbox Series S/X D3D12 compute programs for the TRUNK of the Painter (see PainterNet.h, PainterGpu.cpp).
//
// Every program below is compiled to its own .cso by fxc (profile cs_5_1, entry point = file name), exactly like the programs of
// Strokes.hlsl, and bound through the SAME root signature (GpuCore.cpp):
//
//   root[0]      27 x 32-bit constants -> cbuffer PainterConstants (b0)   (must match PainterConstants in PainterGpu.h)
//   root[1..4]   root SRVs             -> t0, t1, t2, t3
//   root[5..7]   root UAVs             -> u0, u1, u2
//
// The trunk is a 1 x 1 "stem" and a few dilated 3 x 3 layers with shortcuts on a grid of 16 x 16 cells. Every picture (sample) of a batch
// is C numbers per cell: [sample][channel][256 cells], cell = row * 16 + column. All the weights live in ONE list of numbers (the layout
// is ParamLayout in PainterNet.h: the stem weights [C][51] and biases [C], then for every layer weights [C][C][9] and biases [C]), the
// gradients use the same layout, so one program can handle "weights and biases of one layer" as one run of numbers.
//
// A layer reads its input  x  and makes   pre[co] = bias[co] + sum over ci and taps of weight * x[ci] at the shifted cell (zero outside the
// grid)   and   out = silu(pre)   (+ x[co] when the layer has a shortcut). The stem is the same with 1 tap and no shortcut.
//
// Programs (the PainterGpu code launches them in this order for one training step):
//   forward   CSPNConvFwd      stem and layers        t0 = weights, t1 = input        -> u0 = pre, u1 = out
//   backward  CSPNPreGrad      dPre = dOut * silu'(pre)      t0 = dOut, t1 = pre      -> u0 = dPre
//             CSPNConvBwdIn    dIn = dOut (shortcut) + weights^T * dPre   t0 = dOut, t1 = dPre, t2 = weights -> u0 = dIn
//             CSPNConvDW       one sample's share of every weight and bias gradient   t0 = dPre, t1 = input -> u0 = partial sums
//             CSPNReduce       adds the samples' shares up                   t0 = partial sums -> u0 = gradients
//   update    CSPNAdam         Adam step for a run of numbers   t0 = gradients -> u0 = weights, u1 = m, u2 = v
//
// Rules every program follows (the same as in Strokes.hlsl, so a bad launch can never touch memory outside its buffers):
//   * thread groups of 64 threads, folded into 2-D with LinearIndex (the C++ side never launches more than 32768 groups in X)
//   * every thread bounds-checks itself against the constants before reading or writing
//   * no groupshared memory and no barriers at all
//   * a launch never binds the same buffer as input and as output

cbuffer PainterConstants : register(b0) {
    uint  gN;            //  0  samples in this launch
    uint  gInC;          //  1  input channels of the layer (the stem: 51)
    uint  gOutC;         //  2  output channels (a multiple of 4)
    uint  gTaps;         //  3  1 (the stem) or 9 (a 3 x 3 layer)
    uint  gDil;          //  4  dilation of the 3 x 3 taps (cells between two taps)
    uint  gRes;          //  5  1 = the layer has a shortcut (out = in + silu(pre), needs gInC == gOutC), 0 = out = silu(pre)
    uint  gWOff;         //  6  first weight of this layer in the list of all weights
    uint  gBOff;         //  7  first bias of this layer in the list of all weights
    uint  gCount;        //  8  numbers this launch handles (PreGrad: activations, Reduce / Adam: weights and biases)
    uint  gOff;          //  9  where those numbers start in the gradient list and in the weight list (they share one layout)
    uint  gPartials;     // 10  partial sums to add up per number (Reduce): the samples of the batch
    uint  gSpare11;      // 11  (unused)
    uint  gSpare12;      // 12  (unused)
    uint  gSpare13;      // 13  (unused)
    uint  gSpare14;      // 14  (unused)
    float gLr;           // 15  Adam: learning rate of this step
    float gBeta1;        // 16  Adam
    float gBeta2;        // 17  Adam
    float gEps;          // 18  Adam
    float gInvBias1;     // 19  Adam: 1 / (1 - beta1 ^ step)
    float gInvBias2;     // 20  Adam: 1 / (1 - beta2 ^ step)
    float gSpareF21;     // 21  (unused)
    float gSpareF22;     // 22  (unused)
    float gSpareF23;     // 23  (unused)
    float gSpareF24;     // 24  (unused)
    float gSpareF25;     // 25  (unused)
    float gSpareF26;     // 26  (unused)
};

StructuredBuffer<float>   gInA     : register(t0);
StructuredBuffer<float>   gInB     : register(t1);
StructuredBuffer<float>   gInC_Buf : register(t2);
StructuredBuffer<float>   gInD     : register(t3);
RWStructuredBuffer<float> gOutA    : register(u0);
RWStructuredBuffer<float> gOutB    : register(u1);
RWStructuredBuffer<float> gOutBufC : register(u2);

// Linear (1-D) dispatches are folded into a 2-D grid so that very large lists never need more than
// 65535 thread groups in X.  The C++ side always launches at most 32768 groups of 64 threads in X.
static const uint kLinearRowThreads = 2097152u;   // 32768 groups * 64 threads

inline uint LinearIndex(uint3 tid) {
    return tid.x + tid.y * kLinearRowThreads;
}

// ---------------------------------------------------------------------------------------------
// 1. CSPNConvFwd   t0 = weights (the whole list), t1 = input [N][gInC][256]   u0 = pre [N][gOutC][256]   u1 = out [N][gOutC][256]
//    One thread makes the four output channels co .. co + 3 of one cell of one sample.
// ---------------------------------------------------------------------------------------------
[numthreads(64, 1, 1)]
void CSPNConvFwd(uint3 tid : SV_DispatchThreadID) {
    uint idx = LinearIndex(tid);
    uint groups = gOutC / 4u;
    if (idx >= gN * groups * 256u) return;
    uint cell = idx % 256u;
    uint rest = idx / 256u;
    uint cg = rest % groups;
    uint n = rest / groups;
    int y = (int)(cell / 16u);
    int x = (int)(cell % 16u);
    uint co = cg * 4u;
    float a0 = gInA[gBOff + co + 0u];
    float a1 = gInA[gBOff + co + 1u];
    float a2 = gInA[gBOff + co + 2u];
    float a3 = gInA[gBOff + co + 3u];
    uint inBase = n * gInC * 256u;
    uint taps = gTaps;
    uint rowStride = gInC * taps;   // distance between the weights of two output channels
    for (uint t = 0; t < taps; ++t) {
        int sy = y;
        int sx = x;
        if (taps == 9u) {
            sy += ((int)(t / 3u) - 1) * (int)gDil;
            sx += ((int)(t % 3u) - 1) * (int)gDil;
        }
        if (sy < 0 || sy >= 16 || sx < 0 || sx >= 16) continue;
        uint src = inBase + (uint)(sy * 16 + sx);
        uint w = gWOff + co * rowStride + t;
        for (uint ci = 0; ci < gInC; ++ci) {
            float v = gInB[src + ci * 256u];
            a0 += gInA[w] * v;
            a1 += gInA[w + rowStride] * v;
            a2 += gInA[w + 2u * rowStride] * v;
            a3 += gInA[w + 3u * rowStride] * v;
            w += taps;
        }
    }
    uint outBase = (n * gOutC + co) * 256u + cell;
    gOutA[outBase] = a0;
    gOutA[outBase + 256u] = a1;
    gOutA[outBase + 512u] = a2;
    gOutA[outBase + 768u] = a3;
    float o0 = a0 / (1.0f + exp(-a0));
    float o1 = a1 / (1.0f + exp(-a1));
    float o2 = a2 / (1.0f + exp(-a2));
    float o3 = a3 / (1.0f + exp(-a3));
    if (gRes == 1u) {
        uint resBase = (n * gInC + co) * 256u + cell;
        o0 += gInB[resBase];
        o1 += gInB[resBase + 256u];
        o2 += gInB[resBase + 512u];
        o3 += gInB[resBase + 768u];
    }
    gOutB[outBase] = o0;
    gOutB[outBase + 256u] = o1;
    gOutB[outBase + 512u] = o2;
    gOutB[outBase + 768u] = o3;
}

// ---------------------------------------------------------------------------------------------
// 2. CSPNPreGrad   t0 = dOut (gradient at the layer's output), t1 = pre   u0 = dPre = dOut * silu'(pre)
//    gCount = N * channels * 256. silu'(x) = s * (1 + x * (1 - s)) with s = sigmoid(x).
// ---------------------------------------------------------------------------------------------
[numthreads(64, 1, 1)]
void CSPNPreGrad(uint3 tid : SV_DispatchThreadID) {
    uint i = LinearIndex(tid);
    if (i >= gCount) return;
    float x = gInB[i];
    float s = 1.0f / (1.0f + exp(-x));
    gOutA[i] = gInA[i] * (s * (1.0f + x * (1.0f - s)));
}

// ---------------------------------------------------------------------------------------------
// 3. CSPNConvBwdIn   t0 = dOut [N][gInC][256] (the shortcut: it flows straight through), t1 = dPre [N][gOutC][256], t2 = weights
//    u0 = dIn [N][gInC][256] = dOut + (the 3 x 3 weights, turned round) * dPre.   Only for 3 x 3 layers with a shortcut (gInC == gOutC).
//    One thread makes the four input channels ci .. ci + 3 of one cell of one sample.
// ---------------------------------------------------------------------------------------------
[numthreads(64, 1, 1)]
void CSPNConvBwdIn(uint3 tid : SV_DispatchThreadID) {
    uint idx = LinearIndex(tid);
    uint groups = gInC / 4u;
    if (idx >= gN * groups * 256u) return;
    uint cell = idx % 256u;
    uint rest = idx / 256u;
    uint cg = rest % groups;
    uint n = rest / groups;
    int y = (int)(cell / 16u);
    int x = (int)(cell % 16u);
    uint ci = cg * 4u;
    uint base = (n * gInC + ci) * 256u + cell;
    float a0 = gInA[base];
    float a1 = gInA[base + 256u];
    float a2 = gInA[base + 512u];
    float a3 = gInA[base + 768u];
    uint dBase = n * gOutC * 256u;
    for (uint t = 0; t < 9u; ++t) {
        // the output cell that read this cell through tap t is this cell moved the other way
        int qy = y - ((int)(t / 3u) - 1) * (int)gDil;
        int qx = x - ((int)(t % 3u) - 1) * (int)gDil;
        if (qy < 0 || qy >= 16 || qx < 0 || qx >= 16) continue;
        uint q = dBase + (uint)(qy * 16 + qx);
        uint w = gWOff + ci * 9u + t;        // weight [co = 0][ci][t]
        for (uint co = 0; co < gOutC; ++co) {
            float g = gInB[q + co * 256u];
            a0 += gInC_Buf[w] * g;
            a1 += gInC_Buf[w + 9u] * g;
            a2 += gInC_Buf[w + 18u] * g;
            a3 += gInC_Buf[w + 27u] * g;
            w += gInC * 9u;
        }
    }
    gOutA[base] = a0;
    gOutA[base + 256u] = a1;
    gOutA[base + 512u] = a2;
    gOutA[base + 768u] = a3;
}

// ---------------------------------------------------------------------------------------------
// 4. CSPNConvDW   t0 = dPre [N][gOutC][256], t1 = input [N][gInC][256]   u0 = partial [N][P], P = gOutC * gInC * gTaps + gOutC
//    Thread (n, w) adds up, over the 256 cells of sample n, the product that belongs to number w: first all weights [co][ci][tap]
//    (dPre[co] times the input of channel ci at the shifted cell), then the biases (dPre[co] alone).
// ---------------------------------------------------------------------------------------------
[numthreads(64, 1, 1)]
void CSPNConvDW(uint3 tid : SV_DispatchThreadID) {
    uint idx = LinearIndex(tid);
    uint wc = gOutC * gInC * gTaps;
    uint P = wc + gOutC;
    if (idx >= gN * P) return;
    uint w = idx % P;
    uint n = idx / P;
    float sum = 0.0f;
    if (w < wc) {
        uint per = gInC * gTaps;
        uint co = w / per;
        uint rem = w % per;
        uint ci = rem / gTaps;
        uint t = rem % gTaps;
        int dy = 0;
        int dx = 0;
        if (gTaps == 9u) {
            dy = ((int)(t / 3u) - 1) * (int)gDil;
            dx = ((int)(t % 3u) - 1) * (int)gDil;
        }
        uint gBase = (n * gOutC + co) * 256u;
        uint iBase = (n * gInC + ci) * 256u;
        [loop] for (int y = 0; y < 16; ++y) {
            int sy = y + dy;
            if (sy < 0 || sy >= 16) continue;
            [loop] for (int x = 0; x < 16; ++x) {
                int sx = x + dx;
                if (sx < 0 || sx >= 16) continue;
                sum += gInA[gBase + (uint)(y * 16 + x)] * gInB[iBase + (uint)(sy * 16 + sx)];
            }
        }
    } else {
        uint co = w - wc;
        uint gBase = (n * gOutC + co) * 256u;
        [loop] for (uint q = 0; q < 256u; ++q) sum += gInA[gBase + q];
    }
    gOutA[idx] = sum;
}

// ---------------------------------------------------------------------------------------------
// 5. CSPNReduce   t0 = partial [gPartials][gCount]   u0 = gradients   (gradient[gOff + i] = sum over the partials of number i)
// ---------------------------------------------------------------------------------------------
[numthreads(64, 1, 1)]
void CSPNReduce(uint3 tid : SV_DispatchThreadID) {
    uint i = LinearIndex(tid);
    if (i >= gCount) return;
    float sum = 0.0f;
    for (uint n = 0; n < gPartials; ++n) sum += gInA[n * gCount + i];
    gOutA[gOff + i] = sum;
}

// ---------------------------------------------------------------------------------------------
// 6. CSPNAdam   t0 = gradients   u0 = weights, u1 = Adam m, u2 = Adam v   (numbers gOff .. gOff + gCount - 1 of all three lists)
//    A gradient that is not a finite number leaves that number untouched.
// ---------------------------------------------------------------------------------------------
[numthreads(64, 1, 1)]
void CSPNAdam(uint3 tid : SV_DispatchThreadID) {
    uint i = LinearIndex(tid);
    if (i >= gCount) return;
    uint k = gOff + i;
    float g = gInA[k];
    if (!isfinite(g)) return;
    float m = gBeta1 * gOutB[k] + (1.0f - gBeta1) * g;
    float v = gBeta2 * gOutBufC[k] + (1.0f - gBeta2) * g * g;
    gOutB[k] = m;
    gOutBufC[k] = v;
    gOutA[k] = gOutA[k] - gLr * (m * gInvBias1) / (sqrt(v * gInvBias2) + gEps);
}
