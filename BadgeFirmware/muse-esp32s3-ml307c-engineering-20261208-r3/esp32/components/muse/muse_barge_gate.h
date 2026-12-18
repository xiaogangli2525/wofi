/* Speech interruption gate for echo-cancelled mono PCM, at 16 kHz.
 * Requires measured board AEC; raw microphone energy must never drive it. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
typedef struct { size_t warmed, voiced; float threshold; } muse_barge_gate_t;
static inline void muse_barge_reset(muse_barge_gate_t *g, float floor_db)
{
    memset(g,0,sizeof(*g));
    g->threshold = floor_db + 18;
    if(g->threshold < -44) g->threshold = -44;
}
static inline bool muse_barge_push(muse_barge_gate_t *g, float clean_db, size_t frames, bool playing)
{
    if(!playing) { g->voiced=0; return false; }
    /* Do not count the block crossing warmup as speech. Early TTS residuals
     * produced false interruptions around 0.62s on the physical board. */
    if(g->warmed < 12800) {
        g->warmed += frames;
        g->voiced=0;
        return false;
    }
    if(clean_db >= g->threshold) g->voiced += frames;
    else g->voiced=0;
    return g->voiced >= 5120; /* 320 ms; fits inside the 512 ms onset buffer. */
}
