/* Accessibility input helpers (runtime_pad.c). Pure state machine, testable without SDL. */
#ifndef GOW3_RUNTIME_ACCESSIBILITY_H
#define GOW3_RUNTIME_ACCESSIBILITY_H

#include <stdint.h>
#include <string.h>

/* GOW3_QTE_HOLD: while a face button is physically held, repeat it 60 ms down / 60 ms up so a
 * mash QTE can be done by holding. Off: the physical buttons pass through unchanged. */
static inline uint32_t qte_hold_buttons(uint32_t buttons, const uint32_t face[4], uint64_t now,
                                        uint64_t since[4], uint32_t *last, int enabled) {
    if (!enabled) {
        memset(since,0,4*sizeof(*since));
        *last=0;
        return buttons;
    }
    const uint32_t physical=buttons;
    for (int i=0;i<4;++i) {
        if (!(physical&face[i])) { since[i]=0; continue; }
        if (!(*last&face[i]) || !since[i]) since[i]=now;
        if (((now-since[i])/60000ull)&1ull) buttons&=~face[i];
    }
    *last=physical;
    return buttons;
}

#endif
