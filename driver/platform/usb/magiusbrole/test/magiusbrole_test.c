/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#include "../magiusbrole_logic.h"

#include <stdio.h>

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        if (!(cond)) {                                                                        \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", #cond, __FILE__, __LINE__);                 \
            return 1;                                                                         \
        }                                                                                     \
    } while (0)

static int do_click(
    magi_volup_detector_t * det,
    uint64_t press_ms,
    uint64_t hold_ms,
    uint32_t press_adc,
    uint32_t release_adc)
{
    bool t1 = magi_volup_detector_update(det, press_adc, press_ms);
    bool t2 = magi_volup_detector_update(det, press_adc, press_ms + hold_ms / 2u);
    bool t3 = magi_volup_detector_update(det, release_adc, press_ms + hold_ms);
    if (t1 || t2) {
        return -1; /* Premature trigger before release must fail every check. */
    }
    return t3 ? 1 : 0;
}

int main(void)
{
    magi_volup_detector_t det;
    uint64_t t;
    uint32_t k;

    /* NULL guard. */
    magi_volup_detector_init(NULL);
    CHECK(!magi_volup_detector_update(NULL, 1u, 100u));

    /* 1. Exact 5 quick clicks inside 3500 ms -> triggers strictly once on 5th release. */
    magi_volup_detector_init(&det);
    t = 1000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t, 120u, 1u, 1023u) == 0);
        t += 300u;
    }
    CHECK(det.click_count == 4u);
    CHECK(do_click(&det, t, 120u, 250u, 900u) == 1); /* boundary thresholds: 250 press, 900 release */
    CHECK(det.click_count == 0u);
    CHECK(det.in_cooldown);
    /* Extra idle samples never re-trigger. */
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 160u));
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 200u));

    /* 2. Cooldown (1500 ms): clicks during cooldown are ignored; fresh 5 clicks after cooldown trigger. */
    t += 120u; /* release timestamp of 5th click */
    for (k = 0u; k < 5u; k++) {
        CHECK(do_click(&det, t + 100u + (uint64_t)k * 200u, 80u, 5u, 1020u) == 0);
    }
    /* Still inside cooldown at t + 1490 (pressed and released before cooldown ends). */
    CHECK(!magi_volup_detector_update(&det, 1u, t + 1490u));
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 1499u));
    CHECK(det.in_cooldown);
    /* At t + 1500 cooldown ends cleanly; 5 fresh clicks now trigger again. */
    t += MAGI_VOLUP_COOLDOWN_MS;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 250u, 80u, 1u, 1023u) == 0);
    }
    CHECK(do_click(&det, t + 1000u, 80u, 1u, 1023u) == 1);

    /* 3. Only 4 clicks -> never triggers, and expires cleanly after 3500 ms. */
    magi_volup_detector_init(&det);
    t = 10000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 300u, 100u, 1u, 1023u) == 0);
    }
    CHECK(det.click_count == 4u);
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 3501u));
    CHECK(det.click_count == 0u);

    /* 4. Slow clicks (> 3500 ms total span) -> resets cleanly, no trigger. */
    magi_volup_detector_init(&det);
    t = 20000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 900u, 100u, 1u, 1023u) == 0);
    }
    /* 4 clicks spanned 20000..22800 (2800 ms). 5th click releases at 23600 (3600 ms > 3500 ms). */
    CHECK(do_click(&det, t + 3500u, 100u, 1u, 1023u) == 0);
    CHECK(det.click_count == 0u);
    /* Fresh 5 clicks starting at t + 4000 succeed cleanly. */
    t = 24000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(do_click(&det, t + 800u, 80u, 1u, 1023u) == 1);

    /* 5. Vol Down (550..850) interrupts and resets click count. */
    magi_volup_detector_init(&det);
    t = 30000u;
    for (k = 0u; k < 3u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(det.click_count == 3u);
    CHECK(!magi_volup_detector_update(&det, 767u, t + 700u)); /* Vol Down typical */
    CHECK(det.click_count == 0u);
    CHECK(!magi_volup_detector_update(&det, 550u, t + 740u)); /* Vol Down min bound */
    CHECK(!magi_volup_detector_update(&det, 850u, t + 780u)); /* Vol Down max bound */
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 820u));
    /* 2 more clicks after reset is only 2, not 5. */
    CHECK(do_click(&det, t + 900u, 80u, 1u, 1023u) == 0);
    CHECK(do_click(&det, t + 1100u, 80u, 1u, 1023u) == 0);
    CHECK(det.click_count == 2u);

    /* 6. Invalid / timeout SARADC reads (0xFFFF and > 1023) are completely ignored. */
    magi_volup_detector_init(&det);
    t = 40000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(!magi_volup_detector_update(&det, MAGI_ADC_INVALID, t));
        CHECK(!magi_volup_detector_update(&det, 1u, t + 20u));
        CHECK(!magi_volup_detector_update(&det, MAGI_ADC_INVALID, t + 40u));
        CHECK(!magi_volup_detector_update(&det, 2000u, t + 60u));
        CHECK(!magi_volup_detector_update(&det, 1023u, t + 80u));
        t += 200u;
    }
    CHECK(det.click_count == 4u);
    CHECK(!magi_volup_detector_update(&det, MAGI_ADC_INVALID, t));
    CHECK(do_click(&det, t + 40u, 80u, 1u, 1023u) == 1);

    /* 7. Long press (> 1500 ms) is rejected and does not count as a click on release. */
    magi_volup_detector_init(&det);
    t = 50000u;
    CHECK(do_click(&det, t, 100u, 1u, 1023u) == 0);
    CHECK(do_click(&det, t + 200u, 100u, 1u, 1023u) == 0);
    CHECK(det.click_count == 2u);
    /* Hold Vol Up for 1600 ms. */
    CHECK(!magi_volup_detector_update(&det, 1u, t + 400u));
    CHECK(!magi_volup_detector_update(&det, 1u, t + 1900u)); /* 1500 ms hold: still allowed */
    CHECK(det.pressed);
    CHECK(!magi_volup_detector_update(&det, 1u, t + 1901u)); /* 1501 ms hold: rejected */
    CHECK(!det.pressed);
    CHECK(det.click_count == 0u);
    CHECK(det.wait_release_after_reject);
    /* Still held at t + 2000 -> must NOT start a new click. */
    CHECK(!magi_volup_detector_update(&det, 1u, t + 2000u));
    CHECK(!det.pressed);
    /* Release clears wait_release_after_reject. */
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 2040u));
    CHECK(!det.wait_release_after_reject);
    /* Subsequent 5 quick clicks succeed cleanly. */
    t = 53000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(do_click(&det, t + 800u, 80u, 1u, 1023u) == 1);

    /* 8. Button held continuously across end of cooldown requires release before starting new sequence. */
    t = 53880u; /* release timestamp of above trigger; cooldown ends at 55380 */
    CHECK(!magi_volup_detector_update(&det, 1u, t + MAGI_VOLUP_COOLDOWN_MS - 10u));
    CHECK(!magi_volup_detector_update(&det, 1u, t + MAGI_VOLUP_COOLDOWN_MS));
    CHECK(!det.pressed);
    CHECK(det.wait_release_after_reject);
    CHECK(!magi_volup_detector_update(&det, 1023u, t + MAGI_VOLUP_COOLDOWN_MS + 40u));
    CHECK(!det.wait_release_after_reject);

    /* 9. Repeated Host <-> Function toggles alternate cleanly. */
    {
        magi_usb_role_t role = MAGI_USB_ROLE_HOST;
        magi_volup_detector_init(&det);
        t = 100000u;
        for (k = 0u; k < 6u; k++) {
            uint32_t c;
            for (c = 0u; c < 4u; c++) {
                CHECK(do_click(&det, t + (uint64_t)c * 200u, 80u, 1u, 1023u) == 0);
            }
            CHECK(do_click(&det, t + 800u, 80u, 1u, 1023u) == 1);
            role = magi_usb_role_toggle(role);
            CHECK(role == (((k % 2u) == 0u) ? MAGI_USB_ROLE_FUNCTION : MAGI_USB_ROLE_HOST));
            t += 2600u; /* past 880 ms clicks + 1500 ms cooldown */
        }
        CHECK(magi_usb_role_toggle(MAGI_USB_ROLE_NONE) == MAGI_USB_ROLE_HOST);
    }

    /* 10. Deadband sample at cooldown end while held must NOT bypass release requirement. */
    {
        uint32_t deadband_samples[2] = { 400u, 875u };
        uint32_t d;
        for (d = 0u; d < 2u; d++) {
            magi_volup_detector_init(&det);
            t = 200000u + (uint64_t)d * 10000u;
            for (k = 0u; k < 4u; k++) {
                CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
            }
            CHECK(do_click(&det, t + 800u, 80u, 1u, 1023u) == 1);
            t += 880u; /* cooldown ends at t + 1500 */
            CHECK(!magi_volup_detector_update(&det, 1u, t + MAGI_VOLUP_COOLDOWN_MS - 20u));
            /* Deadband sample exactly at cooldown end -> must enter wait_release_after_reject. */
            CHECK(!magi_volup_detector_update(&det, deadband_samples[d], t + MAGI_VOLUP_COOLDOWN_MS));
            CHECK(!det.in_cooldown);
            CHECK(det.wait_release_after_reject);
            CHECK(!det.pressed);
            /* Still held Vol Up sample must NOT start a new click. */
            CHECK(!magi_volup_detector_update(&det, 1u, t + MAGI_VOLUP_COOLDOWN_MS + 40u));
            CHECK(det.wait_release_after_reject);
            CHECK(!det.pressed);
            /* Clean keyup clears wait_release_after_reject. */
            CHECK(!magi_volup_detector_update(&det, 1023u, t + MAGI_VOLUP_COOLDOWN_MS + 80u));
            CHECK(!det.wait_release_after_reject);
        }
    }

    /* 11. Vol Down during wait_release_after_reject must NOT clear wait_release_after_reject. */
    magi_volup_detector_init(&det);
    t = 250000u;
    /* Trigger long-press rejection (> 1500 ms hold). */
    CHECK(!magi_volup_detector_update(&det, 1u, t));
    CHECK(!magi_volup_detector_update(&det, 1u, t + 1501u));
    CHECK(det.wait_release_after_reject);
    CHECK(!det.pressed);
    /* Vol Down sample while waiting for release must preserve wait_release_after_reject. */
    CHECK(!magi_volup_detector_update(&det, 767u, t + 1540u));
    CHECK(det.wait_release_after_reject);
    /* Subsequent Vol Up must still be ignored until clean keyup. */
    CHECK(!magi_volup_detector_update(&det, 1u, t + 1580u));
    CHECK(det.wait_release_after_reject);
    CHECK(!det.pressed);
    CHECK(det.click_count == 0u);
    /* Clean keyup finally clears wait_release_after_reject, then 5 clicks work. */
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 1620u));
    CHECK(!det.wait_release_after_reject);
    t += 2000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(do_click(&det, t + 800u, 80u, 1u, 1023u) == 1);

    /* 12. Non-monotonic timestamps must never underflow or trigger falsely. */
    magi_volup_detector_init(&det);
    t = 300000u;
    CHECK(do_click(&det, t, 80u, 1u, 1023u) == 0);
    CHECK(det.click_count == 1u);
    /* Start 2nd click at t + 200, then jump timestamp backward before window_start_ms. */
    CHECK(!magi_volup_detector_update(&det, 1u, t + 200u));
    CHECK(det.pressed);
    CHECK(!magi_volup_detector_update(&det, 1u, t - 500u));
    CHECK(det.pressed); /* No unsigned underflow into fake timeout or long-press. */
    /* Release at backward timestamp (< window_start_ms) resets cleanly without counting. */
    CHECK(!magi_volup_detector_update(&det, 1023u, t - 400u));
    CHECK(!det.pressed);
    CHECK(det.click_count == 0u);
    /* Release at backward timestamp in [window_start_ms, press_start_ms) must also reset without counting. */
    CHECK(do_click(&det, t, 80u, 1u, 1023u) == 0);
    CHECK(det.click_count == 1u);
    CHECK(!magi_volup_detector_update(&det, 1u, t + 200u));
    CHECK(det.pressed);
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 100u));
    CHECK(!det.pressed);
    CHECK(det.click_count == 0u);
    /* Backward timestamp during cooldown stays in cooldown safely. */
    t = 310000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(do_click(&det, t + 800u, 80u, 1u, 1023u) == 1);
    CHECK(det.in_cooldown);
    CHECK(!magi_volup_detector_update(&det, 1u, t - 1000u));
    CHECK(det.in_cooldown);
    CHECK(!magi_volup_detector_update(&det, 1023u, t - 900u));
    CHECK(det.in_cooldown);
    /* After cooldown expires normally, fresh 5 clicks succeed. */
    t += 880u + MAGI_VOLUP_COOLDOWN_MS;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(do_click(&det, t + 800u, 80u, 1u, 1023u) == 1);

    /* Boundary 1: Exact inclusive 3500 ms window on 5th click release succeeds; 3501 ms rejects. */
    magi_volup_detector_init(&det);
    t = 400000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(!magi_volup_detector_update(&det, 1u, t + 3400u));
    CHECK(magi_volup_detector_update(&det, 1023u, t + MAGI_VOLUP_WINDOW_MS)); /* == 3500 ms triggers */
    magi_volup_detector_init(&det);
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(!magi_volup_detector_update(&det, 1u, t + 3400u));
    CHECK(!magi_volup_detector_update(&det, 1023u, t + MAGI_VOLUP_WINDOW_MS + 1u)); /* == 3501 ms rejects */
    CHECK(det.click_count == 0u);

    /* Boundary 2: Window timeout (> 3500 ms) while Vol-Up is STILL held latches wait_release_after_reject. */
    magi_volup_detector_init(&det);
    t = 500000u;
    CHECK(do_click(&det, t, 80u, 1u, 1023u) == 0);
    CHECK(!magi_volup_detector_update(&det, 1u, t + 3400u));
    CHECK(det.pressed);
    CHECK(!magi_volup_detector_update(&det, 1u, t + MAGI_VOLUP_WINDOW_MS + 10u));
    CHECK(det.wait_release_after_reject);
    CHECK(!det.pressed);
    CHECK(det.click_count == 0u);
    CHECK(!magi_volup_detector_update(&det, 1u, t + MAGI_VOLUP_WINDOW_MS + 20u)); /* Still held -> ignored */
    CHECK(!magi_volup_detector_update(&det, 1023u, t + MAGI_VOLUP_WINDOW_MS + 30u)); /* Released -> clears latch */
    CHECK(!det.wait_release_after_reject);

    /* Boundary 3: Deadband ADC samples (251..549, 851..899) while pressed neither release nor count. */
    magi_volup_detector_init(&det);
    t = 600000u;
    CHECK(!magi_volup_detector_update(&det, 10u, t));
    CHECK(det.pressed);
    CHECK(!magi_volup_detector_update(&det, 300u, t + 20u));
    CHECK(det.pressed && det.click_count == 0u);
    CHECK(!magi_volup_detector_update(&det, 549u, t + 40u));
    CHECK(det.pressed && det.click_count == 0u);
    CHECK(!magi_volup_detector_update(&det, 860u, t + 60u));
    CHECK(det.pressed && det.click_count == 0u);
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 80u));
    CHECK(!det.pressed && det.click_count == 1u);

    /* Boundary 4: Cooldown timestamp saturation near UINT64_MAX (no unsigned wraparound). */
    magi_volup_detector_init(&det);
    t = UINT64_MAX - 1000u;
    for (k = 0u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 100u, 40u, 1u, 1023u) == 0);
    }
    CHECK(do_click(&det, t + 400u, 40u, 1u, 1023u) == 1);
    CHECK(det.in_cooldown);
    CHECK(det.cooldown_until_ms == UINT64_MAX);
    CHECK(!magi_volup_detector_update(&det, 1u, UINT64_MAX - 1u));
    CHECK(det.in_cooldown);

    /* Boundary 5: ADC lower bound 0 accepted; off-by-one 1024 (MAX_VALID + 1) ignored. */
    magi_volup_detector_init(&det);
    t = 700000u;
    CHECK(!magi_volup_detector_update(&det, 0u, t));
    CHECK(det.pressed);
    CHECK(!magi_volup_detector_update(&det, MAGI_ADC_MAX_VALID + 1u, t + 40u));
    CHECK(det.pressed && det.click_count == 0u);
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 80u));
    CHECK(!det.pressed && det.click_count == 1u);

    /* Boundary 6: Long-press (> 1500 ms) and window-timeout (> 3500 ms) where the rejecting
     * sample is a clean keyup (adc >= 900) must reset WITHOUT latching wait_release_after_reject. */
    magi_volup_detector_init(&det);
    t = 800000u;
    CHECK(!magi_volup_detector_update(&det, 1u, t));
    CHECK(!magi_volup_detector_update(&det, 1023u, t + MAGI_VOLUP_MAX_HOLD_MS + 1u));
    CHECK(!det.pressed && det.click_count == 0u && !det.wait_release_after_reject);
    CHECK(do_click(&det, t + 2000u, 80u, 1u, 1023u) == 0);
    CHECK(det.click_count == 1u); /* Immediate next press works cleanly */

    magi_volup_detector_init(&det);
    t = 900000u;
    CHECK(do_click(&det, t, 80u, 1u, 1023u) == 0);
    CHECK(!magi_volup_detector_update(&det, 1u, t + 3400u));
    CHECK(!magi_volup_detector_update(&det, 1023u, t + MAGI_VOLUP_WINDOW_MS + 10u));
    CHECK(!det.pressed && det.click_count == 0u && !det.wait_release_after_reject);

    /* Boundary 7: Vol-Down (550..850) while Vol-Up is pressed resets without latching wait_release_after_reject. */
    magi_volup_detector_init(&det);
    t = 1000000u;
    CHECK(do_click(&det, t, 80u, 1u, 1023u) == 0);
    CHECK(!magi_volup_detector_update(&det, 1u, t + 200u));
    CHECK(det.pressed);
    CHECK(!magi_volup_detector_update(&det, 700u, t + 240u));
    CHECK(!det.pressed && det.click_count == 0u && !det.wait_release_after_reject);

    /* Boundary 8: Deadband samples (251, 549, 851, 899) while NOT pressed neither press nor reset sequence. */
    magi_volup_detector_init(&det);
    t = 1100000u;
    CHECK(do_click(&det, t, 80u, 1u, 1023u) == 0);
    CHECK(det.click_count == 1u);
    CHECK(!magi_volup_detector_update(&det, 251u, t + 120u));
    CHECK(!magi_volup_detector_update(&det, 549u, t + 160u));
    CHECK(!magi_volup_detector_update(&det, 851u, t + 200u));
    CHECK(!magi_volup_detector_update(&det, 899u, t + 240u));
    CHECK(!det.pressed && det.click_count == 1u);

    /* Boundary 9: Window expiry between clicks directly on a new Vol-Up press resets
     * the expired sequence and immediately starts click #1 of a fresh 5-click sequence. */
    magi_volup_detector_init(&det);
    t = 1200000u;
    CHECK(do_click(&det, t, 80u, 1u, 1023u) == 0);
    CHECK(do_click(&det, t + 200u, 80u, 1u, 1023u) == 0);
    CHECK(det.click_count == 2u && !det.pressed);
    t += MAGI_VOLUP_WINDOW_MS + 1u;
    CHECK(!magi_volup_detector_update(&det, 1u, t));
    CHECK(det.pressed && det.click_count == 0u && !det.wait_release_after_reject);
    CHECK(!magi_volup_detector_update(&det, 1023u, t + 80u));
    CHECK(!det.pressed && det.click_count == 1u);
    for (k = 1u; k < 4u; k++) {
        CHECK(do_click(&det, t + (uint64_t)k * 200u, 80u, 1u, 1023u) == 0);
    }
    CHECK(do_click(&det, t + 800u, 80u, 1u, 1023u) == 1);

    /* Boundary 10: Exact inclusive MAGI_VOLUP_MAX_HOLD_MS (1500 ms) release succeeds and counts click. */
    magi_volup_detector_init(&det);
    t = 1300000u;
    CHECK(!magi_volup_detector_update(&det, 1u, t));
    CHECK(det.pressed);
    CHECK(!magi_volup_detector_update(&det, 1023u, t + MAGI_VOLUP_MAX_HOLD_MS));
    CHECK(!det.pressed && det.click_count == 1u && !det.wait_release_after_reject);


    /* Boundary 11: Auto-DRP initial role (external VBUS -> Function, no external VBUS -> Host). */
    CHECK(magi_usb_initial_role(true) == MAGI_USB_ROLE_FUNCTION);
    CHECK(magi_usb_initial_role(false) == MAGI_USB_ROLE_HOST);

    /* Boundary 12: Auto-DRP Host -> Function requires 3 consecutive external VBUS polls,
     * and never triggers while own Host OTG VBUS boost is active. */
    {
        magi_usb_autodrp_state_t drp;
        magi_usb_autodrp_init(&drp);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, true, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, true, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, true, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_FUNCTION);
    }

    /* Boundary 13: Auto-DRP Function -> Host on PC cable unplug (3 consecutive no-VBUS polls). */
    {
        magi_usb_autodrp_state_t drp;
        magi_usb_autodrp_init(&drp);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_HOST);
    }

    /* Boundary 14: 5x Vol-Up user_override blocks Auto-DRP until physical cable state changes. */
    {
        magi_usb_autodrp_state_t drp;
        magi_usb_autodrp_init(&drp);
        magi_usb_autodrp_set_user_override(&drp, true);
        for (k = 0u; k < 5u; k++) {
            CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        }
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(!drp.user_override);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_FUNCTION);

        magi_usb_autodrp_set_user_override(&drp, true);
        for (k = 0u; k < 5u; k++) {
            CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        }
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(!drp.user_override);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_HOST);
    }


    /* Boundary 15: Auto-DRP NULL safety, reset_debounce preserving user_override,
     * MAGI_USB_ROLE_NONE reset, host_vbus_active clearing partial debounce,
     * Function-mode bounce reset, and explicit user_override clear. */
    {
        magi_usb_autodrp_state_t drp;
        magi_usb_autodrp_init(NULL);
        magi_usb_autodrp_reset_debounce(NULL);
        magi_usb_autodrp_set_user_override(NULL, true);
        CHECK(magi_usb_autodrp_update(NULL, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);

        /* reset_debounce zeroes consecutive_matches while preserving user_override. */
        magi_usb_autodrp_init(&drp);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(drp.consecutive_matches == 1u);
        magi_usb_autodrp_reset_debounce(&drp);
        CHECK(drp.consecutive_matches == 0u && !drp.user_override);
        magi_usb_autodrp_set_user_override(&drp, true);
        magi_usb_autodrp_reset_debounce(&drp);
        CHECK(drp.consecutive_matches == 0u && drp.user_override);

        /* Explicit set_user_override(false) re-enables Auto-DRP. */
        magi_usb_autodrp_set_user_override(&drp, false);
        CHECK(!drp.user_override);

        /* MAGI_USB_ROLE_NONE resets partial debounce without switching. */
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(drp.consecutive_matches == 2u);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_NONE, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(drp.consecutive_matches == 0u);

        /* host_vbus_active=true clears a partial debounce count in Host mode. */
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(drp.consecutive_matches == 2u);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, true, true) == MAGI_USB_ROLE_NONE);
        CHECK(drp.consecutive_matches == 0u);

        /* Function-mode transient bounce resets debounce (2 false, 1 true, 2 false -> NONE, 3rd false -> HOST). */
        magi_usb_autodrp_init(&drp);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(drp.consecutive_matches == 0u);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_HOST);
    }


    /* Boundary 16: Post-trigger consecutive_matches reset (no tick-4 re-trigger),
     * host_vbus_active=true preserving user_override when external_vbus=false,
     * and MAGI_USB_ROLE_NONE preserving user_override. */
    {
        magi_usb_autodrp_state_t drp;
        magi_usb_autodrp_init(&drp);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_FUNCTION);
        CHECK(drp.consecutive_matches == 0u);
        /* Tick 4 does not immediately re-trigger. */
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, false, true) == MAGI_USB_ROLE_NONE);
        CHECK(drp.consecutive_matches == 1u);

        /* set_user_override immediately zeroes non-zero consecutive_matches. */
        magi_usb_autodrp_set_user_override(&drp, true);
        CHECK(drp.user_override && drp.consecutive_matches == 0u);

        /* host_vbus_active=true with external_vbus=false preserves user_override. */
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_HOST, true, false) == MAGI_USB_ROLE_NONE);
        CHECK(drp.user_override && drp.consecutive_matches == 0u);

        /* Symmetric Function -> Host post-trigger consecutive_matches reset (no tick-4 re-trigger). */
        magi_usb_autodrp_init(&drp);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_HOST);
        CHECK(drp.consecutive_matches == 0u);
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_FUNCTION, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(drp.consecutive_matches == 1u);
        magi_usb_autodrp_set_user_override(&drp, true);
        CHECK(drp.user_override && drp.consecutive_matches == 0u);

        /* MAGI_USB_ROLE_NONE preserves user_override while zeroing consecutive_matches. */
        CHECK(magi_usb_autodrp_update(&drp, MAGI_USB_ROLE_NONE, false, false) == MAGI_USB_ROLE_NONE);
        CHECK(drp.user_override && drp.consecutive_matches == 0u);
    }

    printf("magiusbrole_test: PASS\n");
    return 0;
}
