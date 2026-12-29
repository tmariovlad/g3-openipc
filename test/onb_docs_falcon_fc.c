/* Lane o-onb-docs: MAC FC1 check matches ofdm_rx.c (More Fragments 0x04, not Protected 0x40). */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define OFDM_FALCON_FC0 0x08u

static int falcon_fc_ok(const uint8_t *psdu)
{
    if (psdu[0] != OFDM_FALCON_FC0 || (psdu[1] & 0x04u) != 0u) {
        return 0;
    }
    return 1;
}

static void on_alarm(int sig)
{
    (void)sig;
    fputs("onb_docs_falcon_fc: timeout\n", stderr);
    _exit(124);
}

int main(void)
{
    signal(SIGALRM, on_alarm);
    alarm(120);

    const uint8_t wfb_fc[] = {0x08u, 0x01u};
    const uint8_t more_frag[] = {0x08u, 0x05u};
    const uint8_t protected_frame[] = {0x08u, 0x41u};

    if (!falcon_fc_ok(wfb_fc)) {
        fputs("expected wfb default FC 0x08 0x01 to pass FC1&0x04 gate\n", stderr);
        return 1;
    }
    if (falcon_fc_ok(more_frag)) {
        fputs("expected More Fragments (FC1|0x04) to fail\n", stderr);
        return 1;
    }
    /* Protected Frame (0x40) is not gated; only More Fragments (0x04) is. */
    if (!falcon_fc_ok(protected_frame)) {
        fputs("FC1 0x40 must not fail the 0x04 mask (doc must not say protected bit)\n", stderr);
        return 1;
    }

    fputs("onb_docs_falcon_fc: ok\n", stdout);
    return 0;
}