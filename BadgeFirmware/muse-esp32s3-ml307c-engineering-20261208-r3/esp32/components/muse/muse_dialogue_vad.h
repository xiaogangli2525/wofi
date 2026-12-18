/* Local, language-independent energy endpointing. 20 ms mono audio frames.
 * Not an echo canceller: callers must discard speaker audio before listening. */
#pragma once
#include <stdbool.h>
#include <string.h>

typedef enum { MUSE_DV_WAIT, MUSE_DV_START, MUSE_DV_AUDIO,
               MUSE_DV_END, MUSE_DV_REJECT, MUSE_DV_IDLE } muse_dv_event_t;
typedef struct {
    float floor_db;
    unsigned onset, voiced, quiet, elapsed, captured;
    bool started;
} muse_dialogue_vad_t;

static inline void muse_dv_reset(muse_dialogue_vad_t *v, float floor_db)
{
    memset(v, 0, sizeof(*v));
    v->floor_db = floor_db < -75 ? -75 : floor_db > -45 ? -45 : floor_db;
}

static inline muse_dv_event_t muse_dv_push(muse_dialogue_vad_t *v, float db)
{
    ++v->elapsed;
    float on = v->floor_db + 10;
    if (on < -54) on = -54;
    float off = v->floor_db + 6;
    if (off < -58) off = -58;
    if (!v->started) {
        if (db >= on) {
            if (++v->onset >= 5) { /* 100 ms rejects single clicks. */
                v->started = true;
                v->voiced = v->onset;
                v->captured = v->onset;
                return MUSE_DV_START;
            }
        } else {
            v->onset = 0;
            /* Only learn below the onset gate; speech never raises the floor. */
            float target = db < -75 ? -75 : db > -45 ? -45 : db;
            v->floor_db += (target - v->floor_db) * 0.025f;
        }
        return v->elapsed >= 3000 ? MUSE_DV_IDLE : MUSE_DV_WAIT;
    }
    ++v->captured;
    if (db >= off) { ++v->voiced; v->quiet = 0; }
    else ++v->quiet;
    if (v->quiet >= 45 || v->captured >= 720) { /* 900 ms pause; <15 s incl pre-roll. */
        return v->voiced >= 15 ? MUSE_DV_END : MUSE_DV_REJECT;
    }
    return MUSE_DV_AUDIO;
}
