#include <assert.h>
#include <stdio.h>
#include "../src/runtime_accessibility.h"

enum { CROSS=0x4000u, CIRCLE=0x2000u, SQUARE=0x8000u, TRIANGLE=0x1000u, L1=0x400u };

int main(void) {
    static const uint32_t face[4]={CROSS,CIRCLE,SQUARE,TRIANGLE};
    uint64_t since[4]={0};
    uint32_t last=0;
    const uint64_t t0=1000000;

    /* Off by default: held buttons pass through untouched, including non-face buttons. */
    assert(qte_hold_buttons(CROSS|L1,face,t0,since,&last,0)==(CROSS|L1));
    assert(qte_hold_buttons(CROSS|L1,face,t0+120000,since,&last,0)==(CROSS|L1));
    assert(last==0 && since[0]==0);

    /* Holding Cross repeats: 60 ms down, 60 ms up, 60 ms down... */
    assert(qte_hold_buttons(CROSS,face,t0,since,&last,1)==CROSS);
    assert(qte_hold_buttons(CROSS,face,t0+30000,since,&last,1)==CROSS);
    assert(qte_hold_buttons(CROSS,face,t0+60000,since,&last,1)==0);
    assert(qte_hold_buttons(CROSS,face,t0+90000,since,&last,1)==0);
    assert(qte_hold_buttons(CROSS,face,t0+120000,since,&last,1)==CROSS);
    assert(qte_hold_buttons(CROSS,face,t0+180000,since,&last,1)==0);
    assert(qte_hold_buttons(CROSS,face,t0+240000,since,&last,1)==CROSS);

    /* Non-face buttons are never pulsed, and other held face buttons pulse independently. */
    assert(qte_hold_buttons(CROSS|CIRCLE|L1,face,t0+250000,since,&last,1)==(CROSS|CIRCLE|L1));
    assert(qte_hold_buttons(CIRCLE|L1,face,t0+300000,since,&last,1)==(CIRCLE|L1));
    /* Circle was pressed again at 250 ms, so at 310 ms it is in its up phase. */
    assert(qte_hold_buttons(CIRCLE|L1,face,t0+310000,since,&last,1)==L1);
    assert(qte_hold_buttons(CIRCLE|L1,face,t0+370000,since,&last,1)==(CIRCLE|L1));

    /* Releasing and pressing again starts a fresh down phase immediately. */
    assert(qte_hold_buttons(0,face,t0+380000,since,&last,1)==0);
    assert(since[1]==0);
    assert(qte_hold_buttons(CIRCLE,face,t0+390000,since,&last,1)==CIRCLE);

    /* Turning the option off mid-pulse restores the physical button at once and resets state. */
    assert(qte_hold_buttons(CIRCLE,face,t0+450000,since,&last,1)==0);
    assert(qte_hold_buttons(CIRCLE,face,t0+455000,since,&last,0)==CIRCLE);
    assert(last==0 && since[1]==0);
    assert(qte_hold_buttons(CIRCLE,face,t0+500000,since,&last,1)==CIRCLE);
    puts("qte hold accessibility test OK");
    return 0;
}
