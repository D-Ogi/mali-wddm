/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Pure-C Volume-Up 5-click USB role-switch detector state machine.
 */
#include "magiusbrole_logic.h"


static void magi_volup_reset_sequence(magi_volup_detector_t * det, bool wait_release)
{
    det->click_count               = 0u;
    det->window_start_ms           = 0u;
    det->press_start_ms            = 0u;
    det->pressed                   = false;
    det->wait_release_after_reject = wait_release;
}

void magi_volup_detector_init(magi_volup_detector_t * det)
{
    if (!det) {
        return;
    }
    det->click_count               = 0u;
    det->window_start_ms           = 0u;
    det->press_start_ms            = 0u;
    det->cooldown_until_ms         = 0u;
    det->pressed                   = false;
    det->wait_release_after_reject = false;
    det->in_cooldown               = false;
    det->held_during_cooldown      = false;
}

bool magi_volup_detector_update(
    magi_volup_detector_t * det,
    uint32_t adc_raw,
    uint64_t now_ms)
{
    bool is_volup;
    bool is_voldown;
    bool is_keyup;

    if (!det) {
        return false;
    }

    /* Ignore SARADC timeout/fault (0xFFFF) or out-of-range 10-bit readings. */
    if (adc_raw == MAGI_ADC_INVALID || adc_raw > MAGI_ADC_MAX_VALID) {
        return false;
    }

    is_volup   = (adc_raw <= MAGI_ADC_VOLUP_MAX);
    is_voldown = (adc_raw >= MAGI_ADC_VOLDOWN_MIN && adc_raw <= MAGI_ADC_VOLDOWN_MAX);
    is_keyup   = (adc_raw >= MAGI_ADC_KEYUP_MIN);

    /* Enforce post-trigger cooldown so bounce or rapid extra clicks never double-flip. */
    if (det->in_cooldown) {
        if (now_ms < det->cooldown_until_ms) {
            if (is_volup) {
                det->held_during_cooldown = true;
            } else if (is_keyup) {
                det->held_during_cooldown = false;
            }
            return false;
        }
        det->in_cooldown       = false;
        det->cooldown_until_ms = 0u;
        if (det->held_during_cooldown && !is_keyup) {
            /* Require a clean release if Vol Up was held across cooldown end (including deadband). */
            det->held_during_cooldown      = false;
            det->wait_release_after_reject = true;
            return false;
        }
        det->held_during_cooldown = false;
    }

    /* After a long-press, window-timeout, or cooldown-hold rejection, wait for clean release. */
    if (det->wait_release_after_reject) {
        if (is_keyup) {
            det->wait_release_after_reject = false;
        }
        return false;
    }

    /* Vol Down immediately cancels any in-progress Vol Up sequence. */
    if (is_voldown) {
        magi_volup_reset_sequence(det, false);
        return false;
    }

    /* Expire the 3500 ms sequence window if exceeded. */
    if (det->click_count > 0u || det->pressed) {
        if (now_ms > det->window_start_ms &&
            (now_ms - det->window_start_ms) > (uint64_t)MAGI_VOLUP_WINDOW_MS) {
            if (det->pressed) {
                magi_volup_reset_sequence(det, !is_keyup);
                return false;
            }
            /* Sequence timed out between clicks; reset so a new press starts click #1. */
            magi_volup_reset_sequence(det, false);
        }
    }

    /* Reject a single Vol Up press held longer than 1500 ms (long hold is not a quick click). */
    if (det->pressed) {
        if (now_ms > det->press_start_ms &&
            (now_ms - det->press_start_ms) > (uint64_t)MAGI_VOLUP_MAX_HOLD_MS) {
            magi_volup_reset_sequence(det, !is_keyup);
            return false;
        }
    }

    /* Edge transitions: press (<= 250) followed by release (>= 900). */
    if (!det->pressed) {
        if (is_volup) {
            if (det->click_count == 0u) {
                det->window_start_ms = now_ms;
            }
            det->pressed        = true;
            det->press_start_ms = now_ms;
        }
        return false;
    }

    /* Currently pressed: wait for clean keyup (>= 900). */
    if (is_keyup) {
        det->pressed = false;
        if (now_ms >= det->press_start_ms &&
            now_ms >= det->window_start_ms &&
            (now_ms - det->window_start_ms) <= (uint64_t)MAGI_VOLUP_WINDOW_MS) {
            det->click_count++;
            if (det->click_count >= MAGI_VOLUP_CLICKS_REQUIRED) {
                magi_volup_reset_sequence(det, false);
                det->in_cooldown          = true;
                det->held_during_cooldown = false;
                if (now_ms > UINT64_MAX - (uint64_t)MAGI_VOLUP_COOLDOWN_MS) {
                    det->cooldown_until_ms = UINT64_MAX;
                } else {
                    det->cooldown_until_ms = now_ms + (uint64_t)MAGI_VOLUP_COOLDOWN_MS;
                }
                return true;
            }
        } else {
            magi_volup_reset_sequence(det, false);
        }
    }

    return false;
}

magi_usb_role_t magi_usb_role_toggle(magi_usb_role_t current_role)
{
    if (current_role == MAGI_USB_ROLE_HOST) {
        return MAGI_USB_ROLE_FUNCTION;
    }
    return MAGI_USB_ROLE_HOST;
}

magi_usb_role_t magi_usb_initial_role(bool external_vbus_present)
{
    return external_vbus_present ? MAGI_USB_ROLE_FUNCTION : MAGI_USB_ROLE_HOST;
}

void magi_usb_autodrp_init(magi_usb_autodrp_state_t * state)
{
    if (!state) {
        return;
    }
    state->consecutive_matches = 0u;
    state->user_override       = false;
}

void magi_usb_autodrp_reset_debounce(magi_usb_autodrp_state_t * state)
{
    if (!state) {
        return;
    }
    state->consecutive_matches = 0u;
}

void magi_usb_autodrp_set_user_override(magi_usb_autodrp_state_t * state, bool override_active)
{
    if (!state) {
        return;
    }
    state->consecutive_matches = 0u;
    state->user_override       = override_active;
}

magi_usb_role_t magi_usb_autodrp_update(
    magi_usb_autodrp_state_t * state,
    magi_usb_role_t current_role,
    bool host_vbus_active,
    bool external_vbus_present)
{
    if (!state) {
        return MAGI_USB_ROLE_NONE;
    }

    if (current_role == MAGI_USB_ROLE_HOST) {
        if (host_vbus_active) {
            /* Own RK817 OTG boost is active: never interpret own 5V as external PC VBUS. */
            state->consecutive_matches = 0u;
            return MAGI_USB_ROLE_NONE;
        }
        if (!external_vbus_present) {
            state->consecutive_matches = 0u;
            state->user_override       = false;
            return MAGI_USB_ROLE_NONE;
        }
        if (state->user_override) {
            state->consecutive_matches = 0u;
            return MAGI_USB_ROLE_NONE;
        }
        if (state->consecutive_matches < MAGI_AUTODRP_DEBOUNCE_TICKS) {
            state->consecutive_matches++;
        }
        if (state->consecutive_matches >= MAGI_AUTODRP_DEBOUNCE_TICKS) {
            state->consecutive_matches = 0u;
            return MAGI_USB_ROLE_FUNCTION;
        }
        return MAGI_USB_ROLE_NONE;
    }

    if (current_role == MAGI_USB_ROLE_FUNCTION) {
        if (external_vbus_present) {
            state->consecutive_matches = 0u;
            state->user_override       = false;
            return MAGI_USB_ROLE_NONE;
        }
        if (state->user_override) {
            state->consecutive_matches = 0u;
            return MAGI_USB_ROLE_NONE;
        }
        if (state->consecutive_matches < MAGI_AUTODRP_DEBOUNCE_TICKS) {
            state->consecutive_matches++;
        }
        if (state->consecutive_matches >= MAGI_AUTODRP_DEBOUNCE_TICKS) {
            state->consecutive_matches = 0u;
            return MAGI_USB_ROLE_HOST;
        }
        return MAGI_USB_ROLE_NONE;
    }

    state->consecutive_matches = 0u;
    return MAGI_USB_ROLE_NONE;
}
