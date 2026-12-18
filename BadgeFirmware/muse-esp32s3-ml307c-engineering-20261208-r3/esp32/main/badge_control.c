// Commands shared by authenticated BLE and local Web sessions.
#include <stdio.h>
#include "badge_control.h"
#include "muse_gallery.h"
#include "muse_settings.h"
#include "muse_state.h"

static int decimal(const char *s, int max)
{
    if (!*s) return -1;
    int value = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return -1;
        value = value * 10 + *s - '0';
        if (value > max) return -1;
    }
    return value;
}

void badge_control(const char *cmd, char *out, size_t out_cap)
{
    switch (cmd[0]) {
    case 'E': {
        int value = decimal(cmd+1, 95);
        if (value < 0 || !muse_gallery_set_effects((unsigned)value)) {
            snprintf(out, out_cap, "ERR effects");
            return;
        }
        snprintf(out, out_cap, "OK effects %d", value);
        return;
    }
    case 'S': {                      /* S<slot> */
        int slot = decimal(cmd + 1, MUSE_GALLERY_SLOTS);
        bool ok = muse_gallery_select(slot);
        if (ok) muse_state_set_asleep(false);
        snprintf(out, out_cap, ok ? "OK select %d" : "ERR select", slot);
        return;
    }
    case 'R':                       /* R<secs>：轮播间隔，0 关闭 */
        {
            int secs = decimal(cmd + 1, 3600);
            if (secs < 0) { snprintf(out, out_cap, "ERR carousel"); return; }
            if (secs) muse_state_set_asleep(false);
            muse_gallery_set_carousel((uint32_t)secs);
            snprintf(out, out_cap, "OK carousel %u", (unsigned)muse_gallery_carousel());
        }
        return;
    case 'B': {
        int br = decimal(cmd+1, 100);
        if (br < 20) { snprintf(out, out_cap, "ERR brightness"); return; }
        if (muse_settings_brightness() != br) muse_settings_set_brightness(br);
        snprintf(out, out_cap, "OK brightness %d", muse_settings_brightness());
        return;
    }
    case 'M': {
        int mute = decimal(cmd+1, 1);
        if (mute < 0 || cmd[2]) { snprintf(out, out_cap, "ERR mute"); return; }
        if (muse_settings_speaker_on() == !!mute) muse_settings_set_speaker_on_by(!mute, MUSE_VOL_BY_PHONE);
        snprintf(out, out_cap, "OK mute %d", muse_settings_speaker_on() ? 0 : 1);
        return;
    }
    default:
        snprintf(out, out_cap, "ERR unknown");
    }
}
