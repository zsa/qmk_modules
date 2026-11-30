/*
 * ZSA Wireless module — implements bluetooth.h weak functions
 * to route HID reports over UART to the nRF54 wireless chip.
 *
 * Runtime switching between USB and wireless is handled by QMK's
 * CONNECTION_ENABLE subsystem (connection.c / host.c).
 */

#include <stddef.h>
#include <hal.h>
#include "quantum.h"
#include "usb_main.h"
#include "wireless.h"
#include "bluetooth.h"
#include "report.h"
#include "zsa_uart.h"
#include "usb_util.h"
#include "keyboard.h"
#include "timer.h"
#include "wait.h"
#include "connection.h"
#include "matrix.h"
/* log_tap.h resolves zsa_log()/zsa_log_tap_init() to real symbols under
 * ZSA_BLE_LOG and to no-op static inlines otherwise, so include it always. */
#include "log_tap.h"
#include "busdev.h"
#include "zsa_stm32_diag.h"
#include "zsa_charge_stability.h"
#ifdef COMMUNITY_MODULE_ORYX_ENABLE
#    include "oryx.h"
#    include "oryx_diag.h"
#    include "oryx_radio_info.h"
#    include "oryx_host_slots.h"
#    include "oryx_blob.h"
#endif
#ifdef RGB_MATRIX_ENABLE
#    include "rgb_matrix.h"
#    include "is31fl3731.h"
#endif

/* Power stage timeouts, checked after the keymap config.h and -D flags. */
#ifndef ZSA_DEV_NO_SLEEP
#    if (ZSA_SLEEP_TIMEOUT_MS) < 1000
#        error "ZSA_SLEEP_TIMEOUT_MS must be at least 1000 ms"
#    endif
#    if (ZSA_HIBERNATE_TIMEOUT_MS) <= (ZSA_SLEEP_TIMEOUT_MS)
#        error "ZSA_HIBERNATE_TIMEOUT_MS must be greater than ZSA_SLEEP_TIMEOUT_MS"
#    endif
#    if (ZSA_HIBERNATE_TIMEOUT_MS) > 0x7FFFFFFF
#        error "ZSA_HIBERNATE_TIMEOUT_MS is out of range (max 0x7FFFFFFF ms)"
#    endif
#endif

/* keyboard.c — not in keyboard.h: digitizer reports count as input */
void last_pointing_device_activity_trigger(void);

/* ---- Independent watchdog ----
 *
 * A wedged main loop (unbounded UART drain, stuck blocking TX, a hung I2C
 * transaction that escapes its timeout) leaves the keyboard dead until the
 * battery is pulled — unacceptable for a sealed wireless product. The IWDG
 * runs off the independent LSI (~40 kHz, keeps counting in sleep/Stop) and
 * hard-resets the MCU if not kicked within ZSA_WATCHDOG_TIMEOUT_MS.
 *
 * Kick points cover every steady state of the firmware:
 *   - bluetooth_task()        — every keyboard_task() pass, wired or not
 *   - the STOP loop           — every RTC wakeup while the STM32 is stopped
 *
 * USB suspend needs no kick of its own. This module sets BLUETOOTH_ENABLE,
 * and common_features.mk forces NO_USB_STARTUP_CHECK with it, which compiles
 * out the `while (USB_DRIVER.state == USB_SUSPENDED) { suspend_power_down(); }`
 * loop in protocol_pre_task(). protocol_pre_task() then returns immediately
 * and main() keeps running keyboard_task() — and so bluetooth_task() — every
 * pass while suspended. suspend_power_down() has no caller left on ChibiOS,
 * so a suspend_power_down_wireless() hook would be dead code.
 *
 * The IWDG is disabled by any MCU reset, so bootloader_jump's soft reset
 * into Ignition (which arms its own watchdog) is unaffected. On Hibernate the
 * nRF cuts the rail (ship mode) — the watchdog dies with the MCU, and if ship
 * mode never engages the main loop keeps kicking.
 *
 * STM32-only: both boards that pull this module in are STM32F303, but the
 * register access is guarded so a non-STM32 target still compiles.
 */
#if defined(MCU_STM32)
#    include <hal.h>

#    ifndef ZSA_WATCHDOG_TIMEOUT_MS
#        define ZSA_WATCHDOG_TIMEOUT_MS 2000
#    endif

static void watchdog_start(void) {
    /* Freeze the counter while a debugger has the core halted so
     * breakpoints don't reboot the board mid-session. */
    DBGMCU->APB1FZ |= DBGMCU_APB1_FZ_DBG_IWDG_STOP;
    /* LSI/64 => 1.6 ms/tick at the nominal 40 kHz (F303 LSI spans
     * 30-50 kHz; at 50 kHz a 2 s setting still gives 1.6 s — fine, the
     * loop kicks every pass). First-ever configuration, so IWDG_SR is 0
     * and PR/RLR are writable immediately (no PVU/RVU wait needed). */
    uint32_t reload = (uint32_t)ZSA_WATCHDOG_TIMEOUT_MS * 40u / 64u;
    if (reload > 0xFFFu) reload = 0xFFFu;
    IWDG->KR  = 0x5555u; /* unlock PR/RLR */
    IWDG->PR  = 4u;      /* prescaler /64 */
    IWDG->RLR = reload;
    IWDG->KR  = 0xAAAAu; /* load the reload value */
    IWDG->KR  = 0xCCCCu; /* start — from here on it can't be stopped */
}

static inline void watchdog_kick(void) {
    IWDG->KR = 0xAAAAu;
}
#else
static inline void watchdog_start(void) {}
static inline void watchdog_kick(void) {}
#endif

static void ble_menu_close(void);
static void ble_menu_close_soon(void);

/* ---- Link state ---- */

static bool     link_ready = false;
static uint32_t last_link_up_ms = 0;
#define LINK_UP_INTERVAL_MS 100

/* ---- Cached nRF state ---- */

static bool     nrf_ble_connected = true;
static uint8_t  nrf_ble_device_idx;
static bool     nrf_discovery_active; /* nRF discoverable (pairing mode) */
static uint8_t  nrf_pair_state;       /* enum zsa_pair_state_val, raw */
static uint32_t last_pair_state_ms;
static bool     pair_state_seen;      /* any EVT_PAIR_STATE received yet */
static struct zsa_ble_banks nrf_banks; /* EVT_BLE_BANKS */
static uint32_t last_banks_ms;
static bool     banks_seen;           /* any EVT_BLE_BANKS received yet */
static uint8_t  nrf_battery_soc;
static uint8_t  nrf_battery_right_soc;
static uint8_t  nrf_battery_flags;
static uint8_t  nrf_battery_right_flags;
static bool     nrf_battery_right_flags_known; /* the report carried the field */
static uint32_t last_battery_ms;
static bool     battery_seen;         /* any EVT_BATTERY received yet */
/* The nRF re-sends the battery level every second (STATUS_UPDATE_INTERVAL_MS),
 * so anything older than a few of those means the link stopped, not that the
 * value stopped changing. */
#define BATTERY_STALE_MS 5000
/* EVT_BATTERY_DETAIL: the same levels spelled out — cell voltage, current,
 * temperature, time estimates and the charger registers. Sent alongside
 * EVT_BATTERY at the same cadence, so it ages out on the same window, but on
 * its own timestamp: left firmware that predates it sends EVT_BATTERY only. */
static struct zsa_battery_detail nrf_detail_left;
static struct zsa_battery_detail nrf_detail_right;
static uint32_t last_detail_ms;
static bool     detail_seen;          /* any EVT_BATTERY_DETAIL received yet */
/* EVT_BLE_IDENTITY: the local Bluetooth address of the host slot the nRF is
 * currently on. Sent alongside EVT_BATTERY_DETAIL at the same cadence, so it
 * ages out on the same window, on its own timestamp: left firmware that
 * predates it never sends one. */
static struct zsa_ble_identity nrf_ble_identity;
static uint32_t last_ble_identity_ms;
static bool     ble_identity_seen;    /* any EVT_BLE_IDENTITY received yet */
/* EVT_PMIC_RAILS: both halves' PMIC input rails. Sent alongside
 * EVT_BLE_IDENTITY at the same cadence, so it ages out on the same window, on
 * its own timestamp: left firmware that predates it never sends one. */
static struct zsa_pmic_rails_event nrf_pmic_rails;
static uint32_t last_pmic_rails_ms;
static bool     pmic_rails_seen;      /* any EVT_PMIC_RAILS received yet */
static uint8_t  nrf_led_state;
static bool     nrf_vbus_present;

/* ---- Firmware update in progress ---- *
 *
 * EVT_DFU_STATE's `active` mirrors the nRF's DFU lock, so it covers both the
 * mcumgr SMP path and the STM32 relay. While it is set the keyboard is inert —
 * no key output, no pointer, no idle power-down — so a flash cannot be
 * disturbed by typing. The nRF re-sends the level every second and
 * last_dfu_state_ms ages it out, so a link that dies mid-update recovers
 * instead of leaving the keyboard dead.
 *
 * `target`/`phase` describe the left half's own image and drive the status
 * LEDs (dfu_led_task). They age out on their own, much slower: the left nRF
 * reboots into the swap mid-update and re-asserts the phase when it returns. */
static bool     nrf_dfu_active;
static uint32_t last_dfu_state_ms;
static uint8_t  nrf_dfu_target;    /* enum zsa_dfu_target */
static uint8_t  nrf_dfu_phase;     /* enum zsa_dfu_phase */
static uint32_t last_dfu_phase_ms;
static bool     dfu_phase_seen;    /* any 3-byte EVT_DFU_STATE received yet */
/* ZSA_DFU_FLAG_KEEP_AWAKE: an update session or step is under way. Holds the
 * idle state off like `active`, without dropping keys. Aged out with it. */
static bool     nrf_dfu_keep_awake;

/* ---- Inter-half link state ---- *
 *
 * EVT_LINK_STATE: the left nRF's view of the right half over ESB. MISMATCH
 * means both halves are alive but running different keyboard protocols, so
 * neither drives the other — indicated as a red slow blink. Level-refreshed
 * every second like the pair state, hence the same staleness gate. */
static uint8_t  nrf_link_state;    /* enum zsa_link_state_val */
static uint32_t last_link_state_ms;
static bool     link_state_seen;
static struct zsa_nav_link_age nav_link_age; /* the same, aged for nav presence */

/* ---- Adaptive charging ---- *
 *
 * The left nRF reports the USB source's CC-detected current budget
 * (EVT_PWR_BUDGET); this module owns the charging policy and both halves
 * execute it. zsa_charge_limits_for_budget() in the shared wire header turns that
 * budget into the two currents to apply — how much a half may draw from VBUS,
 * and how much of it goes into its cell — and they are commanded to the left
 * over UART (CMD_CHARGE_LIMITS) and to the right over the TRRS I2C bus
 * (voyager_right_nrf_set_charge_limits()).
 *
 * Both halves get the same derived pair. Each is tracked separately, so a
 * change on either side is sent on either side.
 *
 * Sent whenever the computed limits change, so a source that renegotiates
 * downward is followed down and not only up, and re-sent every
 * PWR_BUDGET_MAINTAIN_INTERVAL_MS otherwise: both commands are idempotent, and
 * the resend covers right-half TRRS hot-plug, right VBUS arriving late, and
 * nRF reboots. Nothing here has to lower the input limit on unplug — the
 * nPM1300s revert to their startup limit by themselves when VBUS goes away.
 *
 * There is no user setting and no host command for any of this. The rate
 * follows the source, and only the source.
 *
 * Wired, an unstable right-half VBUS steps it down (zsa_charge_stability.h):
 * ZSA_CHARGE_UNSTABLE_LOSSES PRESENT -> absent transitions of the right PMIC's
 * VBUSIN status within ZSA_CHARGE_UNSTABLE_WINDOW_MS, between consecutive
 * wired telemetry reads, lower the budget used for both halves by
 * ZSA_CHARGE_UNSTABLE_STEP_MA, never below ZSA_PWR_BUDGET_DEFAULT_MA. Counted
 * only with left VBUS present, the cable plugged and the STM32 owning the
 * right bus. A failed read or an unplugged cable breaks the sample chain and
 * clears the window. Steps and the reported state are cleared when left VBUS
 * goes away or the source reports a different budget. Reported in telemetry
 * as charge_issue; power_budget_ma stays what the source advertised.
 *
 * Bench builds only: defining both ZSA_RIGHT_VBUS_LIMIT_OVERRIDE_MA and
 * ZSA_RIGHT_CHARGE_OVERRIDE_MA (milliamps) replaces the right half's computed
 * pair with those two fixed values. Both must be given; neither alone has any
 * effect, and the left half is never overridden.
 *
 * Bench builds only: defining ZSA_BENCH_FORCE_NO_HOST makes every host
 * decision in this file report "no USB host" — CMD_USB_STATE to the nRF, idle
 * stepping, and the nav HID routing gates — so a cabled board behaves as if it
 * were on a wall charger. The USB stack itself is untouched: the board still
 * enumerates and QMK still routes keyboard HID over USB.
 *
 * Bench builds only: defining ZSA_BENCH_FAKE_RIGHT_VBUS_LOSS feeds the
 * stability detector a fake right VBUS PRESENT bit, absent one sample in every
 * 5 s, in place of the real one. Only usable samples are faked: left VBUS,
 * cable, bus ownership and read gating are unchanged. */
static uint16_t nrf_power_budget_ma  = ZSA_PWR_BUDGET_DEFAULT_MA;
static bool     pwr_budget_seen;      /* any EVT_PWR_BUDGET received yet */
static uint32_t last_pwr_maintain_ms = 0;
static struct zsa_charge_stability chg_stab; /* right VBUS stability, budget step-down */
/* What we last commanded to each half, and whether we have commanded anything
 * yet. Reported as telemetry, so it has to be what went out rather than what we
 * would send. */
static struct zsa_charge_limits commanded_limits;       /* left */
static struct zsa_charge_limits commanded_right_limits; /* right */
static bool                     limits_commanded;
#define PWR_BUDGET_MAINTAIN_INTERVAL_MS 5000

/* Board-provided (wireless_voyager.c) right-half charge command; extern rather
 * than including the board header to keep the module decoupled. */
extern bool voyager_right_nrf_set_charge_limits(uint16_t vbus_limit_ma, uint16_t charge_ma);
extern bool voyager_right_nrf_ship(void);
extern bool is_transport_connected(void);
/* Bus ownership decision, made in the keyboard's matrix.c by probing the real
 * expander. The grant must follow the same signal. */
extern bool zsa_stm32_owns_right_bus(void);
/* TRRS cable presence, from the same probe: an ACK from the real right-half
 * expander is the only evidence the cable is plugged. */
extern bool zsa_trrs_plugged(void);
#ifdef ZSA_SCAN_DIAG
/* Failed right-half expander scan reads, cumulative, kept by the same
 * matrix.c. Reported in the scan diagnostics below. */
extern uint16_t zsa_matrix_right_read_errors(void);
#endif
/* Right LED driver, supervised by the keyboard (wireless_voyager.c). */
extern void voyager_right_led_resync(void);
extern bool voyager_right_led_up(void);

#ifdef RGB_MATRIX_ENABLE
/* Tracks the last-reported left LED rail state so EVT_LED_RAIL only resyncs
 * the driver on the OFF->ON edge (see the handler below). Starts "on" since
 * the STM32 only ever boots with the rail already up. */
static bool left_led_rail_on = true;

/* Confirmed via drivers/led/issi/is31fl3731.c (i2c_addresses[] mirrors the
 * IS31FL3731_I2C_ADDRESS_N chain in order) and wireless_voyager.c's
 * g_is31fl3731_leds[] table: driver 0 is the left half's real chip
 * (IS31FL3731_I2C_ADDRESS_1 / 0x74), driver 1 is the right half
 * (IS31FL3731_I2C_ADDRESS_2 / 0x77) - the left nRF's TWIS emulation when
 * wireless, the real chip on the TRRS bus when wired. */
#    define ZSA_LED_DRIVER_LEFT 0
#    define ZSA_LED_DRIVER_RIGHT 1

/* Sliced: the start of the current (or last) block cycle. Otherwise the last
 * whole-frame flush. */
static uint32_t last_right_led_flush_ms = 0;
#    if ZSA_RIGHT_LED_SLICED
static uint8_t right_led_block;        /* next block to send */
static bool    right_led_cycle_active; /* a frame is part-sent */
static bool    right_frame_ready;      /* right_led_frame holds a whole frame to send */
static uint8_t right_led_frame[IS31FL3731_PWM_REGISTER_COUNT]; /* the frame the cycle sends */
#    endif

#    if ZSA_LEFT_LED_SLICED
static uint8_t left_led_block;        /* next block to send */
static bool    left_led_cycle_active; /* a frame is part-sent */
static bool    left_frame_ready;      /* left_led_frame holds a whole frame to send */
static uint8_t left_led_frame[IS31FL3731_PWM_REGISTER_COUNT]; /* the frame the cycle sends */

/* Set at Sleep entry until the black frame has been fully written to the left
 * chip (or ZSA_SLEEP_LED_SETTLE_MS has passed): left_led_slice_task() keeps
 * sending while it is set, even with the rail reported off. */
static bool sleep_left_black_pending;

/* Drops a part-sent left frame and asks for the whole frame again. */
static void left_led_slice_abandon(void) {
    left_led_cycle_active = false;
    left_frame_ready      = false;
    is31fl3731_set_pwm_buffer_dirty(ZSA_LED_DRIVER_LEFT, true);
}
#    else
#        define left_led_slice_abandon() ((void)0)
#    endif
#endif

static uint8_t nav_device_type;  /* enum zsa_nav_device_type */
static bool    nav_device_seen;  /* any EVT_NAV_PRESENT received yet */

/* ---- Right-half telemetry over the wired bus ---- *
 *
 * On USB the right half suspends ESB, so the SOC the left relays in
 * EVT_BATTERY stops being refreshed and the last value sits there looking
 * fresh. The right's TWIS slave stays live on the TRRS net though, and the
 * STM32 masters that bus whenever the cable is plugged — so read it there.
 * Polled slowly: it is a status field, and the bus is busy with the matrix. */
static struct zsa_right_telemetry right_tlm;
static bool     right_tlm_valid;
static uint32_t last_right_tlm_ms;
#define RIGHT_TLM_INTERVAL_MS 1000

/* Board-provided (wireless_voyager.c), like voyager_right_nrf_set_charge_limits(). */
extern bool voyager_right_nrf_read_telemetry(struct zsa_right_telemetry *out);

/* ---- Scan diagnostics (ZSA_SCAN_DIAG) ---- *
 *
 * Per-window pass and gap counters plus cumulative right-half read failures
 * and keyboard reports sent to the nRF. Finalized every
 * ZSA_SCAN_DIAG_INTERVAL_MS into scan_diag_last, sent as CMD_SCAN_DIAG and
 * served as the answer to ORYX_CMD_GET_SCAN_DIAG. Zero (version 0) until the
 * first window completes. Without ZSA_SCAN_DIAG none of it is built and the
 * oryx query answers version 0. */
#ifdef ZSA_SCAN_DIAG
static struct zsa_scan_diag scan_diag_last;
static uint32_t scan_diag_prev_ms;   /* previous pass */
static uint32_t scan_diag_window_ms; /* window start */
static bool     scan_diag_started;   /* a previous pass exists to measure from */
static uint16_t scan_diag_scans;
static uint16_t scan_diag_max_gap_ms;
static uint16_t scan_diag_over_5ms;
static uint16_t scan_diag_over_20ms;
static uint16_t scan_diag_kbd_reports; /* cumulative */
#    define SCAN_DIAG_GAP_5MS  5u
#    define SCAN_DIAG_GAP_20MS 20u

static inline void scan_diag_note_kbd_report(void) {
    scan_diag_kbd_reports++;
}
#else
static inline void scan_diag_note_kbd_report(void) {}
#endif

#ifdef DIGITIZER_MODE_TOUCHPAD
/* ---- Digitizer/PTP report + input-mode routing ---- *
 *
 * navigator_trackpad_ptp.c defines navigator_trackpad_output_touchpad(),
 * navigator_trackpad_output_touchpad_mouse() and
 * navigator_trackpad_wireless_input_mode() as weak (default: straight to USB,
 * no mode override), so wired-only builds without this module (e.g.
 * test_trackpad) are unaffected. The strong definitions below override them
 * at link time whenever this module is also linked in (e.g. fdprod_trackpad),
 * routing PTP reports over UART and shadowing the BLE host's input-mode
 * writes whenever we're not on USB.
 */
extern void send_digitizer_touchpad(report_digitizer_touchpad_t *report);
extern void send_digitizer_touchpad_mouse(report_digitizer_touchpad_mouse_t *report);

/* Shadow input-mode state, set from ZSA_MSG_EVT_DIGITIZER_MODE (the BLE
 * host's HID feature-report write, relayed by the nRF). Only trusted while
 * actually wireless (not on USB) — see navigator_trackpad_wireless_input_mode()
 * below. */
static uint8_t digitizer_wireless_mode     = 0; /* mirrors TRACKPAD_INPUT_MODE_MOUSE */
static bool    digitizer_wireless_mode_set = false;
#endif

/* ---- Nav capability announce ---- *
 *
 * QMK's nav support is compile-time (which modules a keymap pulls in).
 * We announce the compiled-in capability bitmask to the nRF at link-up so
 * it only runs nav-device detection — and only exposes the emulated-I2C
 * mirrors (trackball: 0x28 real bridge / 0x2D left-nRF mirror; trackpad:
 * 0x2C real pad / 0x2E left-nRF mirror, all left-plugged real / right-plugged
 * wireless) — when this build actually supports a nav device. Retried every
 * 1 s until the nRF acks with any EVT_NAV_PRESENT. */
static const uint8_t nav_cap_mask =
    0
#ifdef POINTING_DEVICE_ENABLE
    | ZSA_NAV_CAP_TRACKBALL
#endif
#ifdef DIGITIZER_ENABLE
    | ZSA_NAV_CAP_TRACKPAD
#endif
    ;
static bool     nav_announce_acked  = false;
static uint32_t last_nav_announce_ms = 0;
#define NAV_ANNOUNCE_INTERVAL_MS 1000

/* ---- Parser instance ---- */

static struct zsa_parser rx_parser;

/* ---- Field diagnostics (see "Diagnostic records" below) ---- */

/* This boot's link counters; uint16 ones saturate. */
static struct {
    uint16_t link_ups;
    uint16_t sd_overruns;
    uint16_t sd_framing;
    uint16_t sd_noise;
    uint16_t sd_parity;
    uint16_t sd_queue_full; /* RX DMA ring laps; keeps the record's RX-queue-full slot */
    uint16_t parser_resyncs;
    uint16_t crc_errors;
    uint16_t frame_aborts;
    uint32_t frames_rx;
    uint32_t frames_tx;
    uint32_t last_frame_ms; /* valid once frames_rx > 0 */
    uint32_t max_rx_gap_ms;
    bool     gap_armed;     /* the last frame arrived while Active */
    uint8_t  left_probes;   /* MCUboot probes sent (left rescue) */
    uint8_t  left_resets;   /* left nRF resets after an MCUboot answer */
} ldiag;

static inline void ldiag_inc(uint16_t *counter) {
    if (*counter != UINT16_MAX) {
        (*counter)++;
    }
}

static void diag_left_page_rx(const uint8_t *payload, uint16_t len);
static void radio_info_rx(const uint8_t *payload, uint16_t len);
static void host_slots_rx(const uint8_t *payload, uint16_t len);
static void blob_rx(const uint8_t *payload, uint16_t len);
static void diag_sd_errors_discard(void);

/* ---- Power stage (declared early for use in handle_rx_frame) ---- */

static enum zsa_idle_step idle_step = ZSA_IDLE_ACTIVE;
/* Last byte received from the nRF; a sleeping STM32 stays up a window after
 * it. */
static uint32_t last_rx_ms;
/* Idle time at which the next CMD_HIBERNATE is due. */
static uint32_t hibernate_due_ms;
/* The right half ACKed its cable ship command during this Sleep. */
static bool right_ship_acked;
/* Last right-half ship command attempt on the cable, 0 for none. */
static uint32_t right_ship_ms;

/* On the cable, sends the right half its ship command over I2C. True when
 * off the cable or the write was ACKed. */
static bool right_ship_on_cable(void) {
    if (!zsa_stm32_owns_right_bus()) {
        return true;
    }
    if (!voyager_right_nrf_ship()) {
        zsa_log("power: right ship NAK");
        return false;
    }
    zsa_log("power: right ship sent");
    return true;
}

/* ---- Boot power gate ---- *
 *
 * The STM32 shares the PMIC's rail with the left nRF and boots first, so after
 * a brownout it would light the matrix and flatten the cell again before the
 * nRF could read RSTCAUSE. keyboard_post_init_kb() therefore leaves the matrix
 * disabled and this gate decides.
 *
 * The nRF pushes EVT_POWER_VERDICT on every link-up. ZSA_POWER_CRITICAL means
 * the last PMIC reset was a brownout and there is no USB power: keep the matrix
 * dark, pulse the red status LED, then ask the nRF for ship mode. A verdict
 * without the flag — including the one re-sent when USB is plugged in mid
 * sequence — boots normally.
 *
 * Transitions:
 *   PG_WAIT     -> PG_CRITICAL  verdict with ZSA_POWER_CRITICAL
 *   PG_WAIT     -> PG_OK        verdict without it, or ZSA_POWER_GATE_TIMEOUT_MS
 *   PG_CRITICAL -> PG_DONE      pulse sequence finished
 *   PG_CRITICAL -> PG_OK        verdict without ZSA_POWER_CRITICAL
 *   PG_DONE     -> PG_OK        verdict without ZSA_POWER_CRITICAL
 */
enum zsa_power_gate {
    PG_WAIT = 0, /* no verdict yet, matrix held off */
    PG_OK,       /* matrix enabled, terminal until the next boot */
    PG_CRITICAL, /* running the red pulse sequence */
    PG_DONE,     /* dark, asking the nRF to ship */
};

#define POWER_PULSE_PERIOD_MS (ZSA_POWER_LED_ON_MS + ZSA_POWER_LED_OFF_MS)
#define POWER_PULSE_TOTAL_MS  (POWER_PULSE_PERIOD_MS * ZSA_POWER_LED_PULSES)

static enum zsa_power_gate power_gate       = PG_WAIT;
static uint32_t            power_gate_ms;       /* when the current state was entered */
static uint32_t            power_hibernate_ms;  /* last CMD_HIBERNATE sent in PG_DONE */

/* False while the gate holds the matrix off, so the other paths that enable it
 * cannot undo the hold. */
static inline bool power_gate_allows_rgb(void) {
    return power_gate == PG_OK;
}

static void power_gate_enter(enum zsa_power_gate next) {
    if (power_gate == next) {
        return;
    }
    power_gate    = next;
    power_gate_ms = timer_read32();
    zsa_log("power: gate -> %u", (unsigned)next);

#ifdef RGB_MATRIX_ENABLE
    if (next == PG_OK) {
        rgb_matrix_enable_noeeprom();
    }
#endif
}

/* CRITICAL only decides while nothing else has, so a late verdict cannot dark
 * a running keyboard. OK always wins, which is how USB plugged in during the
 * pulses gets back to a normal boot. */
static void power_gate_verdict(uint8_t flags) {
    if (power_gate == PG_OK) {
        return;
    }
    if (!(flags & ZSA_POWER_CRITICAL)) {
        power_gate_enter(PG_OK);
    } else if (power_gate == PG_WAIT) {
        power_gate_enter(PG_CRITICAL);
    }
}

/* Red channel of the pulse sequence, phase taken from the absolute clock since
 * PG_CRITICAL was entered so the cadence does not depend on the tick rate. */
static uint8_t power_gate_red(void) {
    uint32_t t = timer_elapsed32(power_gate_ms);
    if (t >= POWER_PULSE_TOTAL_MS) {
        return ZSA_STATUS_LED_OFF;
    }
    return (t % POWER_PULSE_PERIOD_MS) < ZSA_POWER_LED_ON_MS ? ZSA_STATUS_LED_ON : ZSA_STATUS_LED_OFF;
}

static void power_gate_task(void) {
#ifdef RGB_MATRIX_ENABLE
    /* Re-assert the hold, so a runtime enable cannot lift it before the verdict. */
    if (power_gate != PG_OK && rgb_matrix_is_enabled()) {
        rgb_matrix_disable_noeeprom();
    }
#endif

    switch (power_gate) {
        case PG_WAIT:
            /* No verdict in time: the nRF is dead, in serial recovery, or on a
             * build that does not send one. Light the matrix. */
            if (timer_elapsed32(power_gate_ms) >= ZSA_POWER_GATE_TIMEOUT_MS) {
                power_gate_enter(PG_OK);
            }
            break;

        case PG_CRITICAL:
            if (timer_elapsed32(power_gate_ms) >= POWER_PULSE_TOTAL_MS) {
                power_gate_enter(PG_DONE);
                /* Best effort: the left goes down whatever the right answers. */
                right_ship_on_cable();
                zsa_wireless_cmd_hibernate();
                power_hibernate_ms = timer_read32();
            }
            break;

        case PG_DONE:
            if (timer_elapsed32(power_hibernate_ms) >= ZSA_POWER_HIBERNATE_RETRY_MS) {
                right_ship_on_cable();
                zsa_wireless_cmd_hibernate();
                power_hibernate_ms = timer_read32();
            }
            break;

        default:
            break;
    }
}

/* ---- Helpers ---- */

void zsa_wireless_send_frame(uint8_t type, const uint8_t *payload, uint16_t len) {
    /* Sized for the worst case: (ZSA_LOG_MAX_PAYLOAD + ZSA_FRAME_OVERHEAD) * 2 + 1
     * (every payload byte escapes). static is safe because QMK runs one cooperative
     * task for the keymap/uart path — no reentrancy. */
    static uint8_t buf[(ZSA_LOG_MAX_PAYLOAD + ZSA_FRAME_OVERHEAD) * 2 + 1];
    if (len > ZSA_LOG_MAX_PAYLOAD) {
        return;
    }
    uint16_t frame_len = zsa_frame_encode(buf, type, payload, len);
    zsa_uart_transmit(buf, frame_len);
    ldiag.frames_tx++;
}

static void send_command(uint8_t type) {
    zsa_wireless_send_frame(type, NULL, 0);
}

/* Why a pass in Sleep did not stop; SB_NONE: it stopped. */
enum sleep_block {
    SB_NONE = 0,
    SB_WINDOW,       /* running window after a wake */
    SB_POWER,        /* STOP unsupported, VBUS or cable */
    SB_BOOST,        /* nav probe window open or boost claim not settled */
    SB_STATUS_LED,   /* a status LED owned */
    SB_KEY_HELD,     /* a key down in the matrix */
    SB_LEDS,         /* black frame not settled */
    SB_STRETCH,      /* last stretch before hibernate or a nav window */
    SB_NAV_NO_HOOK,  /* left nav device without hooks */
    SB_NAV_FAILED,   /* enter refused or poll error limit, see nav_fail */
    SB_NAV_NOT_IDLE, /* normal read path has data pending */
    SB_I2C_BUSY,     /* ChibiOS I2C driver stopped or bus busy */
    SB_COUNT,
};

/* What ended a Sleep. */
enum sleep_end {
    SE_NONE = 0,
    SE_KEY,          /* matrix activity */
    SE_POINTER,      /* pointing activity from the normal read path */
    SE_INPUT_OTHER,  /* other input activity */
    SE_NAV_POLL,     /* the STOP poll returned activity */
    SE_NAV_FOUND,    /* a Sleep nav window found a device */
    SE_USB,          /* USB host */
    SE_TRANSPORT,    /* switch to wireless */
    SE_DFU_PAIRING,  /* update or pairing in progress */
    SE_PAIR_CONFIRM, /* pairing confirmation */
    SE_DFU_START,    /* update started */
    SE_DFU_AWAKE,    /* update session or step under way */
    SE_BLE_MENU,     /* Bluetooth bank menu open */
    SE_DIAG_VIEW,    /* diagnostic view open */
};

static void sleep_exit_for(uint8_t why);
static void send_usb_state(bool connected);
static void send_trrs_state(bool plugged);
static void send_idle_state(enum zsa_idle_step step);
static void right_telemetry_task(void);
static bool usb_hid_on_usb(void);
static void active_pace_init(void);

/* A USB host, as opposed to a wall charger or an unplugged cable. VBUS alone
 * is a charger: it raises the D+ pull-up, no host ever resets the bus, and the
 * USBv1 driver walks USB_READY -> USB_SUSPENDED on the idle bus (SUSP ISR ->
 * _usb_suspend()). USB_SUSPENDED is therefore only a host when the driver was
 * configured before it suspended — selective suspend. _usb_suspend() records
 * that in saved_state; _usb_wakeup() restores state from it.
 *
 * saved_state also survives an unplug, so usb_configured tracks whether the
 * enumeration behind it belongs to the current VBUS session; it is cleared
 * when VBUS goes away. VBUS comes from the nRF as EVT_VBUS_STATE. */
static bool usb_configured;

static bool usb_host_present(void) {
#ifdef ZSA_BENCH_FORCE_NO_HOST
    /* Bench knob: report no USB host regardless of the bus state. */
    return false;
#endif
    usbstate_t state = usbGetDriverStateI(&USB_DRIVER);
    if (state == USB_ACTIVE) {
        usb_configured = true;
    }
    return nrf_vbus_present && usb_configured &&
           (state == USB_ACTIVE || (state == USB_SUSPENDED && USB_DRIVER.saved_state == USB_ACTIVE));
}

/* Transport reported to the nRF as CMD_USB_STATE. PENDING exists only until
 * the first decision after boot: VBUS present without enumeration yet, or no
 * EVT_VBUS_STATE yet. Each wait lasts ZSA_USB_HANDOVER_GRACE_MS. */
enum usb_transport {
    UT_PENDING,
    UT_BLE,
    UT_USB,
};

static bool     vbus_seen;          /* any EVT_VBUS_STATE received since boot */
static uint32_t vbus_present_ms;    /* VBUS last became present */
static uint32_t vbus_wait_ms;       /* boot, then link-up: start of the wait for a first EVT_VBUS_STATE */
static bool     transport_decided;  /* left PENDING since boot */

static enum usb_transport usb_transport(void) {
    if (usb_host_present()) {
        transport_decided = true;
        return UT_USB;
    }
    if (!transport_decided) {
        bool waiting = vbus_seen ? nrf_vbus_present && timer_elapsed32(vbus_present_ms) < ZSA_USB_HANDOVER_GRACE_MS
                                 : timer_elapsed32(vbus_wait_ms) < ZSA_USB_HANDOVER_GRACE_MS;
        if (waiting) {
            return UT_PENDING;
        }
        transport_decided = true;
    }
    return UT_BLE;
}

/* Send all current STM32 state to nRF — called on link establishment */
static void send_full_state(void) {
    enum usb_transport t = usb_transport();
    if (t != UT_PENDING) {
        send_usb_state(t == UT_USB);
    }
    send_trrs_state(zsa_trrs_plugged());
    send_idle_state(idle_step);
}

/* Announce compiled-in nav capabilities to the nRF once the link is up,
 * retrying every 1 s until acked with an EVT_NAV_PRESENT. Sent even when the
 * bitmask is 0 (tells the nRF to disable nav detection for this build). */
static void nav_announce_task(void) {
    if (!link_ready || nav_announce_acked) {
        return;
    }
    if (last_nav_announce_ms != 0 &&
        timer_elapsed32(last_nav_announce_ms) < NAV_ANNOUNCE_INTERVAL_MS) {
        return;
    }
    struct zsa_nav_enable en = { .enabled = nav_cap_mask };
    zsa_wireless_send_frame(ZSA_MSG_CMD_NAV_ENABLE, (const uint8_t *)&en, sizeof(en));
    last_nav_announce_ms = timer_read32();
}

/* ---- Left nav boost ---- *
 *
 * The left boost powers the left nav connector. The left nRF keeps it off on
 * VBUS, on with the TRRS cable plugged, and otherwise on only while
 * CMD_NAV_BOOST claims it (off for a build without nav support, CMD_NAV_ENABLE
 * 0). A left nav device sits on our own bus and cannot answer with the boost
 * off, so the claim is held while one answers at its real address, and
 * otherwise only for a probe window: the claim goes out, the real addresses
 * are probed every NAV_PROBE_KICK_MS from NAV_PROBE_FIRST_KICK_MS on, and the
 * claim is dropped after ZSA_NAV_PROBE_WINDOW_MS unless a device answered.
 * Windows open at link-up, on leaving Sleep, when a present device stops
 * answering, every ZSA_NAV_PROBE_INTERVAL_MS while Active and every
 * ZSA_NAV_PROBE_SLEEP_INTERVAL_MS of Sleep time (STOP included). A device found
 * by a Sleep window wakes the board. None while the connector is powered anyway
 * (VBUS or cable). The supervisor's own probes stop once a device is up on the
 * mirror, so on VBUS without the cable the real addresses are still probed
 * every ZSA_NAV_PROBE_INTERVAL_MS, with no claim: VBUS feeds the rail. */
#define NAV_PROBE_FIRST_KICK_MS 40
#define NAV_PROBE_KICK_MS 30
/* Longest a window stays open past ZSA_NAV_PROBE_WINDOW_MS while a device that
 * answered is being set up. */
#define NAV_PROBE_PENDING_MAX_MS 1000

static bool     nav_boost_sent;            /* last claim sent */
static bool     nav_boost_dirty = true;    /* the nRF may not hold the claim */
static bool     nav_window_open;
static bool     nav_window_request = true; /* open a window at the next chance */
static uint32_t nav_window_start_ms;
static uint32_t nav_window_end_ms;
static uint8_t  nav_window_kicks;
static bool     nav_window_sleep;      /* opened by the Sleep interval */
static uint32_t nav_sleep_due_ms;      /* next Sleep window, in sleep_clock_ms() time */
static bool     nav_left_present;
static uint32_t nav_vbus_probe_ms;     /* last real-address probe on VBUS */
#if defined(NAVIGATOR_TRACKPAD_DEBUG)
static uint8_t  nav_boost_debug;       /* ZSA_NAV_BOOST_DEBUG_*, power tests */
static uint8_t  nav_boost_debug_sends; /* claims sent, wraps */
static uint32_t nav_boost_debug_sent_ms; /* when the last claim was sent */

void zsa_nav_boost_debug_set(uint8_t mode) {
    nav_boost_debug = mode;
    nav_boost_dirty = true;
    if (mode == ZSA_NAV_BOOST_DEBUG_NONE) {
        nav_window_request = true;
    }
    zsa_log("power: nav boost debug %u", mode);
}

uint8_t zsa_nav_boost_debug_mode(void) {
    return nav_boost_debug;
}

bool zsa_nav_boost_debug_sent(void) {
    return nav_boost_sent;
}

uint8_t zsa_nav_boost_debug_sends(void) {
    return nav_boost_debug_sends;
}

uint32_t zsa_nav_boost_debug_sent_ms(void) {
    return nav_boost_debug_sent_ms;
}
#endif

static uint32_t sleep_clock_ms(void);

static bool nav_left_local(void) {
    return zsa_nav_trackball_probe_state() == ZSA_NAV_PROBE_LOCAL || zsa_nav_trackpad_probe_state() == ZSA_NAV_PROBE_LOCAL;
}

static bool nav_left_pending(void) {
    return zsa_nav_trackball_local_pending() || zsa_nav_trackpad_local_pending();
}

static void send_nav_boost(bool needed) {
    struct zsa_nav_boost b = {.needed = needed ? 1 : 0};
    zsa_wireless_send_frame(ZSA_MSG_CMD_NAV_BOOST, (const uint8_t *)&b, sizeof(b));
    nav_boost_sent  = needed;
    nav_boost_dirty = false;
#if defined(NAVIGATOR_TRACKPAD_DEBUG)
    nav_boost_debug_sent_ms = timer_read32();
    nav_boost_debug_sends++;
#endif
}

static void nav_window_close(void) {
    nav_window_open   = false;
    nav_window_sleep  = false;
    nav_window_end_ms = timer_read32();
    if (idle_step != ZSA_IDLE_ACTIVE) {
        nav_sleep_due_ms = sleep_clock_ms() + ZSA_NAV_PROBE_SLEEP_INTERVAL_MS;
    }
}

/* Sleep windows apply: nav support, a link, and the connector unpowered. */
static bool nav_sleep_windows(void) {
    return nav_cap_mask != 0 && link_ready && !nrf_vbus_present && !zsa_trrs_plugged();
}

/* The nRF holds the final claim: STOP may follow. */
static bool nav_boost_settled(void) {
    return nav_cap_mask == 0 || !link_ready || (!nav_window_open && !nav_boost_dirty);
}

static void nav_boost_task(void) {
    if (nav_cap_mask == 0 || !link_ready) {
        return;
    }

    bool present = nav_left_local();
    if (nav_left_present && !present) {
        nav_window_request = true;
    }
    nav_left_present = present;

    if (nrf_vbus_present || zsa_trrs_plugged()) {
        nav_window_request = false;
        if (nav_window_open) {
            nav_window_close();
        }
        /* VBUS without the cable: a device latched on the mirror is never
         * moved by the supervisor's own probes, so probe the real addresses. */
        if (nrf_vbus_present && !zsa_trrs_plugged() && !present && !zsa_wireless_dfu_active() && timer_elapsed32(nav_vbus_probe_ms) >= ZSA_NAV_PROBE_INTERVAL_MS) {
            nav_vbus_probe_ms = timer_read32();
            zsa_nav_trackball_probe_local();
            zsa_nav_trackpad_probe_local();
        }
        nav_window_end_ms = timer_read32();
    } else if (nav_window_open) {
        uint32_t elapsed = timer_elapsed32(nav_window_start_ms);
        if (present) {
            bool wake = nav_window_sleep && idle_step != ZSA_IDLE_ACTIVE;
            nav_window_close();
            if (wake) {
                /* A device plugged while asleep: input. */
                zsa_log("power: left nav found in sleep");
                last_pointing_device_activity_trigger();
                sleep_exit_for(SE_NAV_FOUND);
            }
        } else if (elapsed >= ZSA_NAV_PROBE_WINDOW_MS && (!nav_left_pending() || elapsed >= ZSA_NAV_PROBE_WINDOW_MS + NAV_PROBE_PENDING_MAX_MS)) {
            nav_window_close();
        } else if (elapsed >= NAV_PROBE_FIRST_KICK_MS + (uint32_t)nav_window_kicks * NAV_PROBE_KICK_MS) {
            nav_window_kicks++;
            zsa_nav_trackball_probe_local();
            zsa_nav_trackpad_probe_local();
        }
    } else if (!present && !zsa_wireless_dfu_active()) {
        bool due_sleep = idle_step != ZSA_IDLE_ACTIVE && sleep_clock_ms() >= nav_sleep_due_ms;
        bool due       = due_sleep || (idle_step == ZSA_IDLE_ACTIVE && timer_elapsed32(nav_window_end_ms) >= ZSA_NAV_PROBE_INTERVAL_MS);
        if (nav_window_request || due) {
            nav_window_request  = false;
            nav_window_open     = true;
            nav_window_sleep    = due_sleep;
            nav_window_start_ms = timer_read32();
            nav_window_kicks    = 0;
        }
    }

    bool needed = present || nav_window_open;
#if defined(NAVIGATOR_TRACKPAD_DEBUG)
    if (nav_boost_debug != ZSA_NAV_BOOST_DEBUG_NONE) {
        needed = nav_boost_debug == ZSA_NAV_BOOST_DEBUG_ON;
    }
#endif
    if (needed != nav_boost_sent || nav_boost_dirty) {
        send_nav_boost(needed);
    }
}

/* Fail-safe gate for the indicators. The nRF refreshes the pair state every
 * second; a lapse means the link is gone, and a stale state must not leave the
 * LED lit. pair_state_seen covers boot, where last_pair_state_ms and
 * timer_read32() are both near 0. */
static bool pair_state_fresh(void) {
    return link_ready && pair_state_seen && timer_elapsed32(last_pair_state_ms) < ZSA_PAIR_STATE_STALE_MS;
}

/* The bank table is refreshed every ZSA_BLE_BANKS_INTERVAL_MS. */
static bool banks_fresh(void) {
    return link_ready && banks_seen && timer_elapsed32(last_banks_ms) < ZSA_BLE_BANKS_STALE_MS;
}

/* A pairing starting is worth showing: leave Sleep, which restores the matrix
 * the way it was. Discoverability deliberately does not do this — it can run
 * for two minutes and would pin the LEDs on. */
static void pair_confirm_wake(void) {
    sleep_exit_for(SE_PAIR_CONFIRM);
}

bool zsa_wireless_dfu_active(void) {
    return nrf_dfu_active;
}

bool zsa_wireless_link_mismatch(void) {
    return link_ready && link_state_seen && nrf_link_state == ZSA_LINK_STATE_MISMATCH &&
           timer_elapsed32(last_link_state_ms) < ZSA_LINK_STATE_STALE_MS;
}

/* Enter/leave the inert update state. Releases everything held on the way in
 * and on the way out, so a key swallowed mid-press cannot leave a stuck
 * report. The matrix is left alone — it keeps doing whatever the user's
 * config was doing, including staying off. */
static void dfu_set_active(bool active) {
    if (active == nrf_dfu_active) {
        return;
    }
    nrf_dfu_active = active;
    zsa_log("dfu: %s", active ? "active" : "idle");

    /* An update produces no key activity, so leave Sleep rather than let the
     * board power down mid-transfer. */
    if (active) {
        sleep_exit_for(SE_DFU_START);
        ble_menu_close();
    }

    clear_keyboard();
}

/* Ages out a state that stopped being refreshed. */
static void dfu_state_task(void) {
    if ((nrf_dfu_active || nrf_dfu_keep_awake) && timer_elapsed32(last_dfu_state_ms) >= ZSA_DFU_STATE_STALE_MS) {
        nrf_dfu_keep_awake = false;
        dfu_set_active(false);
    }
}

static void handle_rx_frame(const struct zsa_frame *frame) {
    switch (frame->type) {
        case ZSA_MSG_LINK_UP:
            if (!link_ready) {
                vbus_wait_ms = timer_read32();
            }
            link_ready = true;
            ldiag_inc(&ldiag.link_ups);
            /* Reply (rate-limited) so the nRF's link-probe loop latches even
             * when we were already up: after an nRF-only reboot it probes
             * LINK_UP every 100 ms and stops only on receiving ours — without
             * this reply the half-open link probes forever. */
            if (timer_elapsed32(last_link_up_ms) >= LINK_UP_INTERVAL_MS) {
                send_command(ZSA_MSG_LINK_UP);
                last_link_up_ms = timer_read32();
            }
            /* Link (re)established — the nRF may have rebooted, so re-announce
             * our nav capabilities immediately and wait for a fresh ack. */
            nav_announce_acked   = false;
            last_nav_announce_ms = 0;
            nav_device_seen      = false;
            /* The nRF drops the boost claim on LINK_UP and on reboot. */
            nav_boost_dirty = true;
            /* Same reasoning for the power budget: forget what the old link
             * said until the nRF re-reports its real budget (sent right after
             * link-up). Back to DEFAULT, the profile the PMICs are already on.
             * An nRF that rebooted also lost its runtime input limit, so what
             * we commanded is no longer in force. */
            nrf_power_budget_ma = ZSA_PWR_BUDGET_DEFAULT_MA;
            pwr_budget_seen     = false;
            limits_commanded    = false;
            /* An nRF that rebooted lost its DFU lock, so nothing is being
             * flashed any more. send_nrf_state() re-asserts it right after
             * this if the update is in fact still running. The DFU phase is
             * deliberately left alone: the reboot this link-up follows is
             * usually the swap itself, and the new image re-asserts SETTLE. */
            dfu_set_active(false);
            nrf_dfu_keep_awake = false;
            /* nrf_vbus_present is left alone: the nRF re-reports it right
             * after link-up via send_nrf_state(). */
            send_full_state();
            break;

        case ZSA_MSG_EVT_BLE_STATUS:
            if (frame->len >= sizeof(struct zsa_ble_status)) {
                const struct zsa_ble_status *s = (const struct zsa_ble_status *)frame->payload;
                bool connected = s->connected != 0;
                /* Re-sent as a level every second: act on changes only. */
                if (connected != nrf_ble_connected) {
                    nrf_ble_connected = connected;
#ifdef COMMUNITY_MODULE_ORYX_ENABLE
                    if (!connected) {
                        oryx_ble_link_down();
                    }
#endif
                }
                nrf_ble_device_idx = s->device_idx;
            }
            break;

        case ZSA_MSG_EVT_BATTERY:
            /* Left firmware that predates right_flags sends only three bytes. */
            if (frame->len >= ZSA_BATTERY_STATUS_LEN_V1) {
                const struct zsa_battery_status *b = (const struct zsa_battery_status *)frame->payload;
                nrf_battery_soc       = b->soc;
                nrf_battery_right_soc = b->right_soc;
                nrf_battery_flags     = b->flags;

                nrf_battery_right_flags_known = frame->len >= sizeof(struct zsa_battery_status);
                nrf_battery_right_flags       = nrf_battery_right_flags_known ? b->right_flags : 0;

                last_battery_ms = timer_read32();
                battery_seen    = true;
            }
            break;

        case ZSA_MSG_EVT_BATTERY_DETAIL:
            if (frame->len >= sizeof(struct zsa_battery_detail_event)) {
                const struct zsa_battery_detail_event *d = (const struct zsa_battery_detail_event *)frame->payload;
                nrf_detail_left  = d->left;
                nrf_detail_right = d->right;
                last_detail_ms   = timer_read32();
                detail_seen      = true;
            }
            break;

        case ZSA_MSG_EVT_BLE_IDENTITY:
            if (frame->len >= sizeof(struct zsa_ble_identity)) {
                memcpy(&nrf_ble_identity, frame->payload, sizeof(nrf_ble_identity));
                last_ble_identity_ms = timer_read32();
                ble_identity_seen    = true;
            }
            break;

        case ZSA_MSG_EVT_PMIC_RAILS:
            if (frame->len >= sizeof(struct zsa_pmic_rails_event)) {
                memcpy(&nrf_pmic_rails, frame->payload, sizeof(nrf_pmic_rails));
                last_pmic_rails_ms = timer_read32();
                pmic_rails_seen    = true;
            }
            break;

#ifdef COMMUNITY_MODULE_ORYX_ENABLE
        case ZSA_MSG_EVT_ORYX_FROM_HOST:
            if (frame->len == ZSA_ORYX_REPORT_LEN) {
                oryx_receive_ble(frame->payload, ZSA_ORYX_REPORT_LEN);
            }
            break;
#endif

        case ZSA_MSG_EVT_PAIR_STATE:
            if (frame->len >= sizeof(struct zsa_pair_state)) {
                const struct zsa_pair_state *p = (const struct zsa_pair_state *)frame->payload;
                /* ACTIVE = discoverable (pairing mode advertising). */
                nrf_discovery_active = (p->state == ZSA_PAIR_ACTIVE);
                /* CONFIRM = an SMP pairing is running. */
                if (p->state == ZSA_PAIR_CONFIRM && nrf_pair_state != ZSA_PAIR_CONFIRM) {
                    pair_confirm_wake();
                }
                nrf_pair_state     = p->state;
                last_pair_state_ms = timer_read32();
                pair_state_seen    = true;
            }
            break;

        case ZSA_MSG_EVT_BLE_BANKS:
            if (frame->len >= sizeof(struct zsa_ble_banks)) {
                const struct zsa_ble_banks prev = nrf_banks;
                const bool prev_fresh           = banks_fresh();
                memcpy(&nrf_banks, frame->payload, sizeof(nrf_banks));
                last_banks_ms = timer_read32();
                banks_seen    = true;
                /* A bank becoming connected closes the menu after a delay. */
                if (prev_fresh && nrf_banks.state == ZSA_BLE_BANK_STATE_CONNECTED &&
                    (prev.state != ZSA_BLE_BANK_STATE_CONNECTED || prev.active != nrf_banks.active)) {
                    ble_menu_close_soon();
                }
            }
            break;

        case ZSA_MSG_EVT_LED_STATE:
            if (frame->len >= sizeof(struct zsa_led_state)) {
                const struct zsa_led_state *l = (const struct zsa_led_state *)frame->payload;
                nrf_led_state = l->leds;
            }
            break;

        case ZSA_MSG_EVT_LED_RAIL:
            if (frame->len >= sizeof(struct zsa_led_rail_state)) {
                const struct zsa_led_rail_state *r = (const struct zsa_led_rail_state *)frame->payload;
#ifdef RGB_MATRIX_ENABLE
                bool rail_on = (r->rails & ZSA_LED_RAIL_LEFT) != 0;
                // The nRF also reports this on unrelated transitions (usb_connected,
                // idle_step), so only resync on the OFF->ON edge - rail power actually
                // returning after Sleep. A repeated "on" report is a no-op.
                if (rail_on && !left_led_rail_on && idle_step == ZSA_IDLE_ACTIVE && power_gate_allows_rgb()) {
                    // The rail powers the left chip, which is not supervised:
                    // resync it here. The right one goes through the supervisor.
                    // The resync clears the chip's PWM registers, so a
                    // part-sent frame has to start over.
                    left_led_slice_abandon();
                    is31fl3731_resync(ZSA_LED_DRIVER_LEFT);
                    voyager_right_led_resync();
                }
                left_led_rail_on = rail_on;
#endif
            }
            break;

        case ZSA_MSG_EVT_POWER_VERDICT:
            if (frame->len >= sizeof(struct zsa_power_verdict)) {
                const struct zsa_power_verdict *v = (const struct zsa_power_verdict *)frame->payload;
                power_gate_verdict(v->flags);
            }
            break;

        case ZSA_MSG_QUERY_USB_STATE: {
            enum usb_transport t = usb_transport();
            if (t != UT_PENDING) {
                send_usb_state(t == UT_USB);
            }
            break;
        }

        case ZSA_MSG_EVT_NAV_PRESENT:
            /* The nRF acks a capability announce with the currently detected
             * device type (possibly 0=none) and re-sends on any presence change. */
            nav_announce_acked = true;
            if (frame->len >= sizeof(struct zsa_nav_present)) {
                const struct zsa_nav_present *p = (const struct zsa_nav_present *)frame->payload;
                nav_device_type = p->device_type;
                nav_device_seen = true;
            }
            break;

#ifdef DIGITIZER_MODE_TOUCHPAD
        case ZSA_MSG_EVT_DIGITIZER_MODE:
            if (frame->len >= sizeof(struct zsa_digitizer_mode)) {
                const struct zsa_digitizer_mode *m = (const struct zsa_digitizer_mode *)frame->payload;
                digitizer_wireless_mode     = m->mode;
                digitizer_wireless_mode_set = true;
            }
            break;
#endif

        case ZSA_MSG_EVT_PWR_BUDGET:
            if (frame->len >= sizeof(struct zsa_pwr_budget)) {
                const struct zsa_pwr_budget *p = (const struct zsa_pwr_budget *)frame->payload;
                /* Re-derive on the next loop iteration, not the next 5 s
                 * tick: this is the event that makes the rate change. The
                 * budget is a level resent every second, so only a real change
                 * may do it — otherwise every resend re-commands both halves,
                 * and the right answers each command with a PMIC readback. */
                if (!pwr_budget_seen || p->budget_ma != nrf_power_budget_ma) {
                    last_pwr_maintain_ms = 0;
                }
                (void)zsa_charge_stability_source(&chg_stab, p->budget_ma);
                nrf_power_budget_ma = p->budget_ma;
                pwr_budget_seen     = true;
            }
            break;

        case ZSA_MSG_EVT_VBUS_STATE:
            if (frame->len >= sizeof(struct zsa_vbus_state)) {
                const struct zsa_vbus_state *v = (const struct zsa_vbus_state *)frame->payload;
                bool present = v->present != 0;
                vbus_seen    = true;
                if (present != nrf_vbus_present) {
                    nrf_vbus_present = present;
                    if (present) {
                        vbus_present_ms = timer_read32();
                    } else {
                        usb_configured = false;
                        zsa_charge_stability_reset(&chg_stab);
                    }
                    /* The PMICs dropped their input limit back to the startup
                     * value when VBUS went away, so whatever we commanded is
                     * no longer in force. Without this, replugging the same
                     * source computes the same limits, sees no change, and
                     * leaves the board on the default profile until the next
                     * 5 s tick. */
                    limits_commanded = false;
                    hibernate_due_ms = ZSA_HIBERNATE_TIMEOUT_MS;
                    right_ship_acked = false;
                    zsa_wireless_vbus_changed(present);
                }
            }
            break;

        case ZSA_MSG_EVT_DFU_STATE:
            if (frame->len >= 1) {
                const struct zsa_dfu_progress *d = (const struct zsa_dfu_progress *)frame->payload;
                last_dfu_state_ms = timer_read32();
                dfu_set_active(d->active != 0);
                nrf_dfu_keep_awake = frame->len >= 4 && (d->flags & ZSA_DFU_FLAG_KEEP_AWAKE) != 0;
                /* Older senders carry `active` alone: no phase to show. */
                if (frame->len >= 3) {
                    nrf_dfu_target = d->target;
                    nrf_dfu_phase  = d->phase;
                } else {
                    nrf_dfu_target = ZSA_DFU_TARGET_NONE;
                    nrf_dfu_phase  = ZSA_DFU_PHASE_IDLE;
                }
                last_dfu_phase_ms = timer_read32();
                dfu_phase_seen    = true;
            }
            break;

        case ZSA_MSG_EVT_LINK_STATE:
            if (frame->len >= sizeof(struct zsa_link_state)) {
                const struct zsa_link_state *l = (const struct zsa_link_state *)frame->payload;
                nrf_link_state     = l->state;
                last_link_state_ms = timer_read32();
                link_state_seen    = true;
                zsa_nav_link_received(&nav_link_age, last_link_state_ms);
            }
            break;

        case ZSA_MSG_EVT_DIAG:
            diag_left_page_rx(frame->payload, frame->len);
            break;

        case ZSA_MSG_EVT_RADIO_INFO:
            radio_info_rx(frame->payload, frame->len);
            break;

        case ZSA_MSG_EVT_HOST_SLOTS:
            host_slots_rx(frame->payload, frame->len);
            break;

        case ZSA_MSG_EVT_BLOB:
            blob_rx(frame->payload, frame->len);
            break;

        case ZSA_MSG_DFU_ENTER:
            /* Frames are dispatched from bluetooth_task(), so this resets
             * inline rather than deferring. Releases any held key first — the
             * nRF keeps reporting the last HID state, and the STM32 is about
             * to stop sending. No ack: ignition announces DFU_READY itself. */
            zsa_log("dfu: entering bootloader");
            clear_keyboard();
            zsa_wireless_enter_bootloader();
            break;

        default:
            break;
    }
}

/* ---- Public API (wireless.h) ---- */

bool zsa_wireless_ble_connected(void) {
    return nrf_ble_connected;
}

bool zsa_wireless_discovery_active(void) {
    return nrf_discovery_active;
}

bool zsa_wireless_pairing_active(void) {
    return nrf_pair_state == ZSA_PAIR_CONFIRM && pair_state_fresh();
}

uint8_t zsa_wireless_ble_bank_view(uint8_t bank) {
    if (bank >= ZSA_BLE_BANK_COUNT || !banks_fresh()) {
        return ZSA_BLE_BANK_VIEW_UNKNOWN;
    }
    if (bank == nrf_banks.active) {
        switch (nrf_banks.state) {
            case ZSA_BLE_BANK_STATE_CONNECTING:
                return ZSA_BLE_BANK_VIEW_CONNECTING;
            case ZSA_BLE_BANK_STATE_PAIRING:
                return ZSA_BLE_BANK_VIEW_PAIRING;
            case ZSA_BLE_BANK_STATE_CONNECTED:
                return ZSA_BLE_BANK_VIEW_CONNECTED;
            default:
                break;
        }
    }
    return (nrf_banks.stored & (1u << bank)) ? ZSA_BLE_BANK_VIEW_STORED : ZSA_BLE_BANK_VIEW_EMPTY;
}

uint8_t zsa_wireless_battery_soc(void) {
    return nrf_battery_soc;
}

uint8_t zsa_wireless_battery_right_soc(void) {
    return nrf_battery_right_soc;
}

uint8_t zsa_wireless_battery_flags(void) {
    return nrf_battery_flags;
}

bool zsa_wireless_battery_fresh(void) {
    return link_ready && battery_seen && timer_elapsed32(last_battery_ms) < BATTERY_STALE_MS;
}

bool zsa_wireless_right_telemetry(struct zsa_right_telemetry *out) {
    if (!right_tlm_valid) {
        return false;
    }
    *out = right_tlm;
    return true;
}

uint16_t zsa_wireless_power_budget_ma(void) {
    return nrf_power_budget_ma;
}

bool zsa_wireless_vbus_present(void) {
    return nrf_vbus_present;
}

#ifdef RGB_MATRIX_ENABLE
uint8_t zsa_wireless_led_val(void) {
    uint8_t v = rgb_matrix_config.hsv.v;

    if (nrf_vbus_present && v > ZSA_WIRED_LED_VAL_CAP) {
        v = ZSA_WIRED_LED_VAL_CAP;
    }
    return v;
}

/* Strong override of the matrix's weak HSV->RGB hook, so the built-in effect
 * engine is capped too: the keymap only paints some layers itself and leaves
 * the rest to the animations. Every effect runner converts through here. */
rgb_t rgb_matrix_hsv_to_rgb(hsv_t hsv);
rgb_t rgb_matrix_hsv_to_rgb(hsv_t hsv) {
    uint8_t cap = zsa_wireless_led_val();

    if (hsv.v > cap) {
        hsv.v = cap;
    }
    return hsv_to_rgb(hsv);
}
#endif

void zsa_wireless_query_ble_status(void) {
    send_command(ZSA_MSG_QUERY_BLE_STATUS);
}

void zsa_wireless_query_battery(void) {
    send_command(ZSA_MSG_QUERY_BATTERY);
}

void zsa_wireless_cmd_hibernate(void) {
    send_command(ZSA_MSG_CMD_HIBERNATE);
}

static void send_ble_bank(uint8_t op, uint8_t bank) {
    struct zsa_ble_bank_cmd cmd = {.op = op, .bank = bank};
    zsa_wireless_send_frame(ZSA_MSG_CMD_BLE_BANK, (const uint8_t *)&cmd, sizeof(cmd));
}

bool zsa_wireless_link_ready(void) {
    return link_ready;
}

uint8_t zsa_wireless_nav_device_type(void) {
    return nav_device_type;
}

bool zsa_wireless_nav_device_seen(void) {
    return nav_device_seen;
}

/* Weak defaults: that nav driver is not linked into this build, so it has not
 * looked. Distinct from "looked and found nothing" — see enum zsa_nav_probe. */
__attribute__((weak)) uint8_t zsa_nav_trackball_probe_state(void) {
    return ZSA_NAV_PROBE_UNSUPPORTED;
}

__attribute__((weak)) uint8_t zsa_nav_trackpad_probe_state(void) {
    return ZSA_NAV_PROBE_UNSUPPORTED;
}

__attribute__((weak)) void zsa_nav_trackball_probe_local(void) {}

__attribute__((weak)) void zsa_nav_trackpad_probe_local(void) {}

__attribute__((weak)) bool zsa_nav_trackball_local_pending(void) {
    return false;
}

__attribute__((weak)) bool zsa_nav_trackpad_local_pending(void) {
    return false;
}

__attribute__((weak)) const zsa_nav_sleep_ops_t *zsa_nav_trackball_sleep_ops(void) {
    return NULL;
}

__attribute__((weak)) const zsa_nav_sleep_ops_t *zsa_nav_trackpad_sleep_ops(void) {
    return NULL;
}

/* ---- Nav presence (telemetry nav_* and CMD_NAV_STATE) ---- *
 *
 * zsa_nav_presence() decides; this feeds it. The right half's report from the
 * left nRF counts only while EVT_LINK_STATE is fresh (zsa_nav_link_fresh(),
 * held through Sleep) and says OK, and
 * ZSA_NAV_RIGHT_SETTLE_MS after that and the announce ack both hold, so the
 * right has had time to probe. The level goes to the nRF on every change and
 * every ZSA_NAV_STATE_INTERVAL_MS, at least NAV_STATE_STAGGER_MS after the
 * last 1 s periodic frame (TRRS_STATE, RIGHT_TELEMETRY, SCAN_DIAG if built). */
#define NAV_STATE_STAGGER_MS 250
#define NAV_STATE_MIN_GAP_MS 100

static bool     nav_right_linked;    /* fresh OK link state, announce acked */
static uint32_t nav_right_linked_ms; /* when nav_right_linked last became true */
static uint32_t periodic_tx_ms;      /* last 1 s periodic frame to the nRF */

static bool link_state_fresh(void) {
    return link_ready && zsa_nav_link_fresh(&nav_link_age, timer_read32(), ZSA_LINK_STATE_STALE_MS);
}

static struct zsa_nav_state nav_state_now(void) {
    bool fresh  = link_state_fresh();
    bool linked = fresh && nrf_link_state == ZSA_LINK_STATE_OK && nav_announce_acked && nav_device_seen;
    if (linked && !nav_right_linked) {
        nav_right_linked_ms = timer_read32();
    }
    nav_right_linked = linked;

    struct zsa_nav_inputs in = {
        .build         = nav_cap_mask,
        .ball          = zsa_nav_trackball_probe_state(),
        .pad           = zsa_nav_trackpad_probe_state(),
        .right_on_bus  = zsa_stm32_owns_right_bus(),
        .nrf_seen      = nav_device_seen,
        .link_fresh    = fresh,
        .right_linked  = fresh && nrf_link_state == ZSA_LINK_STATE_OK,
        .right_settled = linked && timer_elapsed32(nav_right_linked_ms) >= ZSA_NAV_RIGHT_SETTLE_MS,
        .nrf_device    = nav_device_type,
    };
    return zsa_nav_presence(&in);
}

static void nav_state_task(void) {
    static struct zsa_nav_state sent;
    static uint32_t             sent_ms;
    static bool                 primed;

    if (!link_ready) {
        return;
    }

    struct zsa_nav_state now     = nav_state_now();
    bool                 changed = memcmp(&now, &sent, sizeof(now)) != 0;
    uint32_t             since   = timer_elapsed32(sent_ms);

    bool quiet = timer_elapsed32(periodic_tx_ms) >= NAV_STATE_STAGGER_MS;

    if (!primed) {
        if (!quiet) {
            return;
        }
    } else if (changed) {
        if (since < NAV_STATE_MIN_GAP_MS) {
            return;
        }
    } else if (since < ZSA_NAV_STATE_INTERVAL_MS || !quiet) {
        return;
    }

    zsa_wireless_send_frame(ZSA_MSG_CMD_NAV_STATE, (const uint8_t *)&now, sizeof(now));
    sent    = now;
    sent_ms = timer_read32();
    primed  = true;
}

_Static_assert(sizeof(struct zsa_nav_state) == ZSA_NAV_STATE_SIZE, "nav state payload size");

/* ---- Telemetry (oryx raw-HID ORYX_CMD_GET_TELEMETRY) ---- */

#ifdef COMMUNITY_MODULE_ORYX_ENABLE
#    include "oryx_telemetry.h"
#    include "oryx_charge_telemetry.h"
#    include "oryx_pmic_rails.h"
#    include "oryx_scan_diag.h"

/* Same rule and window as zsa_wireless_battery_fresh(), on the detail's own
 * timestamp: a left half too old to send EVT_BATTERY_DETAIL keeps the battery
 * levels fresh while never producing a detail block. */
static bool detail_fresh(void) {
    return link_ready && detail_seen && timer_elapsed32(last_detail_ms) < BATTERY_STALE_MS;
}

/* Same rule and window as detail_fresh(), on its own timestamp. */
static bool ble_identity_fresh(void) {
    return link_ready && ble_identity_seen && timer_elapsed32(last_ble_identity_ms) < BATTERY_STALE_MS;
}

/* Same rule and window as detail_fresh(), on its own timestamp. */
static bool pmic_rails_fresh(void) {
    return link_ready && pmic_rails_seen && timer_elapsed32(last_pmic_rails_ms) < BATTERY_STALE_MS;
}

/* zsa_nav_presence() fills the telemetry nav fields as they are. */
_Static_assert(ORYX_TLM_NAV_TRACKBALL == ZSA_NAV_CAP_TRACKBALL && ORYX_TLM_NAV_TRACKPAD == ZSA_NAV_CAP_TRACKPAD, "nav mask bits");
_Static_assert(ORYX_TLM_NAV_UNKNOWN == ZSA_NAV_STATE_UNKNOWN, "nav unknown value");

/* Only ever called where both answers are actually known — the KNOWN bit is
 * what stops a host reading a cleared bit as a confident "no". */
static uint8_t bat_flags(bool charging, bool usb) {
    return ORYX_TLM_BAT_KNOWN | (charging ? ORYX_TLM_BAT_CHARGING : 0) | (usb ? ORYX_TLM_BAT_USB : 0);
}

static void telemetry_battery(oryx_telemetry_t *tlm) {
    /* Left: the nRF's own half, over UART. Only while it is still refreshing —
     * a cached level from a link that died is not a reading. Anything outside
     * 0-100 is the unknown sentinel. */
    if (zsa_wireless_battery_fresh() && nrf_battery_soc <= 100) {
        tlm->battery_left        = nrf_battery_soc;
        tlm->battery_left_flags  = bat_flags(nrf_battery_flags & ZSA_BAT_FLAG_CHARGING, nrf_battery_flags & ZSA_BAT_FLAG_USB);
        tlm->battery_left_source = ORYX_TLM_SRC_NRF;
    }

    /* Right: prefer the wired read, which is this half answering for itself
     * right now. */
    struct zsa_right_telemetry rt;
    uint8_t                    flags;
    if (zsa_wireless_right_telemetry(&rt)) {
        int soc                   = zsa_right_telemetry_soc(&rt);
        tlm->battery_right        = (soc < 0) ? ORYX_TLM_LEVEL_UNKNOWN : (uint8_t)soc;
        tlm->battery_right_source = ORYX_TLM_SRC_WIRED;
        if (zsa_right_telemetry_flags(&rt, &flags)) {
            tlm->battery_right_flags = bat_flags(flags & ZSA_RIGHT_TLM_FLAG_CHARGING, flags & ZSA_RIGHT_TLM_FLAG_USB);
        }
        return;
    }

    /* Otherwise the ESB relay. Anything outside 0-100 is the unknown sentinel;
     * 0 is treated as unknown too, for left firmware that predates it and sent
     * 0 both for a right half that never reported and for a flat one. The
     * charging/USB bits ride the same report, but only newer left firmware
     * carries them. */
    if (zsa_wireless_battery_fresh() && nrf_battery_right_soc > 0 && nrf_battery_right_soc <= 100) {
        tlm->battery_right        = nrf_battery_right_soc;
        tlm->battery_right_source = ORYX_TLM_SRC_ESB;
        if (nrf_battery_right_flags_known) {
            tlm->battery_right_flags = bat_flags(nrf_battery_right_flags & ZSA_BAT_FLAG_CHARGING, nrf_battery_right_flags & ZSA_BAT_FLAG_USB);
        }
    }
}

static void telemetry_nav(oryx_telemetry_t *tlm) {
    struct zsa_nav_state nav = nav_state_now();
    tlm->nav_build = nav.build;
    tlm->nav_left  = nav.left;
    tlm->nav_right = nav.right;
    tlm->nav_bus   = nav.bus;
}

/* Last conclusive expander probe, as matrix.c keeps it. */
static void telemetry_trrs(oryx_telemetry_t *tlm) {
    tlm->trrs = zsa_trrs_plugged() ? ORYX_TLM_TRRS_PLUGGED : ORYX_TLM_TRRS_UNPLUGGED;
}

/* EVT_LINK_STATE while fresh. The left nRF holds the heartbeat back while the
 * STM32 sleeps, so a stale one stays unknown. */
static void telemetry_esb_link(oryx_telemetry_t *tlm) {
    if (!link_ready || !link_state_seen || timer_elapsed32(last_link_state_ms) >= ZSA_LINK_STATE_STALE_MS) {
        return;
    }

    switch (nrf_link_state) {
        case ZSA_LINK_STATE_ABSENT:
            tlm->esb_link = ORYX_TLM_ESB_ABSENT;
            break;
        case ZSA_LINK_STATE_OK:
            tlm->esb_link = ORYX_TLM_ESB_LINKED;
            break;
        case ZSA_LINK_STATE_MISMATCH:
            tlm->esb_link = ORYX_TLM_ESB_MISMATCH;
            break;
        default:
            break;
    }
}

/* What the charging policy decided and what came of it. Reports what was
 * actually commanded, not what would be commanded now: until the link is up
 * and something has gone out, the answer is that we do not know. */
static void telemetry_charging(oryx_telemetry_t *tlm) {
    switch (chg_stab.state) {
        case ZSA_CHARGE_REDUCED:
            tlm->charge_issue = ORYX_TLM_CHARGE_ISSUE_REDUCED;
            break;
        case ZSA_CHARGE_AT_FLOOR:
            tlm->charge_issue = ORYX_TLM_CHARGE_ISSUE_AT_FLOOR;
            break;
        default:
            tlm->charge_issue = ORYX_TLM_CHARGE_ISSUE_NONE;
            break;
    }

    if (!link_ready) {
        return;
    }

    tlm->power_budget_ma = nrf_power_budget_ma;

    /* The left's pair. The right's is lower and is not reported: the struct has
     * one pair of fields and no reserved bytes, and adding a second pair is a
     * wire change for later. */
    if (limits_commanded) {
        tlm->charge_limit_ma   = commanded_limits.vbus_limit_ma;
        tlm->charge_current_ma = commanded_limits.charge_ma;
    }

    if (!nrf_vbus_present) {
        tlm->charge_state = ORYX_TLM_CHG_BATTERY;
    } else if (zsa_wireless_battery_fresh() && !(nrf_battery_flags & ZSA_BAT_FLAG_CHARGING)) {
        /* The nRF reports charging only while current is really flowing, so a
         * source with the flag clear means the charger terminated. */
        tlm->charge_state = ORYX_TLM_CHG_FULL;
    } else if (zsa_wireless_battery_fresh()) {
        tlm->charge_state = ORYX_TLM_CHG_CHARGING;
    }
}

/* The nRF's answer or nothing: an address cached from a link that died names a
 * host slot the board may already have left. */
static void telemetry_ble_identity(oryx_telemetry_t *tlm) {
    if (!ble_identity_fresh() || nrf_ble_identity.addr_type == ZSA_BLE_ADDR_TYPE_UNKNOWN) {
        return;
    }

    tlm->ble_addr_type  = nrf_ble_identity.addr_type;
    tlm->ble_slot       = nrf_ble_identity.slot;
    tlm->ble_slot_count = nrf_ble_identity.slot_count;
    memcpy(tlm->ble_addr, nrf_ble_identity.addr, sizeof(tlm->ble_addr));
}

/* Strong override of oryx.c's weak hook. */
void oryx_telemetry_fill(oryx_telemetry_t *tlm) {
    oryx_telemetry_reset(tlm);
    telemetry_battery(tlm);
    telemetry_nav(tlm);
    telemetry_trrs(tlm);
    telemetry_esb_link(tlm);
    telemetry_charging(tlm);
    telemetry_ble_identity(tlm);
}

/* The oryx module re-declares the block rather than including the wire header,
 * so the two layouts are only ever the same by inspection — check it here,
 * where both are visible, before copying one into the other. */
_Static_assert(sizeof(oryx_battery_detail_t) == sizeof(struct zsa_battery_detail), "oryx charge telemetry block must match the wire block");

/* Strong override of oryx.c's weak hook. */
void oryx_charge_telemetry_fill(oryx_charge_telemetry_t *ctlm) {
    oryx_charge_telemetry_reset(ctlm);

    /* Left: the nRF's own half, over UART. Only while it is still refreshing —
     * a cached block from a link that died is not a reading. */
    if (detail_fresh()) {
        memcpy(&ctlm->left, &nrf_detail_left, sizeof(ctlm->left));
        ctlm->left_source = ORYX_TLM_SRC_NRF;
    }

    /* Right: prefer the wired read, which is this half answering for itself
     * right now. A right half too old to send a detail block falls through. */
    struct zsa_right_telemetry rt;
    struct zsa_battery_detail  rd;
    if (zsa_wireless_right_telemetry(&rt) && zsa_right_telemetry_detail(&rt, &rd)) {
        memcpy(&ctlm->right, &rd, sizeof(ctlm->right));
        ctlm->right_source = ORYX_TLM_SRC_WIRED;
        return;
    }

    /* Otherwise the ESB relay, under the same condition telemetry_battery()
     * accepts a relayed level: the left only carries the right's block while
     * the radio link does. */
    if (detail_fresh() && zsa_wireless_battery_fresh() && nrf_battery_right_soc > 0 && nrf_battery_right_soc <= 100) {
        memcpy(&ctlm->right, &nrf_detail_right, sizeof(ctlm->right));
        ctlm->right_source = ORYX_TLM_SRC_ESB;
    }
}

/* Same re-declaration, same reason: check the two layouts here, where both are
 * visible, before copying one into the other. */
_Static_assert(sizeof(oryx_pmic_rails_block_t) == sizeof(struct zsa_pmic_rails), "oryx pmic rails block must match the wire block");

/* Strong override of oryx.c's weak hook. */
void oryx_pmic_rails_fill(oryx_pmic_rails_t *rails) {
    oryx_pmic_rails_reset(rails);

    /* Left: the nRF's own half, over UART, while it is still refreshing. */
    if (pmic_rails_fresh() && (nrf_pmic_rails.left.flags & ZSA_PMIC_RAILS_PRESENT)) {
        memcpy(&rails->left, &nrf_pmic_rails.left, sizeof(rails->left));
    }

    /* Right: prefer the wired read, which is this half answering for itself
     * right now. A block without PRESENT is a right half too old to fill the
     * seat, so it falls through to the relay rather than reporting 0 V. */
    struct zsa_right_telemetry rt;
    struct zsa_pmic_rails      rr;
    if (zsa_wireless_right_telemetry(&rt) && zsa_right_telemetry_rails(&rt, &rr) && (rr.flags & ZSA_PMIC_RAILS_PRESENT)) {
        memcpy(&rails->right, &rr, sizeof(rails->right));
        return;
    }

    /* Otherwise whatever the left relayed, radio or cable — it merges both
     * sources itself and marks the block absent when it has neither. */
    if (pmic_rails_fresh() && (nrf_pmic_rails.right.flags & ZSA_PMIC_RAILS_PRESENT)) {
        memcpy(&rails->right, &nrf_pmic_rails.right, sizeof(rails->right));
    }
}

/* The oryx block re-declares the wire struct; both are visible here. */
_Static_assert(sizeof(oryx_scan_diag_block_t) == sizeof(struct zsa_scan_diag), "oryx scan diag block must match the wire block");

#    ifdef ZSA_SCAN_DIAG
/* Strong override of oryx.c's weak hook: the last finalized window. Without
 * it the weak hook answers version 0. */
void oryx_scan_diag_fill(oryx_scan_diag_t *diag) {
    oryx_scan_diag_reset(diag);
    memcpy(&diag->diag, &scan_diag_last, sizeof(diag->diag));
}
#    endif
#endif // COMMUNITY_MODULE_ORYX_ENABLE

/* ---- Idle power management ---- */

enum zsa_idle_step zsa_wireless_idle_step(void) {
    return idle_step;
}

static void send_idle_state(enum zsa_idle_step step) {
    struct zsa_idle_state payload = { .step = (uint8_t)step };
    zsa_wireless_send_frame(ZSA_MSG_CMD_IDLE_STATE, (const uint8_t *)&payload, sizeof(payload));
}

static void send_usb_state(bool connected) {
    struct zsa_usb_state payload = { .connected = connected ? 1 : 0 };
    zsa_wireless_send_frame(ZSA_MSG_CMD_USB_STATE, (const uint8_t *)&payload, sizeof(payload));
}

static void send_trrs_state(bool plugged) {
    struct zsa_trrs_state payload = { .plugged = plugged ? 1 : 0 };
    zsa_wireless_send_frame(ZSA_MSG_CMD_TRRS_STATE, (const uint8_t *)&payload, sizeof(payload));
}

/* Bus lease renewal. Resent unconditionally rather than on change: the right
 * half releases the bus when grants stop arriving, so a dropped frame costs a
 * brief stall, never two masters. Also re-syncs a left half that rebooted. */
static void bus_grant_task(void) {
    static uint32_t last_sent_ms;
    static bool     last_granted;
    static bool     primed;

    bool granted = !zsa_stm32_owns_right_bus();

    if (primed && granted == last_granted && timer_elapsed32(last_sent_ms) < ZSA_BUS_GRANT_INTERVAL_MS) {
        return;
    }

    struct zsa_bus_grant payload = { .granted = granted ? 1 : 0 };
    zsa_wireless_send_frame(ZSA_MSG_CMD_BUS_GRANT, (const uint8_t *)&payload, sizeof(payload));
    last_sent_ms = timer_read32();
    last_granted = granted;
    primed       = true;
}

/* Cable presence as a level: sent on every edge and refreshed on a slow tick,
 * so a left half that rebooted picks it up without waiting for an unplug. */
static void trrs_state_task(void) {
    static uint32_t last_sent_ms;
    static bool     last_plugged;
    static bool     primed;

    bool plugged = zsa_trrs_plugged();

    if (primed && plugged == last_plugged && timer_elapsed32(last_sent_ms) < ZSA_TRRS_STATE_INTERVAL_MS) {
        return;
    }

    send_trrs_state(plugged);
    last_sent_ms   = timer_read32();
    periodic_tx_ms = last_sent_ms;
    last_plugged   = plugged;
    primed         = true;
}

/* ---- Power stages ----
 *
 * Active: everything on. Sleep, after ZSA_SLEEP_TIMEOUT_MS without input: the
 * matrix and status LEDs off, the nRF told (CMD_IDLE_STATE 2), and, wireless on
 * battery, the STM32 in STOP between wakes (sleep_stop_task). Hibernate, after
 * ZSA_HIBERNATE_TIMEOUT_MS without input: CMD_HIBERNATE, resent every
 * ZSA_HIBERNATE_RESEND_MS while still in Sleep, and the nRF ships both halves.
 * Any input in Sleep goes back to Active; nothing comes back from
 * Hibernate but the hardware wake.
 *
 * QMK's timer does not run in STOP, so time spent there is counted separately
 * (sleep_stop_ms, from the RTC at the calibrated LSI frequency) and added for
 * the hibernate step. */
static uint32_t sleep_idle_base_ms; /* idle time when Sleep began */
static uint32_t sleep_entered_ms;
static uint32_t sleep_stop_ms;      /* time in STOP since Sleep began */
static uint32_t sleep_awake_ms;     /* start of the current running window */
static uint32_t sleep_window_ms;    /* its length */
static uint32_t sleep_input_mark;   /* last_input_activity_time() when it began */
#ifdef RGB_MATRIX_ENABLE
static bool sleep_rgb_on; /* the matrix was on when Sleep began */
#endif
/* Start of the idle count when it is not the last input: a transport switch,
 * or the end of an update, a pairing or a Sleep left for another reason. */
static uint32_t idle_floor_ms;

/* ---- Sleep diagnostics (ZSA_SLEEP_DIAG) ----
 *
 * Counters since boot for the STOP path in Sleep. They replace the
 * CMD_SCAN_DIAG block: one page per window, version
 * SLEEP_DIAG_PAGE_BASE + 1..SLEEP_DIAG_PAGES (tools/sleep_diag.py). Without
 * ZSA_SLEEP_DIAG the helpers below are no-ops. */
#ifdef ZSA_SLEEP_DIAG
#    define SLEEP_DIAG_PAGE_BASE 0xA0u
#    define SLEEP_DIAG_PAGES 6u

static struct {
    uint16_t stop_entries;
    uint16_t stop_nav_entries;
    uint16_t wake_input;
    uint16_t wake_uart;
    uint16_t wake_timeout;
    uint16_t wake_nav_activity;
    uint16_t wake_nav_error;
    uint8_t  wake_none; /* STOP skipped, input pending; saturates */
    uint16_t polls_idle;
    uint16_t polls_activity;
    uint16_t polls_error;
    uint8_t  last_poll;
    uint8_t  raw[6];
    uint8_t  last_block;
    uint8_t  nav_fail; /* 1 enter refused, 2 poll errors */
    uint8_t  ends[4];  /* newest first */
    uint8_t  i2c_err;  /* see stop_i2c_note_error() */
    uint8_t  i2c_snap; /* I2CD1.state | PE << 4 | BUSY << 5, at SB_I2C_BUSY */
    uint8_t  sleeps;
    uint32_t stop_ms;
    uint32_t sleep_ms;
    uint32_t block_ms[SB_COUNT];
    uint32_t block_prev_ms;
    uint8_t  block_prev;
    bool     block_timing;
    int16_t  motion_x; /* last normal-path motion read in Sleep */
    int16_t  motion_y;
    uint16_t motion_reads;
    uint16_t lsi_hz;      /* calibrated LSI in use, 0 = nominal */
    uint16_t lsi_last_hz; /* last measurement, accepted or not */
    uint16_t lsi_ok;
    uint16_t lsi_bad;
    uint16_t stop_by_rtc;   /* STOP time from the RTC calendar */
    uint16_t stop_by_wakes; /* STOP time from the RTC period count */
    uint16_t nav_noise_drops; /* nav motion held by the wake filter, dropped */
    uint8_t  page;
} sdiag;

/* Charges the time since the previous pass to its reason. */
static void sdiag_block(uint8_t reason) {
    uint32_t now = timer_read32();
    if (sdiag.block_timing) {
        uint32_t dt = now - sdiag.block_prev_ms;
        sdiag.block_ms[sdiag.block_prev] += dt;
        sdiag.sleep_ms += dt;
    }
    sdiag.block_prev_ms = now;
    sdiag.block_prev    = reason;
    if (reason != SB_NONE && reason != SB_WINDOW) {
        sdiag.last_block = reason;
    }
}

static void sdiag_end(uint8_t why) {
    sdiag_block(SB_NONE);
    sdiag.block_timing = false;
    for (uint8_t i = sizeof(sdiag.ends) - 1; i > 0; i--) {
        sdiag.ends[i] = sdiag.ends[i - 1];
    }
    sdiag.ends[0] = why;
}

static void sdiag_inc(uint16_t *v) {
    if (*v != UINT16_MAX) {
        (*v)++;
    }
}

/* Field store and saturating count. */
#    define SDIAG_SET(field, v) (sdiag.field = (v))
#    define SDIAG_INC(field) sdiag_inc(&sdiag.field)

static void sdiag_sleep_begin(void) {
    sdiag.sleeps++;
    sdiag.block_timing  = true;
    sdiag.block_prev    = SB_WINDOW;
    sdiag.block_prev_ms = timer_read32();
}

static void sdiag_note_lsi(uint64_t hz, bool accepted) {
    sdiag.lsi_last_hz = (uint16_t)(hz > UINT16_MAX ? UINT16_MAX : hz);
    if (accepted) {
        sdiag.lsi_hz = (uint16_t)hz;
        sdiag_inc(&sdiag.lsi_ok);
    } else {
        sdiag_inc(&sdiag.lsi_bad);
    }
}

static void sdiag_note_poll(uint8_t nav) {
    sdiag.last_poll = nav;
    sdiag_inc(nav == ZSA_NAV_SLEEP_IDLE ? &sdiag.polls_idle : nav == ZSA_NAV_SLEEP_ACTIVITY ? &sdiag.polls_activity : &sdiag.polls_error);
}

void zsa_nav_sleep_note_raw(const uint8_t *raw, uint8_t len) {
    for (uint8_t i = 0; i < sizeof(sdiag.raw); i++) {
        sdiag.raw[i] = i < len ? raw[i] : 0;
    }
}

void zsa_nav_sleep_note_motion(int16_t x, int16_t y) {
    if (idle_step == ZSA_IDLE_ACTIVE) {
        return;
    }
    sdiag.motion_x = x;
    sdiag.motion_y = y;
    sdiag_inc(&sdiag.motion_reads);
}
#else
static inline void sdiag_block(uint8_t reason) {
    (void)reason;
}
static inline void sdiag_end(uint8_t why) {
    (void)why;
}
#    define SDIAG_SET(field, v) ((void)0)
#    define SDIAG_INC(field) ((void)0)
static inline void sdiag_sleep_begin(void) {}
static inline void sdiag_note_lsi(uint64_t hz, bool accepted) {
    (void)hz;
    (void)accepted;
}
static inline void sdiag_note_poll(uint8_t nav) {
    (void)nav;
}
#endif


/* ---- Left nav device in Sleep (see wireless.h) ---- */

/* Wake filter state, reset at every STOP. */
static struct {
    int32_t dx;
    int32_t dy;
    uint8_t polls; /* motion polls in a row */
    bool    fed;   /* the current poll called zsa_nav_sleep_filter() */
} nav_wake_filter;

static inline void nav_wake_filter_drop(void) {
    if (nav_wake_filter.polls != 0) {
        SDIAG_INC(nav_noise_drops);
    }
    nav_wake_filter.dx    = 0;
    nav_wake_filter.dy    = 0;
    nav_wake_filter.polls = 0;
}

uint8_t zsa_nav_sleep_filter(int16_t dx, int16_t dy, int32_t *wake_dx, int32_t *wake_dy) {
    nav_wake_filter.fed = true;
    nav_wake_filter.dx += dx;
    nav_wake_filter.dy += dy;
    nav_wake_filter.polls++;
    int32_t moved = (dx < 0 ? -(int32_t)dx : dx) + (dy < 0 ? -(int32_t)dy : dy);
    if (moved < ZSA_NAV_SLEEP_WAKE_COUNTS && nav_wake_filter.polls < ZSA_NAV_SLEEP_WAKE_POLLS) {
        return ZSA_NAV_SLEEP_IDLE;
    }
    *wake_dx              = nav_wake_filter.dx;
    *wake_dy              = nav_wake_filter.dy;
    nav_wake_filter.dx    = 0;
    nav_wake_filter.dy    = 0;
    nav_wake_filter.polls = 0;
    return ZSA_NAV_SLEEP_ACTIVITY;
}

/* Consecutive poll errors after which the device is no longer polled for the
 * rest of the Sleep, and the STM32 stays running. */
#define NAV_SLEEP_MAX_POLL_ERRORS 3

static const zsa_nav_sleep_ops_t *nav_sleep_ops; /* entered, exit pending */
static bool    nav_sleep_failed;                 /* no polling for this Sleep */
static uint8_t nav_sleep_errors;

/* Hooks of the device on the STM32's own bus, NULL without one or without
 * hooks. */
static const zsa_nav_sleep_ops_t *nav_left_sleep_ops(void) {
    bool ball = zsa_nav_trackball_probe_state() == ZSA_NAV_PROBE_LOCAL;
    bool pad  = zsa_nav_trackpad_probe_state() == ZSA_NAV_PROBE_LOCAL;
    if (ball && !pad) {
        return zsa_nav_trackball_sleep_ops();
    }
    if (pad && !ball) {
        return zsa_nav_trackpad_sleep_ops();
    }
    return NULL;
}

static void nav_sleep_end(void) {
    if (nav_sleep_ops != NULL) {
        const zsa_nav_sleep_ops_t *ops = nav_sleep_ops;
        nav_sleep_ops                  = NULL;
        ops->exit();
    }
}

/* The STOP poll for the left nav device: NULL when there is none, and the
 * device is ready otherwise. Not SB_NONE: the STM32 stays running this pass,
 * for that reason. */
static uint8_t nav_sleep_prepare(uint8_t (**poll)(void)) {
    *poll = NULL;
    if (!nav_left_local()) {
        nav_sleep_end();
        return SB_NONE;
    }
    const zsa_nav_sleep_ops_t *ops = nav_left_sleep_ops();
    if (ops == NULL) {
        return SB_NAV_NO_HOOK;
    }
    if (nav_sleep_failed) {
        return SB_NAV_FAILED;
    }
    if (nav_sleep_ops != ops) {
        nav_sleep_end();
        if (!ops->enter()) {
            zsa_log("power: left nav refused sleep polling");
            nav_sleep_failed = true;
            SDIAG_SET(nav_fail, 1);
            return SB_NAV_FAILED;
        }
        nav_sleep_ops = ops;
    }
    if (!ops->idle()) {
        return SB_NAV_NOT_IDLE;
    }
    *poll = ops->poll;
    return SB_NONE;
}

/* Time since Sleep began, STOP included. */
static uint32_t sleep_clock_ms(void) {
    return timer_elapsed32(sleep_entered_ms) + sleep_stop_ms;
}

/* Keyboards override this to drive their own status LEDs. */
__attribute__((weak)) void zsa_wireless_sleep_changed(bool sleeping) { (void)sleeping; }

static void sleep_enter(uint32_t idle_ms) {
    zsa_log("power: sleep");
    idle_step = ZSA_IDLE_SLEEP;
    ldiag.gap_armed = false;
    send_idle_state(idle_step);
    zsa_nav_link_sleep(&nav_link_age, true, timer_read32(), ZSA_LINK_STATE_STALE_MS);

    sleep_idle_base_ms = idle_ms;
    sleep_entered_ms   = timer_read32();
    sleep_awake_ms     = sleep_entered_ms;
    sleep_window_ms    = ZSA_SLEEP_WAKE_WINDOW_MS;
    sleep_stop_ms      = 0;
    sleep_input_mark   = last_input_activity_time();
    hibernate_due_ms   = ZSA_HIBERNATE_TIMEOUT_MS;
    right_ship_acked   = false;
    nav_sleep_due_ms   = ZSA_NAV_PROBE_SLEEP_INTERVAL_MS;
    nav_sleep_failed   = false;
    nav_sleep_errors   = 0;

    sdiag_sleep_begin();

    /* Not reached with the menu open (idle_power_task()); kept as a guard. */
    ble_menu_close();
#ifdef RGB_MATRIX_ENABLE
    /* rgb_matrix_task() renders and flushes black while disabled. */
    sleep_rgb_on = rgb_matrix_is_enabled();
    if (sleep_rgb_on) {
        rgb_matrix_disable_noeeprom();
    }
    rgb_matrix_set_color_all(0, 0, 0);
#    if ZSA_LEFT_LED_SLICED
    sleep_left_black_pending = true;
#    endif
#endif
    zsa_wireless_sleep_changed(true);
}

/* Back to Active, restoring what sleep_enter() turned off. No-op when Active.
 * The LED drivers are resynced when the nRF reports the LED rail back on. */
static void sleep_exit_for(uint8_t why) {
    if (idle_step == ZSA_IDLE_ACTIVE) {
        return;
    }
    sdiag_end(why);
    zsa_log("power: active");
    idle_step          = ZSA_IDLE_ACTIVE;
    idle_floor_ms      = timer_read32();
    nav_window_request = true;
    send_idle_state(idle_step);
    zsa_nav_link_sleep(&nav_link_age, false, timer_read32(), ZSA_LINK_STATE_STALE_MS);
    nav_sleep_end();

#ifdef RGB_MATRIX_ENABLE
#    if ZSA_LEFT_LED_SLICED
    sleep_left_black_pending = false;
#    endif
    if (sleep_rgb_on && power_gate_allows_rgb()) {
        rgb_matrix_enable_noeeprom();
    }
#endif
    zsa_wireless_sleep_changed(false);
}

/* Called on both USB<->wireless transitions. Nav modules override this to
 * re-init their sensor: the transport switch resets the shared i2c bus, which
 * leaves the sensor unconfigured without raising an i2c error. */
__attribute__((weak)) void zsa_nav_transport_changed(void) {}

/* Keyboards override this to drive their own USB D+ pullup from VBUS state. */
__attribute__((weak)) void zsa_wireless_vbus_changed(bool present) { (void)present; }

/* Keyboards with a bootloader QMK can hand off to override this. */
__attribute__((weak)) void zsa_wireless_enter_bootloader(void) {}

__attribute__((weak)) bool zsa_wireless_left_nrf_reset_kb(void) {
    return false;
}

/* ---- Firmware-update status LEDs ---- */

/* Keyboards override this to drive their own two status LED pins. */
__attribute__((weak)) void zsa_wireless_dfu_led(uint8_t green, uint8_t red) {
    (void)green;
    (void)red;
}

static bool    dfu_led_green_owned;
static bool    dfu_led_red_owned;
static uint8_t dfu_led_green_last = ZSA_STATUS_LED_RELEASE;
static uint8_t dfu_led_red_last   = ZSA_STATUS_LED_RELEASE;

bool zsa_wireless_dfu_led_green_owned(void) {
    return dfu_led_green_owned;
}

bool zsa_wireless_dfu_led_red_owned(void) {
    return dfu_led_red_owned;
}

/* The reported phase is only about this half's own image: a relay to the
 * right half, or no target at all, has nothing to show on these LEDs. Held
 * for ZSA_DFU_PHASE_STALE_MS without a refresh, then released. */
static uint8_t dfu_left_phase(void) {
    if (!dfu_phase_seen || nrf_dfu_target != ZSA_DFU_TARGET_LEFT) {
        return ZSA_DFU_PHASE_IDLE;
    }
    if (timer_elapsed32(last_dfu_phase_ms) >= ZSA_DFU_PHASE_STALE_MS) {
        return ZSA_DFU_PHASE_IDLE;
    }
    return nrf_dfu_phase;
}

/* Renders the update vocabulary on the two left LEDs: green fast-blinks while
 * the image is written and holds solid while it settles; red is solid on a
 * failed update and slow-blinks on a protocol mismatch, which is orthogonal to
 * the phase and shows whenever the phase is not FAILED. Blink phases come from
 * the absolute clock, so the rate does not depend on how often this runs. */
static void dfu_led_task(void) {
    uint32_t now   = timer_read32();
    uint8_t  phase = dfu_left_phase();
    uint8_t  green;
    uint8_t  red;

    switch (phase) {
        case ZSA_DFU_PHASE_UPLOAD:
            green = ((now / ZSA_DFU_LED_FAST_MS) & 1u) ? ZSA_STATUS_LED_ON : ZSA_STATUS_LED_OFF;
            break;
        case ZSA_DFU_PHASE_SETTLE:
            green = ZSA_STATUS_LED_ON;
            break;
        default:
            green = ZSA_STATUS_LED_RELEASE;
            break;
    }

    /* The boot power gate outranks both red indications: it only ever runs in
     * the first seconds after boot, where no update can be in flight. */
    if (power_gate == PG_CRITICAL) {
        red = power_gate_red();
    } else if (phase == ZSA_DFU_PHASE_FAILED) {
        red = ZSA_STATUS_LED_ON;
    } else if (zsa_wireless_link_mismatch()) {
        red = ((now / ZSA_DFU_LED_SLOW_MS) & 1u) ? ZSA_STATUS_LED_ON : ZSA_STATUS_LED_OFF;
    } else {
        red = ZSA_STATUS_LED_RELEASE;
    }

    dfu_led_green_owned = (green != ZSA_STATUS_LED_RELEASE);
    dfu_led_red_owned   = (red != ZSA_STATUS_LED_RELEASE);

    if (green != dfu_led_green_last || red != dfu_led_red_last) {
        dfu_led_green_last = green;
        dfu_led_red_last   = red;
        zsa_wireless_dfu_led(green, red);
    }
}

/* ---- Low-battery status LED flash ---- */

/* Keyboards override this to drive their red status LEDs. */
__attribute__((weak)) void zsa_wireless_low_battery_led(uint8_t left_red, uint8_t right_red) {
    (void)left_red;
    (void)right_red;
}

static bool low_bat_left_lit;
static bool low_bat_right_lit;

bool zsa_wireless_low_battery_left_lit(void) {
    return low_bat_left_lit;
}

bool zsa_wireless_low_battery_right_lit(void) {
    return low_bat_right_lit;
}

static bool low_bat_left_flag(void) {
    return zsa_wireless_battery_fresh() && (nrf_battery_flags & ZSA_BAT_FLAG_LOW_BATTERY);
}

/* Wired telemetry only: wireless, the right nRF flashes its own LED. */
static bool low_bat_right_flag(void) {
    uint8_t flags;
    return zsa_stm32_owns_right_bus() && right_tlm_valid && zsa_right_telemetry_flags(&right_tlm, &flags) &&
           (flags & ZSA_RIGHT_TLM_FLAG_LOW_BATTERY);
}

/* Lights each red LED for ZSA_LOW_BAT_LED_ON_MS every ZSA_LOW_BAT_LED_PERIOD_MS
 * while that half reports low battery. Runs after dfu_led_task(), which wins
 * left red. Nothing is drawn in Sleep: zsa_wireless_sleep_changed() has
 * already blanked the LEDs, so the state is dropped without a call. */
static void low_battery_led_task(void) {
    bool active   = idle_step == ZSA_IDLE_ACTIVE;
    bool on_phase = active && power_gate == PG_OK && (timer_read32() % ZSA_LOW_BAT_LED_PERIOD_MS) < ZSA_LOW_BAT_LED_ON_MS;
    bool left     = on_phase && !dfu_led_red_owned && low_bat_left_flag();
    bool right    = on_phase && low_bat_right_flag();

    if (left == low_bat_left_lit && right == low_bat_right_lit) {
        return;
    }
    low_bat_left_lit  = left;
    low_bat_right_lit = right;
    if (active) {
        zsa_wireless_low_battery_led(left ? ZSA_STATUS_LED_ON : ZSA_STATUS_LED_RELEASE, right ? ZSA_STATUS_LED_ON : ZSA_STATUS_LED_RELEASE);
    }
}

#if defined(MCU_STM32) && defined(STM32F3XX)
/* ---- STM32 STOP mode ----
 *
 * Left matrix (wireless_voyager/matrix.c): strobes B10-B15 drive high, sense inputs
 * A0-A3, A6, A7, B0 are pulled down, so a key press is a rising edge. A0 and B0
 * share EXTI0, which goes to B0 (three keys); the one key on A0 is read at
 * every RTC wakeup instead. USART1 RX (PA10, EXTI10) wakes on the falling edge
 * of the nRF's wake preamble or of any frame. The IWDG keeps counting in STOP,
 * so the RTC wakeup timer (LSI, EXTI20) wakes every STOP_RTC_PERIOD_MS to kick
 * it and to read A0, and goes straight back to STOP.
 *
 * The lines are unmasked in IMR for the duration so EXTI->PR records which one
 * fired; nothing is serviced, since the system is locked and PR and the NVIC
 * pending bits are cleared before unlocking.
 *
 * With a nav device on the STM32's own bus, its poll hook runs at every RTC
 * wakeup too, over I2C1 on the HSI (see "I2C1 inside STOP"), and anything but
 * idle ends the STOP. */
#    define STOP_ROW_LINES_A 0xCEu /* A1-A3, A6, A7 */
#    define STOP_ROW_LINES (STOP_ROW_LINES_A | 0x01u)
#    define STOP_UART_LINE (1u << 10)
#    define STOP_RTC_LINE (1u << 20)
#    define STOP_WAKE_LINES (STOP_ROW_LINES | STOP_UART_LINE)
#    define STOP_ALL_LINES (STOP_WAKE_LINES | STOP_RTC_LINE)
/* RTC wakeup on RTCCLK/16: 2.5 kHz at the nominal 40 kHz LSI. */
#    define STOP_RTC_PERIOD_MS 16u
#    define STOP_RTC_WUTR (STOP_RTC_PERIOD_MS * 40u / 16u - 1u)
/* The same period in LSI cycles. */
#    define STOP_RTC_PERIOD_LSI ((STOP_RTC_WUTR + 1u) * 16u)

/* Both sides in nominal-LSI ms: the IWDG also runs on the LSI, so the ratio
 * holds at any LSI frequency. */
_Static_assert(STOP_RTC_PERIOD_MS * 4u < ZSA_WATCHDOG_TIMEOUT_MS, "RTC wakeup must kick the IWDG well inside its timeout");

/* ---- LSI calibration ----
 *
 * The RTC that times STOP runs on the LSI (30-50 kHz on the F303). Its
 * frequency is measured against the HSE-derived system timer: the RTC calendar
 * (subseconds included) is read at both ends of LSI_CAL_WINDOW_MS of running
 * time with no STOP in between, one read per window, each window starting
 * where the last ended. Out-of-range results are dropped; until the first
 * good one, the nominal 40 kHz is used. */
#    define LSI_NOMINAL_HZ 40000u
#    define LSI_MIN_HZ 25000u
#    define LSI_MAX_HZ 55000u
#    define LSI_CAL_WINDOW_MS 5000u
/* Bound on the RSF wait after STOP (~2 RTCCLK cycles). */
#    define RTC_RSF_SPINS 5000u

static bool stop_supported(void);

static uint32_t lsi_hz = LSI_NOMINAL_HZ;
static bool     lsi_cal_armed;
static uint32_t lsi_cal_ms;
static uint32_t lsi_cal_ticks;
static uint32_t lsi_ms_rem; /* stopped time below 1 ms, in 1/lsi_hz ms */

struct rtc_stamp {
    uint32_t ticks; /* time of day in RTC ck_apre ticks */
    uint32_t day;   /* ticks per calendar day */
    uint32_t a_div; /* LSI cycles per tick */
};

/* False while the shadow registers are not synced or the reads disagree. */
static bool rtc_read_stamp(struct rtc_stamp *st) {
    if ((RTC->CR & RTC_CR_BYPSHAD) == 0 && (RTC->ISR & RTC_ISR_RSF) == 0) {
        return false;
    }
    uint32_t ssr = RTC->SSR, tr = RTC->TR;
    (void)RTC->DR;
    for (uint8_t i = 0;; i++) {
        uint32_t ssr2 = RTC->SSR, tr2 = RTC->TR;
        (void)RTC->DR;
        if (ssr2 == ssr && tr2 == tr) {
            break;
        }
        if (i == 3) {
            return false;
        }
        ssr = ssr2;
        tr  = tr2;
    }
    uint32_t prer  = RTC->PRER;
    uint32_t s_div = (prer & 0x7FFFu) + 1u;
    uint32_t hours = ((tr >> 20) & 0x3u) * 10u + ((tr >> 16) & 0xFu);
    uint32_t mins  = ((tr >> 12) & 0x7u) * 10u + ((tr >> 8) & 0xFu);
    uint32_t secs  = ((tr >> 4) & 0x7u) * 10u + (tr & 0xFu);
    ssr &= 0xFFFFu;
    if (ssr >= s_div) {
        return false;
    }
    st->a_div = ((prer >> 16) & 0x7Fu) + 1u;
    st->day   = 86400u * s_div;
    st->ticks = ((hours * 60u + mins) * 60u + secs) * s_div + (s_div - 1u - ssr);
    return true;
}

static uint32_t rtc_ticks_between(const struct rtc_stamp *a, const struct rtc_stamp *b) {
    return b->ticks >= a->ticks ? b->ticks - a->ticks : b->ticks + a->day - a->ticks;
}

/* One main-loop pass. */
static void lsi_cal_task(void) {
    if (lsi_cal_armed && timer_elapsed32(lsi_cal_ms) < LSI_CAL_WINDOW_MS) {
        return;
    }
    struct rtc_stamp st;
    if (!stop_supported() || !rtc_read_stamp(&st)) {
        return;
    }
    uint32_t now = timer_read32();
    if (lsi_cal_armed) {
        struct rtc_stamp prev = {.ticks = lsi_cal_ticks, .day = st.day, .a_div = st.a_div};
        uint32_t         dt   = now - lsi_cal_ms;
        uint64_t         hz   = ((uint64_t)rtc_ticks_between(&prev, &st) * st.a_div * 1000u + dt / 2u) / dt;
        bool             ok   = hz >= LSI_MIN_HZ && hz <= LSI_MAX_HZ;
        if (ok) {
            lsi_hz = (uint32_t)hz;
        }
        sdiag_note_lsi(hz, ok);
    }
    lsi_cal_ms    = now;
    lsi_cal_ticks = st.ticks;
    lsi_cal_armed = true;
}

/* RTC wakeups that fit in ms. */
static uint32_t stop_ms_to_wakes(uint32_t ms) {
    uint64_t w = (uint64_t)ms * lsi_hz / (STOP_RTC_PERIOD_LSI * 1000u);
    return w > UINT32_MAX ? UINT32_MAX : (uint32_t)w;
}

/* LSI cycles to ms, carrying the remainder. */
static uint32_t stop_lsi_to_ms(uint64_t cycles) {
    uint64_t num = cycles * 1000u + lsi_ms_rem;
    lsi_ms_rem   = (uint32_t)(num % lsi_hz);
    return (uint32_t)(num / lsi_hz);
}

static const pin_t stop_strobes_pins[] = {B10, B11, B12, B13, B14, B15};

static void stop_strobes(bool high) {
    for (uint8_t i = 0; i < sizeof(stop_strobes_pins) / sizeof(stop_strobes_pins[0]); i++) {
        gpio_write_pin(stop_strobes_pins[i], high);
    }
}

/* Needs the strobes high. */
static bool stop_left_key_down(void) {
    return (GPIOA->IDR & (STOP_ROW_LINES_A | 0x01u)) != 0 || (GPIOB->IDR & 0x01u) != 0;
}

static void stop_rtc_wakeup(bool on) {
    PWR->CR |= PWR_CR_DBP;
    RTC->WPR = 0xCAu;
    RTC->WPR = 0x53u;
    RTC->CR &= ~(RTC_CR_WUTE | RTC_CR_WUTIE);
    if (on) {
        while ((RTC->ISR & RTC_ISR_WUTWF) == 0) {
        }
        RTC->WUTR = STOP_RTC_WUTR;
        RTC->CR   = (RTC->CR & ~RTC_CR_WUCKSEL) | RTC_CR_WUTIE | RTC_CR_WUTE; /* WUCKSEL 0: RTCCLK/16 */
        RTC->ISR  = ~(RTC_ISR_WUTF | RTC_ISR_INIT);
    } else {
        /* RSF cleared: the shadow registers resync after STOP. */
        RTC->ISR = ~(RTC_ISR_WUTF | RTC_ISR_INIT | RTC_ISR_RSF);
    }
    RTC->WPR = 0xFFu;
}

/* nRST_STOP = 0 would reset on STOP entry; the RTC must run on LSI. */
static bool stop_supported(void) {
    return (FLASH->OBR & FLASH_OBR_nRST_STOP) != 0 && (RCC->BDCR & RCC_BDCR_RTCEN) != 0 && (RCC->BDCR & RCC_BDCR_RTCSEL) == RCC_BDCR_RTCSEL_LSI;
}

/* Lets the last frame leave before the clock stops. */
static void stop_uart_drain(void) {
    uint32_t start = timer_read32();

    while (timer_elapsed32(start) < 5) {
        if (zsa_uart_tx_done()) {
            return;
        }
    }
}

/* System locked. */
static bool stop_rx_pending(void) {
    return zsa_uart_rx_pendingI();
}

#    if HAL_USE_I2C == TRUE && STM32_I2C_USE_I2C1 == TRUE
/* ---- I2C1 inside STOP ----
 *
 * STOP wakes on the 8 MHz HSI, and I2C1 is clocked from SYSCLK, so a left nav
 * poll at an RTC wake runs I2C1 at 8 MHz with its own timing, polled, with the
 * DMA requests and interrupts of the ChibiOS driver masked. The driver must be
 * started and idle; its CR1 and TIMINGR are put back before it runs again. */
#        define STOP_HSI_CYCLES_PER_US 8u
#        define STOP_I2C_TIMEOUT_US 2000u
/* At 8 MHz: tLOW 1.875 us, tHIGH 625 ns, SCLDEL 125 ns, SDADEL 0, each no
 * shorter than the 48 MHz setting of the ChibiOS driver. */
#        define STOP_I2C_TIMINGR (STM32_TIMINGR_PRESC(0U) | STM32_TIMINGR_SCLDEL(0U) | STM32_TIMINGR_SDADEL(0U) | STM32_TIMINGR_SCLH(4U) | STM32_TIMINGR_SCLL(14U))
#        define STOP_I2C_CR1_DRIVER (I2C_CR1_TXIE | I2C_CR1_RXIE | I2C_CR1_ADDRIE | I2C_CR1_NACKIE | I2C_CR1_STOPIE | I2C_CR1_TCIE | I2C_CR1_ERRIE | I2C_CR1_TXDMAEN | I2C_CR1_RXDMAEN)
#        define STOP_I2C_ICR_ALL (I2C_ICR_ADDRCF | I2C_ICR_NACKCF | I2C_ICR_STOPCF | I2C_ICR_BERRCF | I2C_ICR_ARLOCF | I2C_ICR_OVRCF | I2C_ICR_PECCF | I2C_ICR_TIMOUTCF | I2C_ICR_ALERTCF)

static bool     stop_i2c_on;
static uint32_t stop_i2c_cr1;
static uint32_t stop_i2c_timingr;

static void stop_i2c_disable(void) {
    I2C1->CR1 &= ~I2C_CR1_PE;
    while (I2C1->CR1 & I2C_CR1_PE) {
        I2C1->CR1 &= ~I2C_CR1_PE;
    }
}

/* The ChibiOS driver is started and between transfers. */
static bool stop_i2c_available(void) {
    return I2CD1.state == I2C_READY && (I2C1->CR1 & I2C_CR1_PE) && (I2C1->ISR & I2C_ISR_BUSY) == 0;
}

static void sdiag_i2c_snapshot(void) {
    SDIAG_SET(i2c_snap, (uint8_t)(I2CD1.state & 0x0Fu) | ((I2C1->CR1 & I2C_CR1_PE) ? 0x10u : 0u) | ((I2C1->ISR & I2C_ISR_BUSY) ? 0x20u : 0u));
}

static void stop_i2c_begin(void) {
    stop_i2c_cr1     = I2C1->CR1;
    stop_i2c_timingr = I2C1->TIMINGR;
    stop_i2c_disable();
    I2C1->TIMINGR = STOP_I2C_TIMINGR;
    I2C1->CR1     = (stop_i2c_cr1 & ~STOP_I2C_CR1_DRIVER) | I2C_CR1_PE;
    stop_i2c_on   = true;
}

static void stop_i2c_end(void) {
    stop_i2c_on = false;
    stop_i2c_disable();
    I2C1->ICR     = STOP_I2C_ICR_ALL;
    I2C1->TIMINGR = stop_i2c_timingr;
    I2C1->CR1     = stop_i2c_cr1;
    NVIC_ClearPendingIRQ(I2C1_EV_IRQn);
    NVIC_ClearPendingIRQ(I2C1_ER_IRQn);
}

static bool stop_i2c_timed_out(rtcnt_t start) {
    return (rtcnt_t)(chSysGetRealtimeCounterX() - start) > STOP_I2C_TIMEOUT_US * STOP_HSI_CYCLES_PER_US;
}

#        ifdef ZSA_SLEEP_DIAG
/* Context of the next wait, for sdiag.i2c_err: 0x10 read, 0x20 first byte,
 * 0x40 the closing STOP. */
static uint8_t stop_i2c_ctx;
#            define STOP_I2C_CTX_SET(v) (stop_i2c_ctx = (v))
#            define STOP_I2C_CTX_OR(v) (stop_i2c_ctx |= (v))
#        else
#            define STOP_I2C_CTX_SET(v) ((void)0)
#            define STOP_I2C_CTX_OR(v) ((void)0)
#        endif

/* sdiag.i2c_err: stop_i2c_ctx | 0x01 NACK | 0x02 bus error | 0x04 lost
 * arbitration | 0x08 timeout. */
static void stop_i2c_note_error(uint32_t isr, bool timeout) {
#        ifdef ZSA_SLEEP_DIAG
    sdiag.i2c_err = stop_i2c_ctx | ((isr & I2C_ISR_NACKF) ? 0x01u : 0u) | ((isr & I2C_ISR_BERR) ? 0x02u : 0u) | ((isr & I2C_ISR_ARLO) ? 0x04u : 0u) | (timeout ? 0x08u : 0u);
#        else
    (void)isr;
    (void)timeout;
#        endif
}

/* Waits for flag; false on NACK, bus error, lost arbitration or timeout. */
static bool stop_i2c_wait(uint32_t flag) {
    rtcnt_t start = chSysGetRealtimeCounterX();
    for (;;) {
        uint32_t isr = I2C1->ISR;
        if (isr & flag) {
            return true;
        }
        bool timeout = stop_i2c_timed_out(start);
        if ((isr & (I2C_ISR_NACKF | I2C_ISR_BERR | I2C_ISR_ARLO)) || timeout) {
            stop_i2c_note_error(isr, timeout);
            return false;
        }
    }
}

/* Ends a transfer started with AUTOEND: the STOP, or after a failure the STOP
 * the hardware sends on a NACK, else a peripheral reset. */
static bool stop_i2c_finish(bool ok) {
    if (ok) {
        STOP_I2C_CTX_OR(0x40u);
        ok = stop_i2c_wait(I2C_ISR_STOPF);
    }
    if (!ok) {
        rtcnt_t start = chSysGetRealtimeCounterX();
        while ((I2C1->ISR & I2C_ISR_STOPF) == 0 && !stop_i2c_timed_out(start)) {
        }
        if ((I2C1->ISR & I2C_ISR_STOPF) == 0 || (I2C1->ISR & (I2C_ISR_BERR | I2C_ISR_ARLO))) {
            stop_i2c_disable();
            I2C1->CR1 |= I2C_CR1_PE;
        }
    }
    I2C1->ICR = STOP_I2C_ICR_ALL;
    return ok;
}

static void stop_i2c_start(uint8_t addr, uint8_t len, bool read) {
    I2C1->ICR = STOP_I2C_ICR_ALL;
    I2C1->CR2 = (addr & 0xFEu) | ((uint32_t)len << I2C_CR2_NBYTES_Pos) | (read ? I2C_CR2_RD_WRN : 0u) | I2C_CR2_AUTOEND | I2C_CR2_START;
}

bool zsa_stop_i2c_write(uint8_t addr, const uint8_t *data, uint8_t len) {
    if (!stop_i2c_on || len == 0) {
        return false;
    }
    stop_i2c_start(addr, len, false);
    bool ok = true;
    for (uint8_t i = 0; i < len && ok; i++) {
        STOP_I2C_CTX_SET((i == 0) ? 0x20u : 0u);
        ok           = stop_i2c_wait(I2C_ISR_TXIS);
        if (ok) {
            I2C1->TXDR = data[i];
        }
    }
    return stop_i2c_finish(ok);
}

bool zsa_stop_i2c_read(uint8_t addr, uint8_t *data, uint8_t len) {
    if (!stop_i2c_on || len == 0) {
        return false;
    }
    stop_i2c_start(addr, len, true);
    bool ok = true;
    for (uint8_t i = 0; i < len && ok; i++) {
        STOP_I2C_CTX_SET((i == 0) ? 0x30u : 0x10u);
        ok           = stop_i2c_wait(I2C_ISR_RXNE);
        if (ok) {
            data[i] = (uint8_t)I2C1->RXDR;
        }
    }
    return stop_i2c_finish(ok);
}

void zsa_stop_delay_us(uint16_t us) {
    if (stop_i2c_on) {
        chSysPolledDelayX((rtcnt_t)us * STOP_HSI_CYCLES_PER_US);
    }
}
#    else
static bool stop_i2c_available(void) {
    return false;
}
static void sdiag_i2c_snapshot(void) {}
static void stop_i2c_begin(void) {}
static void stop_i2c_end(void) {}
bool zsa_stop_i2c_write(uint8_t addr, const uint8_t *data, uint8_t len) {
    (void)addr;
    (void)data;
    (void)len;
    return false;
}
bool zsa_stop_i2c_read(uint8_t addr, uint8_t *data, uint8_t len) {
    (void)addr;
    (void)data;
    (void)len;
    return false;
}
void zsa_stop_delay_us(uint16_t us) {
    (void)us;
}
#    endif

enum stop_wake {
    STOP_WAKE_NONE = 0, /* did not stop: input was already pending */
    STOP_WAKE_INPUT,    /* a left key */
    STOP_WAKE_UART,     /* the nRF */
    STOP_WAKE_TIMEOUT,  /* max_ms of RTC time ran out */
    STOP_WAKE_NAV,      /* the left nav poll did not return idle */
};

/* STOP until a left key, a byte from the nRF, the left nav poll returning
 * other than idle (*nav gets its result), or max_ms of RTC time. poll, when
 * set, runs at every RTC wake. *stopped_ms gets the time spent stopped, from
 * the RTC calendar, or from the count of RTC periods when the calendar reads
 * fail or disagree with it, at the calibrated LSI frequency. */
static enum stop_wake stm32_stop(uint32_t max_ms, uint8_t (*poll)(void), uint8_t *nav, uint32_t *stopped_ms) {
    enum stop_wake why        = STOP_WAKE_NONE;
    uint32_t       rtc_wakes  = 0;
    uint32_t       max_wakes  = stop_ms_to_wakes(max_ms);
    struct rtc_stamp t0, t1;
    bool             t0_ok    = false;
    bool             t1_ok    = false;
    *stopped_ms               = 0;
    *nav                      = ZSA_NAV_SLEEP_IDLE;
    lsi_cal_armed             = false;
    nav_wake_filter_drop();

    stop_uart_drain();

    rccEnableAPB2(RCC_APB2ENR_SYSCFGEN, true);
    uint32_t exticr0 = SYSCFG->EXTICR[0];
    uint32_t exticr1 = SYSCFG->EXTICR[1];
    uint32_t exticr2 = SYSCFG->EXTICR[2];
    uint32_t imr     = EXTI->IMR;
    uint32_t imr2    = EXTI->IMR2;
    uint32_t emr     = EXTI->EMR;
    uint32_t rtsr    = EXTI->RTSR;
    uint32_t ftsr    = EXTI->FTSR;

    stop_strobes(true);
    wait_us(30);

    chSysLock();
    /* EXTI0 = PB0, EXTI1-3 = PA1-PA3, EXTI6-7 = PA6-PA7, EXTI10 = PA10. */
    SYSCFG->EXTICR[0] = 0x0001u;
    SYSCFG->EXTICR[1] = exticr1 & ~0xFF00u;
    SYSCFG->EXTICR[2] = exticr2 & ~0x0F00u;
    EXTI->IMR         = STOP_ALL_LINES;
    EXTI->IMR2        = 0;
    EXTI->RTSR        = STOP_ROW_LINES | STOP_RTC_LINE;
    EXTI->FTSR        = STOP_UART_LINE;
    EXTI->EMR         = STOP_ALL_LINES;
    EXTI->PR          = STOP_ALL_LINES;
    stop_rtc_wakeup(true);
    if (poll != NULL) {
        stop_i2c_begin();
    }

    if (stop_rx_pending() || stop_left_key_down()) {
        goto restore;
    }
    t0_ok = rtc_read_stamp(&t0);

    PWR->CR = (PWR->CR & ~PWR_CR_PDDS) | PWR_CR_LPDS;
    SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;
    for (;;) {
        watchdog_kick();
        /* SEV + WFE clears the event latch; an edge after this is in PR. */
        __SEV();
        __WFE();
        uint32_t pr = EXTI->PR;
        if (pr & STOP_UART_LINE) {
            why = STOP_WAKE_UART;
            break;
        }
        if ((pr & STOP_ROW_LINES) || stop_left_key_down()) {
            why = STOP_WAKE_INPUT;
            break;
        }
        if (rtc_wakes >= max_wakes) {
            why = STOP_WAKE_TIMEOUT;
            break;
        }
        __WFE();
        if (RTC->ISR & RTC_ISR_WUTF) {
            rtc_wakes++;
            RTC->ISR = ~(RTC_ISR_WUTF | RTC_ISR_INIT);
            EXTI->PR = STOP_RTC_LINE;
            /* The STOP-context I2C timing assumes the HSI. */
            if (poll != NULL && (RCC->CFGR & RCC_CFGR_SWS) == RCC_CFGR_SWS_HSI) {
                nav_wake_filter.fed = false;
                *nav                = poll();
                if (!nav_wake_filter.fed || *nav == ZSA_NAV_SLEEP_ERROR) {
                    nav_wake_filter_drop();
                }
                sdiag_note_poll(*nav);
                if (*nav != ZSA_NAV_SLEEP_IDLE) {
                    why = STOP_WAKE_NAV;
                    break;
                }
            }
        }
    }
    SCB->SCR &= ~SCB_SCR_SLEEPDEEP_Msk;
    watchdog_kick();

    /* STOP wakes on HSI: back to HSE + PLL. */
    stm32_clock_init();

restore:
    if (poll != NULL) {
        stop_i2c_end();
    }
    stop_rtc_wakeup(false);
    for (uint32_t i = 0; t0_ok && why != STOP_WAKE_NONE && !t1_ok && i < RTC_RSF_SPINS; i++) {
        t1_ok = rtc_read_stamp(&t1);
    }
    EXTI->EMR         = emr;
    EXTI->RTSR        = rtsr;
    EXTI->FTSR        = ftsr;
    EXTI->PR          = STOP_ALL_LINES;
    EXTI->IMR         = imr;
    EXTI->IMR2        = imr2;
    SYSCFG->EXTICR[0] = exticr0;
    SYSCFG->EXTICR[1] = exticr1;
    SYSCFG->EXTICR[2] = exticr2;
    NVIC_ClearPendingIRQ(EXTI0_IRQn);
    NVIC_ClearPendingIRQ(EXTI1_IRQn);
    NVIC_ClearPendingIRQ(EXTI2_TSC_IRQn);
    NVIC_ClearPendingIRQ(EXTI3_IRQn);
    NVIC_ClearPendingIRQ(EXTI9_5_IRQn);
    NVIC_ClearPendingIRQ(EXTI15_10_IRQn);
    NVIC_ClearPendingIRQ(RTC_WKUP_IRQn);
    chSysUnlock();

    stop_strobes(false);

    if (why != STOP_WAKE_NONE) {
        /* What arrived while the clocks were restarting is noise. */
        zsa_uart_rx_discard();
        zsa_parser_init(&rx_parser);
        diag_sd_errors_discard();
    }

    if (why != STOP_WAKE_NONE) {
        uint64_t lsi = (uint64_t)rtc_wakes * STOP_RTC_PERIOD_LSI;
        if (t1_ok) {
            uint64_t cal = (uint64_t)rtc_ticks_between(&t0, &t1) * t0.a_div;
            /* The counted periods, within two calendar ticks, up to one more
             * period plus the clock restart. */
            if (cal + 2u * t0.a_div >= lsi && cal <= lsi + 2u * STOP_RTC_PERIOD_LSI + 2u * t0.a_div) {
                lsi   = cal;
                t1_ok = true;
            } else {
                t1_ok = false;
            }
        }
        if (t1_ok) {
            SDIAG_INC(stop_by_rtc);
        } else {
            SDIAG_INC(stop_by_wakes);
        }
        *stopped_ms = stop_lsi_to_ms(lsi);
    }
    return why;
}
#else
static bool stop_supported(void) {
    return false;
}
static void lsi_cal_task(void) {}
enum stop_wake { STOP_WAKE_NONE = 0, STOP_WAKE_INPUT, STOP_WAKE_UART, STOP_WAKE_TIMEOUT, STOP_WAKE_NAV };
static bool stop_i2c_available(void) {
    return false;
}
static void sdiag_i2c_snapshot(void) {}
static enum stop_wake stm32_stop(uint32_t max_ms, uint8_t (*poll)(void), uint8_t *nav, uint32_t *stopped_ms) {
    (void)max_ms;
    (void)poll;
    *nav        = ZSA_NAV_SLEEP_IDLE;
    *stopped_ms = 0;
    return STOP_WAKE_NONE;
}
bool zsa_stop_i2c_write(uint8_t addr, const uint8_t *data, uint8_t len) {
    (void)addr;
    (void)data;
    (void)len;
    return false;
}
bool zsa_stop_i2c_read(uint8_t addr, uint8_t *data, uint8_t len) {
    (void)addr;
    (void)data;
    (void)len;
    return false;
}
void zsa_stop_delay_us(uint16_t us) {
    (void)us;
}
#endif

/* After a wake by the nRF. Long enough to catch the next of the LINK_UP probes
 * a rebooted nRF sends every 100 ms, which carry no preamble. */
#define SLEEP_UART_WAKE_WINDOW_MS 150u

/* STOP is used only where every input can wake it: wireless on battery,
 * nothing held down, and no status LED blinking (it would freeze lit). Nor
 * during a left nav probe window, or before the nRF has the boost claim that
 * ends it. A nav device on the STM32's own bus is checked by
 * nav_sleep_prepare(). */
static uint8_t sleep_stop_block(void) {
    if (!stop_supported() || nrf_vbus_present || zsa_stm32_owns_right_bus()) {
        return SB_POWER;
    }
    if (!nav_boost_settled()) {
        return SB_BOOST;
    }
    if (dfu_led_green_owned || dfu_led_red_owned) {
        return SB_STATUS_LED;
    }
    for (uint8_t row = 0; row < MATRIX_ROWS; row++) {
        if (matrix_get_row(row)) {
            return SB_KEY_HELD;
        }
    }
    return SB_NONE;
}

/* The black frame has reached both LED drivers, or stopped trying. The left
 * chip is unpowered while its rail is off. */
static bool sleep_leds_settled(void) {
#ifdef RGB_MATRIX_ENABLE
    if (timer_elapsed32(sleep_entered_ms) >= ZSA_SLEEP_LED_SETTLE_MS) {
        return true;
    }
#    if ZSA_LEFT_LED_SLICED
    if (sleep_left_black_pending) {
        return false;
    }
#    endif
    if (left_led_rail_on && is31fl3731_pwm_buffer_dirty(ZSA_LED_DRIVER_LEFT)) {
        return false;
    }
    if (voyager_right_led_up() && is31fl3731_pwm_buffer_dirty(ZSA_LED_DRIVER_RIGHT)) {
        return false;
    }
#    if ZSA_LEFT_LED_SLICED
    if (left_led_rail_on && left_led_cycle_active) {
        return false;
    }
#    endif
#    if ZSA_RIGHT_LED_SLICED
    if (right_led_cycle_active) {
        return false;
    }
#    endif
#endif
    return true;
}

#ifdef ZSA_SLEEP_DIAG
static void sdiag_note_stop(enum stop_wake why, uint8_t nav, bool polled, uint32_t stopped_ms) {
    sdiag.stop_ms += stopped_ms;
    sdiag.block_prev_ms = sleep_awake_ms;
    if (why == STOP_WAKE_NONE) {
        if (sdiag.wake_none != UINT8_MAX) {
            sdiag.wake_none++;
        }
    } else {
        sdiag_inc(&sdiag.stop_entries);
        if (polled) {
            sdiag_inc(&sdiag.stop_nav_entries);
        }
        sdiag_inc(why == STOP_WAKE_INPUT ? &sdiag.wake_input : why == STOP_WAKE_UART ? &sdiag.wake_uart : why == STOP_WAKE_TIMEOUT ? &sdiag.wake_timeout : nav == ZSA_NAV_SLEEP_ACTIVITY ? &sdiag.wake_nav_activity : &sdiag.wake_nav_error);
    }
}
#else
static inline void sdiag_note_stop(enum stop_wake why, uint8_t nav, bool polled, uint32_t stopped_ms) {
    (void)why;
    (void)nav;
    (void)polled;
    (void)stopped_ms;
}
#endif

/* Stops once the running window has passed. idle_ms is the idle time so far;
 * a pending hibernate bounds the stop. */
static void sleep_stop_task(uint32_t idle_ms) {
    uint8_t block = sleep_stop_block();
    if (block == SB_NONE && !sleep_leds_settled()) {
        block = SB_LEDS;
    }
    if (block != SB_NONE) {
        sdiag_block(block);
        return;
    }
    if (timer_elapsed32(sleep_awake_ms) < sleep_window_ms || timer_elapsed32(last_rx_ms) < ZSA_SLEEP_WAKE_WINDOW_MS) {
        sdiag_block(SB_WINDOW);
        return;
    }

    uint32_t max_ms = UINT32_MAX;
    if (link_ready) {
        /* The last stretch before the hibernate step is spent running. */
        if (idle_ms + ZSA_SLEEP_WAKE_WINDOW_MS >= hibernate_due_ms) {
            sdiag_block(SB_STRETCH);
            return;
        }
        max_ms = hibernate_due_ms - idle_ms;
    }
    if (nav_sleep_windows() && !nav_left_local()) {
        /* Likewise the last stretch before the next left nav window. */
        uint32_t clock = sleep_clock_ms();
        if (clock + ZSA_SLEEP_WAKE_WINDOW_MS >= nav_sleep_due_ms) {
            sdiag_block(SB_STRETCH);
            return;
        }
        if (nav_sleep_due_ms - clock < max_ms) {
            max_ms = nav_sleep_due_ms - clock;
        }
    }

    /* A left nav device is polled from STOP, on a bus the driver is not
     * using. */
    uint8_t (*poll)(void);
    block = nav_sleep_prepare(&poll);
    if (block == SB_NONE && poll != NULL && !stop_i2c_available()) {
        block = SB_I2C_BUSY;
        sdiag_i2c_snapshot();
    }
    if (block != SB_NONE) {
        sdiag_block(block);
        return;
    }
    sdiag_block(SB_NONE);

    /* Re-asserted every time, so a lost frame cannot leave the nRF without
     * the preamble that wakes us for the right half. */
    send_idle_state(ZSA_IDLE_SLEEP);
    if (nav_cap_mask != 0 && link_ready) {
        send_nav_boost(nav_boost_sent);
    }

    uint32_t       stopped_ms;
    uint8_t        nav;
    enum stop_wake why = stm32_stop(max_ms, poll, &nav, &stopped_ms);

    sleep_stop_ms += stopped_ms;
    sleep_awake_ms  = timer_read32();
    sdiag_note_stop(why, nav, poll != NULL, stopped_ms);
    sleep_window_ms = (why == STOP_WAKE_UART) ? SLEEP_UART_WAKE_WINDOW_MS : ZSA_SLEEP_WAKE_WINDOW_MS;

    if (why == STOP_WAKE_NAV && nav == ZSA_NAV_SLEEP_ERROR) {
        if (++nav_sleep_errors >= NAV_SLEEP_MAX_POLL_ERRORS) {
            zsa_log("power: left nav poll failing, staying awake");
            nav_sleep_failed = true;
            SDIAG_SET(nav_fail, 2);
        }
    } else if (poll != NULL && stopped_ms != 0) {
        nav_sleep_errors = 0;
    }
    if (why == STOP_WAKE_NAV && nav == ZSA_NAV_SLEEP_ACTIVITY) {
        /* The device holds the input for its normal read path. */
        last_pointing_device_activity_trigger();
        sleep_exit_for(SE_NAV_POLL);
    }
}

static void idle_power_task(void) {
    static bool was_bluetooth = false;
    static bool usb_sent      = false;

    /* Only manage power stages when running wirelessly. PENDING stays awake
     * and reports nothing. */
    enum usb_transport t = usb_transport();
    if (t != UT_BLE) {
        if (t == UT_USB && (was_bluetooth || !usb_sent)) {
            usb_sent = true;
            send_usb_state(true);
            if (was_bluetooth) {
                was_bluetooth = false;
                zsa_nav_transport_changed();
            }
        }
        sleep_exit_for(SE_USB);
        return;
    }

    /* Just switched to bluetooth — reset idle baseline */
    if (!was_bluetooth) {
        was_bluetooth = true;
        idle_floor_ms = timer_read32();
        send_usb_state(false);
        zsa_nav_transport_changed();
        sleep_exit_for(SE_TRANSPORT);
        return;
    }

    /* An update produces no key activity, and a pairing is waiting on the
     * user: neither may be slept through. */
    if (zsa_wireless_dfu_active() || zsa_wireless_pairing_active()) {
        sleep_exit_for(SE_DFU_PAIRING);
        idle_floor_ms = timer_read32();
        return;
    }
    if (nrf_dfu_keep_awake) {
        sleep_exit_for(SE_DFU_AWAKE);
        idle_floor_ms = timer_read32();
        return;
    }
    /* The idle count restarts when the menu or the diagnostic view closes. */
    if (zsa_wireless_ble_menu_open()) {
        sleep_exit_for(SE_BLE_MENU);
        idle_floor_ms = timer_read32();
        return;
    }
    if (zsa_wireless_diag_view_open()) {
        sleep_exit_for(SE_DIAG_VIEW);
        idle_floor_ms = timer_read32();
        return;
    }

#ifdef ZSA_DEV_NO_SLEEP
    /* Dev toggle: keep the USB/BT state sync above (the nRF relies on those
     * edges) but stay Active. */
    return;
#endif

    /* The boot power gate runs its own hibernate. */
    if (power_gate != PG_OK) {
        return;
    }

    if (idle_step == ZSA_IDLE_ACTIVE) {
        uint32_t idle_ms     = last_input_activity_elapsed();
        uint32_t since_floor = timer_elapsed32(idle_floor_ms);
        if (since_floor < idle_ms) {
            idle_ms = since_floor;
        }
        if (idle_ms >= ZSA_SLEEP_TIMEOUT_MS) {
            sleep_enter(idle_ms);
        }
        return;
    }

    if (last_input_activity_time() != sleep_input_mark) {
        uint32_t last = last_input_activity_time();
        sleep_exit_for(last == last_pointing_device_activity_time() ? SE_POINTER : last == last_matrix_activity_time() ? SE_KEY : SE_INPUT_OTHER);
        return;
    }

    uint32_t idle_ms = sleep_idle_base_ms + sleep_clock_ms();

    /* Resent every ZSA_HIBERNATE_RESEND_MS while in Sleep, since the nRF can
     * refuse or fail without telling us. The nRF refuses with VBUS present,
     * and a VBUS change re-arms it. On the cable the right half is told over
     * I2C first, once per Sleep, and the left only once that write is ACKed;
     * a failed write is retried every ZSA_HIBERNATE_RIGHT_RETRY_MS. Off the
     * cable the left nRF asks the right over ESB. */
    if (idle_ms >= hibernate_due_ms && !nrf_vbus_present && link_ready) {
        if (zsa_stm32_owns_right_bus() && !right_ship_acked) {
            if (right_ship_ms != 0 && timer_elapsed32(right_ship_ms) < ZSA_HIBERNATE_RIGHT_RETRY_MS) {
                sleep_stop_task(idle_ms);
                return;
            }
            right_ship_ms = timer_read32();
            if (!right_ship_on_cable()) {
                sleep_stop_task(idle_ms);
                return;
            }
            right_ship_acked = true;
        }
        zsa_log("power: hibernate");
        zsa_wireless_cmd_hibernate();
        hibernate_due_ms = idle_ms + ZSA_HIBERNATE_RESEND_MS;
        return;
    }

    sleep_stop_task(idle_ms);
}

#ifdef RGB_MATRIX_ENABLE
/* ---- LED flush rate limiting ---- */

/* Strong override of is31fl3731.c's weak is31fl3731_should_flush() hook.
 * The cap is skipped only while the STM32 drives the real right chip over the
 * cable - a real chip on a real bus, cheap to flush at full rate like the left
 * one. Otherwise the left (real, local) driver flushes whole frames on USB and
 * is sliced off USB, and the right (emulated 0x77, relayed over ESB) driver is
 * capped to ZSA_RIGHT_LED_INTERVAL_MS: every flush it answers blocks on a
 * clock-stretched I2C write (~9 ms, against ~4.3 ms for a whole left frame,
 * 3.6 ms of it on the wire, measured 2026-09-21), and the right half doesn't
 * need matrix-scan-rate refresh.
 * Skipping a flush here does not clear pwm_buffer_dirty (only
 * is31fl3731_update_pwm_buffers() does, after it actually writes), so the
 * buffer stays dirty and the next permitted flush still sends the latest
 * colors - nothing is lost, just delayed. */
bool is31fl3731_should_flush(uint8_t index) {
    if (index == ZSA_LED_DRIVER_RIGHT && !voyager_right_led_up()) {
        return false;
    }
    if (index != ZSA_LED_DRIVER_RIGHT) {
#    if ZSA_LEFT_LED_SLICED
        if (!usb_hid_on_usb()) {
            /* left_led_slice_task() owns the left frame off USB. This is the
             * only point where rgb_matrix has a whole rendered frame, so it is
             * also the only point where a cycle may start. The frame is copied
             * here and kept until the next copy; none is taken mid-cycle. */
            if (!left_led_cycle_active) {
                is31fl3731_copy_pwm_buffer(ZSA_LED_DRIVER_LEFT, left_led_frame);
                left_frame_ready = true;
            }
            return false;
        }
#    endif
        return true;
    }
    if (zsa_stm32_owns_right_bus()) {
        return true;
    }
#    if ZSA_RIGHT_LED_SLICED
    /* right_led_slice_task() owns the mirror's frames. The frame is copied
     * here and kept until the next copy; none is taken mid-cycle. */
    if (!right_led_cycle_active) {
        is31fl3731_copy_pwm_buffer(ZSA_LED_DRIVER_RIGHT, right_led_frame);
        right_frame_ready = true;
    }
    return false;
#    else
    if (timer_elapsed32(last_right_led_flush_ms) < ZSA_RIGHT_LED_INTERVAL_MS) {
        return false;
    }
    last_right_led_flush_ms = timer_read32();
    return true;
#    endif
}

#    if ZSA_RIGHT_LED_SLICED
/* Sends the mirrored right-half frame one 16-byte PWM block per main-loop
 * pass. A cycle starts when is31fl3731_should_flush() has armed
 * right_frame_ready, the buffer is dirty and ZSA_RIGHT_LED_INTERVAL_MS has
 * passed since the last cycle started; dirty is cleared there, so colors set
 * during a cycle start the next one. The arm matters: rgb_matrix renders
 * RGB_MATRIX_LED_PROCESS_LIMIT LEDs per pass and the buffer goes dirty on the
 * first of them, so a cycle keyed on dirty alone would send half-rendered
 * frames. The blocks are sent from right_led_frame, the copy taken when the
 * frame was complete; if the live buffer differs from that copy at cycle start,
 * dirty stays set. A failed block or a change of bus owner abandons
 * the cycle and marks the buffer dirty again, so the next cycle resends the
 * whole frame - the same recovery the whole-frame flush had.
 * Runs from bluetooth_task(), after the trackpad fetch in the pass. */
static void right_led_slice_task(void) {
    if (!voyager_right_led_up() || zsa_stm32_owns_right_bus()) {
        if (right_led_cycle_active) {
            right_led_cycle_active = false;
            is31fl3731_set_pwm_buffer_dirty(ZSA_LED_DRIVER_RIGHT, true);
        }
        right_frame_ready = false;
        return;
    }

    if (!right_led_cycle_active) {
        /* With the matrix off, rgb_matrix flushes its black frame once, and a
         * cycle running at that flush does not take it. Nothing renders while
         * off, so the live buffer is a whole frame: take it here. */
        if (!right_frame_ready && !rgb_matrix_is_enabled() && is31fl3731_pwm_buffer_dirty(ZSA_LED_DRIVER_RIGHT)) {
            is31fl3731_copy_pwm_buffer(ZSA_LED_DRIVER_RIGHT, right_led_frame);
            right_frame_ready = true;
        }
        if (!right_frame_ready) {
            return;
        }
        if (timer_elapsed32(last_right_led_flush_ms) < ZSA_RIGHT_LED_INTERVAL_MS) {
            return;
        }
        right_frame_ready = false;
        if (!is31fl3731_pwm_buffer_dirty(ZSA_LED_DRIVER_RIGHT)) {
            return;
        }
        last_right_led_flush_ms = timer_read32();
        is31fl3731_set_pwm_buffer_dirty(ZSA_LED_DRIVER_RIGHT, !is31fl3731_pwm_buffer_matches(ZSA_LED_DRIVER_RIGHT, right_led_frame));
        right_led_cycle_active = true;
        right_led_block        = 0;
    }

    if (!is31fl3731_write_pwm_block_from(ZSA_LED_DRIVER_RIGHT, right_led_block, right_led_frame)) {
        right_led_cycle_active = false;
        is31fl3731_set_pwm_buffer_dirty(ZSA_LED_DRIVER_RIGHT, true);
        return;
    }
    if (++right_led_block >= IS31FL3731_PWM_BLOCK_COUNT) {
        right_led_cycle_active = false;
    }
}
#    endif

#    if ZSA_LEFT_LED_SLICED
/* Sends the left half's frame one 16-byte PWM block per main-loop pass while
 * off USB, the same way the right mirror is sliced. A cycle starts only where
 * the whole-frame flush would have run (is31fl3731_should_flush() arms
 * left_frame_ready when it refuses the left driver), which is also what caps
 * the rate at one cycle per RGB_MATRIX_LED_FLUSH_LIMIT. The blocks are sent from
 * left_led_frame, the copy taken there when the frame was complete, with the
 * same dirty check at cycle start as the right mirror. A failed write, a host
 * appearing or a resync abandons the cycle and marks the buffer dirty, so the
 * whole frame is sent again. The PWM page is re-selected before every block:
 * the left chip's busdev verify (led_function_page_ok in wireless_voyager.c) walks
 * to the function page and back between passes, and a failed walk back would
 * otherwise send PWM data into the function registers. */
static void left_led_slice_task(void) {
    /* No cycle running and nothing dirty: the chip holds the live buffer,
     * black since Sleep entry. */
    if (sleep_left_black_pending && ((!left_led_cycle_active && !is31fl3731_pwm_buffer_dirty(ZSA_LED_DRIVER_LEFT)) || timer_elapsed32(sleep_entered_ms) >= ZSA_SLEEP_LED_SETTLE_MS)) {
        sleep_left_black_pending = false;
    }
    /* Rail off: the chip is unpowered; the rail-on resync resends. A pending
     * Sleep black frame is still sent. */
    if (usb_hid_on_usb() || (!left_led_rail_on && !sleep_left_black_pending)) {
        if (left_led_cycle_active) {
            left_led_slice_abandon();
        }
        left_frame_ready = false;
        return;
    }

    if (!left_led_cycle_active) {
        /* As for the right mirror: with the matrix off, the one black flush
         * is not taken while a cycle runs. Take the live buffer here. */
        if (!left_frame_ready && !rgb_matrix_is_enabled() && is31fl3731_pwm_buffer_dirty(ZSA_LED_DRIVER_LEFT)) {
            is31fl3731_copy_pwm_buffer(ZSA_LED_DRIVER_LEFT, left_led_frame);
            left_frame_ready = true;
        }
        if (!left_frame_ready) {
            return;
        }
        left_frame_ready = false;
        if (!is31fl3731_pwm_buffer_dirty(ZSA_LED_DRIVER_LEFT)) {
            return;
        }
        is31fl3731_set_pwm_buffer_dirty(ZSA_LED_DRIVER_LEFT, !is31fl3731_pwm_buffer_matches(ZSA_LED_DRIVER_LEFT, left_led_frame));
        left_led_cycle_active = true;
        left_led_block        = 0;
    }

    if (is31fl3731_select_page(ZSA_LED_DRIVER_LEFT, IS31FL3731_COMMAND_FRAME_1) != I2C_STATUS_SUCCESS) {
        left_led_slice_abandon();
        return;
    }
    if (!is31fl3731_write_pwm_block_from(ZSA_LED_DRIVER_LEFT, left_led_block, left_led_frame)) {
        left_led_slice_abandon();
        return;
    }
    if (++left_led_block >= IS31FL3731_PWM_BLOCK_COUNT) {
        left_led_cycle_active = false;
    }
}
#    endif
#endif

/* ---- Bluetooth bank menu ---- */

_Static_assert(ZSA_BLE_MENU_BANK_KEYS >= 1, "each bank needs its number key");

const uint8_t zsa_ble_menu_keys[ZSA_BLE_BANK_COUNT][ZSA_BLE_MENU_BANK_KEYS][2] = ZSA_BLE_MENU_KEYS;

static bool     ble_menu_is_open;
static uint8_t  ble_menu_held;   /* banks with a key pressed in the menu, still down */
static uint8_t  ble_menu_forgot; /* held banks whose forget has fired */
static uint32_t ble_menu_active_ms; /* last open, press or held bank key */
static uint32_t ble_menu_press_ms[ZSA_BLE_BANK_COUNT];
static keypos_t ble_menu_hold_key[ZSA_BLE_BANK_COUNT]; /* key that started each hold */
static bool     ble_menu_close_pending; /* close armed by a bank connecting */
static uint32_t ble_menu_close_ms;      /* when the close was armed */
/* Keys whose press the menu swallowed; their release is swallowed too. */
static matrix_row_t ble_menu_swallowed[MATRIX_ROWS];
#ifdef RGB_MATRIX_ENABLE
static bool ble_menu_rgb_on;     /* matrix enabled at open */
static bool ble_menu_mode_moved; /* mode moved off RGB_MATRIX_NONE at open */
#endif

bool zsa_wireless_ble_menu_open(void) {
    return ble_menu_is_open;
}

#ifdef RGB_MATRIX_ENABLE
/* Matrix state an overlay restores on close: Sleep's saved state while asleep,
 * on while the boot power gate holds it off (PG_OK enables it), else current. */
static bool rgb_on_after_overlay(void) {
    if (idle_step != ZSA_IDLE_ACTIVE) {
        return sleep_rgb_on;
    }
    if (power_gate != PG_OK) {
        return true;
    }
    return rgb_matrix_is_enabled();
}
#endif

/* The menu draws from the indicator hooks, which rgb_matrix only runs while
 * enabled with an effect other than NONE. Brightness is left alone: the menu
 * writes absolute colors over every LED. */
static void ble_menu_rgb_assert(void) {
#ifdef RGB_MATRIX_ENABLE
    if (!power_gate_allows_rgb()) {
        return;
    }
    if (!rgb_matrix_is_enabled()) {
        rgb_matrix_enable_noeeprom();
    }
    if (rgb_matrix_get_mode() == RGB_MATRIX_NONE) {
        rgb_matrix_mode_noeeprom(RGB_MATRIX_SOLID_COLOR);
        ble_menu_mode_moved = true;
    }
#endif
}

static void ble_menu_open(void) {
    if (ble_menu_is_open) {
        return;
    }
    ble_menu_is_open       = true;
    ble_menu_held          = 0;
    ble_menu_forgot        = 0;
    ble_menu_close_pending = false;
    ble_menu_active_ms     = timer_read32();
#ifdef RGB_MATRIX_ENABLE
    ble_menu_rgb_on     = rgb_on_after_overlay();
    ble_menu_mode_moved = false;
#endif
    ble_menu_rgb_assert();
}

static void ble_menu_close(void) {
    if (!ble_menu_is_open) {
        return;
    }
    ble_menu_is_open       = false;
    ble_menu_held          = 0;
    ble_menu_forgot        = 0;
    ble_menu_close_pending = false;
    /* A bank left pairing stops advertising. */
    for (uint8_t bank = 0; bank < ZSA_BLE_BANK_COUNT; bank++) {
        if (zsa_wireless_ble_bank_view(bank) == ZSA_BLE_BANK_VIEW_PAIRING) {
            send_ble_bank(ZSA_BLE_BANK_OP_CANCEL, bank);
        }
    }
#ifdef RGB_MATRIX_ENABLE
    /* rgb_matrix_mode_noeeprom() cannot select NONE. */
    if (ble_menu_mode_moved) {
        rgb_matrix_config.mode = RGB_MATRIX_NONE;
    }
    if (!ble_menu_rgb_on && rgb_matrix_is_enabled()) {
        rgb_matrix_disable_noeeprom();
    }
#endif
}

/* Bank of a key position, or ZSA_BLE_BANK_COUNT for a non-bank key. */
static uint8_t ble_menu_bank_of(keypos_t key) {
    for (uint8_t bank = 0; bank < ZSA_BLE_BANK_COUNT; bank++) {
        for (uint8_t k = 0; k < ZSA_BLE_MENU_BANK_KEYS; k++) {
            if (zsa_ble_menu_keys[bank][k][0] == key.row && zsa_ble_menu_keys[bank][k][1] == key.col) {
                return bank;
            }
        }
    }
    return ZSA_BLE_BANK_COUNT;
}

/* Commands need a fresh table with the BLE stack on. */
static bool ble_banks_actionable(void) {
    return banks_fresh() && nrf_banks.state != ZSA_BLE_BANK_STATE_OFF;
}

static void ble_menu_tap(uint8_t bank) {
    if (!ble_banks_actionable()) {
        return;
    }
    switch (zsa_wireless_ble_bank_view(bank)) {
        case ZSA_BLE_BANK_VIEW_EMPTY:
            send_ble_bank(ZSA_BLE_BANK_OP_PAIR, bank);
            break;
        case ZSA_BLE_BANK_VIEW_STORED:
            send_ble_bank(ZSA_BLE_BANK_OP_CONNECT, bank);
            break;
        case ZSA_BLE_BANK_VIEW_CONNECTING:
        case ZSA_BLE_BANK_VIEW_PAIRING:
        case ZSA_BLE_BANK_VIEW_CONNECTED:
            send_ble_bank(ZSA_BLE_BANK_OP_DISCONNECT, bank);
            break;
        default:
            break;
    }
}

/* Arms a close of the open menu ZSA_BLE_MENU_CONNECT_CLOSE_MS from now. */
static void ble_menu_close_soon(void) {
    if (!ble_menu_is_open) {
        return;
    }
    ble_menu_close_pending = true;
    ble_menu_close_ms      = timer_read32();
}

/* Closes the menu when a USB host appears, ZSA_BLE_MENU_CONNECT_CLOSE_MS after
 * a bank connects, or after ZSA_BLE_MENU_IDLE_MS without a press or a held
 * bank key. Fires a bank's forget once its hold has lasted
 * ZSA_BLE_FORGET_HOLD_MS. Driven from bluetooth_task() because key events only
 * arrive on edges. */
static void ble_menu_task(void) {
    if (!ble_menu_is_open) {
        return;
    }
    if (usb_host_present()) {
        ble_menu_close();
        return;
    }
    if (ble_menu_close_pending && timer_elapsed32(ble_menu_close_ms) >= ZSA_BLE_MENU_CONNECT_CLOSE_MS) {
        ble_menu_close();
        return;
    }
    if (ble_menu_held) {
        ble_menu_active_ms = timer_read32();
    } else if (timer_elapsed32(ble_menu_active_ms) >= ZSA_BLE_MENU_IDLE_MS) {
        ble_menu_close();
        return;
    }
    ble_menu_rgb_assert();

    for (uint8_t bank = 0; bank < ZSA_BLE_BANK_COUNT; bank++) {
        uint8_t bit = (uint8_t)(1u << bank);
        if (!(ble_menu_held & bit) || (ble_menu_forgot & bit)) {
            continue;
        }
        if (timer_elapsed32(ble_menu_press_ms[bank]) < ZSA_BLE_FORGET_HOLD_MS) {
            continue;
        }
        ble_menu_forgot |= bit;
        if (ble_banks_actionable()) {
            send_ble_bank(ZSA_BLE_BANK_OP_FORGET, bank);
        }
    }
}

/* False swallows the event. While open every press is swallowed: a bank key
 * starts its bank's tap/hold unless another key of that bank already did, any
 * other key closes the menu. A release is swallowed only if its press was, so
 * keys held from before the menu release normally. Only the release of the key
 * that started a hold resolves it. */
static bool ble_menu_filter(keyrecord_t *record) {
    keypos_t key = record->event.key;

    if (!IS_KEYEVENT(record->event) || key.row >= MATRIX_ROWS || key.col >= MATRIX_COLS) {
        return true;
    }
    matrix_row_t pos  = (matrix_row_t)1 << key.col;
    uint8_t      bank = ble_menu_bank_of(key);
    uint8_t      bit  = (bank < ZSA_BLE_BANK_COUNT) ? (uint8_t)(1u << bank) : 0;

    if (!record->event.pressed) {
        if (!(ble_menu_swallowed[key.row] & pos)) {
            return true;
        }
        ble_menu_swallowed[key.row] &= (matrix_row_t)~pos;
        if ((ble_menu_held & bit) && ble_menu_hold_key[bank].row == key.row && ble_menu_hold_key[bank].col == key.col) {
            if (!(ble_menu_forgot & bit)) {
                ble_menu_tap(bank);
            }
            ble_menu_held &= (uint8_t)~bit;
            ble_menu_forgot &= (uint8_t)~bit;
        }
        return false;
    }

    if (!ble_menu_is_open) {
        ble_menu_swallowed[key.row] &= (matrix_row_t)~pos;
        return true;
    }
    ble_menu_swallowed[key.row] |= pos;
    ble_menu_active_ms = timer_read32();
    if (bit) {
        ble_menu_close_pending = false;
        if (!(ble_menu_held & bit)) {
            ble_menu_held |= bit;
            ble_menu_forgot &= (uint8_t)~bit;
            ble_menu_press_ms[bank] = timer_read32();
            ble_menu_hold_key[bank] = key;
        }
    } else {
        ble_menu_close();
    }
    return false;
}

/* ---- Diagnostic records ----
 *
 * STM32 record (struct zsa_stm32_diag): built from ldiag and the link state.
 * Saved every ZSA_STM32_DIAG_SAVE_MS with a magic and a CRC into CCM SRAM
 * (.ram4, no-init), so the copy from the boot before is still there after a
 * software, watchdog or pin reset; at boot it moves to the previous slot.
 *
 * Left nRF records (struct zsa_left_diag): fetched over UART a page at a time
 * with ZSA_MSG_QUERY_DIAG, one query in flight, and cached for the raw-HID
 * ORYX_CMD_GET_DIAG. */

#define STM32_DIAG_MAGIC 0x5A445347u /* "GSDZ" */

struct stm32_diag_slot {
    uint32_t              magic;
    struct zsa_stm32_diag rec;
    uint32_t              crc; /* diag_crc32 of magic and rec */
};

/* [0] this boot, [1] the boot before. */
#if defined(MCU_STM32)
static struct stm32_diag_slot stm32_diag_ret[2] __attribute__((section(".ram4")));
#else
static struct stm32_diag_slot stm32_diag_ret[2];
#endif

static uint16_t stm32_boot_count;
static uint8_t  stm32_reset_flags; /* RCC_CSR[31:24] at boot */
static uint32_t stm32_diag_saved_ms;

static uint32_t diag_crc32(const uint8_t *p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    while (n--) {
        crc ^= *p++;
        for (uint8_t bit = 0; bit < 8; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static uint32_t stm32_slot_crc(const struct stm32_diag_slot *slot) {
    return diag_crc32((const uint8_t *)slot, offsetof(struct stm32_diag_slot, crc));
}

static bool stm32_slot_valid(const struct stm32_diag_slot *slot) {
    return slot->magic == STM32_DIAG_MAGIC && slot->rec.version == ZSA_STM32_DIAG_VERSION && slot->crc == stm32_slot_crc(slot);
}

static uint8_t stm32_diag_transport(void) {
    switch (usb_transport()) {
        case UT_USB:
            return ZSA_STM32_DIAG_TRANSPORT_USB;
        case UT_BLE:
            return ZSA_STM32_DIAG_TRANSPORT_BLE;
        default:
            return ZSA_STM32_DIAG_TRANSPORT_PENDING;
    }
}

static void stm32_diag_build(struct zsa_stm32_diag *r) {
    memset(r, 0, sizeof(*r));
    r->version     = ZSA_STM32_DIAG_VERSION;
    r->len         = ZSA_STM32_DIAG_LEN;
    r->boot_count  = stm32_boot_count;
    r->uptime_s    = timer_read32() / 1000u;
    r->reset_flags = stm32_reset_flags;

    uint8_t f = 0;
    if (link_ready) f |= ZSA_STM32_DIAG_F_LINK;
    if (nrf_vbus_present) f |= ZSA_STM32_DIAG_F_VBUS;
    if (usb_host_present()) f |= ZSA_STM32_DIAG_F_USB_HOST;
    if (link_ready && nrf_ble_connected) f |= ZSA_STM32_DIAG_F_BLE_CONN;
    if (zsa_trrs_plugged()) f |= ZSA_STM32_DIAG_F_TRRS;
    if (voyager_right_led_up()) f |= ZSA_STM32_DIAG_F_RIGHT_LED;
    if (vbus_seen) f |= ZSA_STM32_DIAG_F_VBUS_SEEN;
    r->flags = f;

    r->transport      = stm32_diag_transport();
    r->idle_step      = (uint8_t)idle_step;
    r->right_link     = link_state_fresh() ? nrf_link_state : ZSA_STM32_DIAG_RIGHT_LINK_UNKNOWN;
    r->power_gate     = (uint8_t)power_gate;
    r->link_ups       = ldiag.link_ups;
    r->sd_overruns    = ldiag.sd_overruns;
    r->sd_framing     = ldiag.sd_framing;
    r->sd_noise       = ldiag.sd_noise;
    r->sd_parity      = ldiag.sd_parity;
    r->sd_queue_full  = ldiag.sd_queue_full;
    r->parser_resyncs = ldiag.parser_resyncs;
    r->crc_errors     = ldiag.crc_errors;
    r->frame_aborts   = ldiag.frame_aborts;
    r->frames_rx      = ldiag.frames_rx;
    r->frames_tx      = ldiag.frames_tx;
    r->rx_age_ms      = ldiag.frames_rx ? timer_elapsed32(ldiag.last_frame_ms) : ZSA_STM32_DIAG_AGE_NEVER;
    r->max_rx_gap_ms  = ldiag.max_rx_gap_ms;
    r->left_probes    = ldiag.left_probes;
    r->left_resets    = ldiag.left_resets;
}

static void stm32_diag_save(void) {
    struct stm32_diag_slot *slot = &stm32_diag_ret[0];
    slot->magic                  = STM32_DIAG_MAGIC;
    stm32_diag_build(&slot->rec);
    slot->crc           = stm32_slot_crc(slot);
    stm32_diag_saved_ms = timer_read32();
}

/* bluetooth_init(), after zsa_uart_init(). */
static void stm32_diag_boot(void) {
#if defined(MCU_STM32)
    stm32_reset_flags = (uint8_t)(RCC->CSR >> 24);
    RCC->CSR |= RCC_CSR_RMVF;
#endif
    if (stm32_slot_valid(&stm32_diag_ret[0])) {
        stm32_diag_ret[1] = stm32_diag_ret[0];
        stm32_boot_count  = (uint16_t)(stm32_diag_ret[0].rec.boot_count + 1u);
    } else {
        if (!stm32_slot_valid(&stm32_diag_ret[1])) {
            memset(&stm32_diag_ret[1], 0, sizeof(stm32_diag_ret[1]));
        }
        stm32_boot_count = 1;
    }
    memset(&stm32_diag_ret[0], 0, sizeof(stm32_diag_ret[0]));
    stm32_diag_save();
}

/* Counts the USART1 error flags raised since the last pass. */
static void diag_sd_errors_poll(void) {
    uint8_t f = zsa_uart_errors_take();
    if (f & ZSA_UART_ERR_OVERRUN) ldiag_inc(&ldiag.sd_overruns);
    if (f & ZSA_UART_ERR_FRAMING) ldiag_inc(&ldiag.sd_framing);
    if (f & ZSA_UART_ERR_NOISE) ldiag_inc(&ldiag.sd_noise);
    if (f & ZSA_UART_ERR_PARITY) ldiag_inc(&ldiag.sd_parity);
}

/* Drops the flags raised while the clocks restarted after STOP. */
static void diag_sd_errors_discard(void) {
    (void)zsa_uart_errors_take();
}

/* ---- Left nRF record fetch ---- */

#define LEFT_DIAG_RECORDS 2u
#define LEFT_DIAG_PAGES   ((ZSA_LEFT_DIAG_SIZE + ZSA_DIAG_PAGE_DATA - 1u) / ZSA_DIAG_PAGE_DATA)
#define LEFT_DIAG_STEPS   (LEFT_DIAG_RECORDS * LEFT_DIAG_PAGES)
/* Wait for one answer, and tries per page. */
#define LEFT_DIAG_REPLY_MS 50u
#define LEFT_DIAG_TRIES    3u

_Static_assert(LEFT_DIAG_PAGES <= 8, "page bits fit a uint8_t");

static uint8_t  left_diag_data[LEFT_DIAG_RECORDS][LEFT_DIAG_PAGES * ZSA_DIAG_PAGE_DATA];
static uint32_t left_diag_page_ms[LEFT_DIAG_RECORDS][LEFT_DIAG_PAGES];
static uint8_t  left_diag_pages_ok[LEFT_DIAG_RECORDS]; /* bit per page held */
static uint8_t  left_diag_len[LEFT_DIAG_RECORDS];      /* record size from the nRF */
static bool     left_diag_none[LEFT_DIAG_RECORDS];     /* the nRF has no such record */

static bool     left_fetch_active;
static uint8_t  left_fetch_step; /* record * LEFT_DIAG_PAGES + page */
static uint8_t  left_fetch_tries;
static bool     left_fetch_waiting;
static uint32_t left_fetch_sent_ms;
static bool     left_answered; /* an EVT_DIAG arrived since the last fetch start */

static void left_fetch_start(void) {
    left_fetch_active  = true;
    left_fetch_step    = 0;
    left_fetch_tries   = 0;
    left_fetch_waiting = false;
    left_answered      = false;
}

static void left_fetch_next(void) {
    left_fetch_step++;
    left_fetch_tries   = 0;
    left_fetch_waiting = false;
}

static void diag_left_page_rx(const uint8_t *payload, uint16_t len) {
    struct zsa_diag_page p;
    if (len < sizeof(p)) {
        return;
    }
    memcpy(&p, payload, sizeof(p));
    if (p.record >= LEFT_DIAG_RECORDS || p.page >= LEFT_DIAG_PAGES) {
        return;
    }
    left_answered = true;

    uint8_t bit = (uint8_t)(1u << p.page);
    if (p.status == ZSA_DIAG_PAGE_OK) {
        memcpy(&left_diag_data[p.record][p.page * ZSA_DIAG_PAGE_DATA], p.data, ZSA_DIAG_PAGE_DATA);
        left_diag_page_ms[p.record][p.page] = timer_read32();
        left_diag_pages_ok[p.record] |= bit;
        left_diag_len[p.record]  = p.total_len;
        left_diag_none[p.record] = false;
    } else if (p.status == ZSA_DIAG_PAGE_NO_REC) {
        left_diag_pages_ok[p.record] = 0;
        left_diag_none[p.record]     = true;
    }

    if (left_fetch_active && left_fetch_waiting && left_fetch_step == p.record * LEFT_DIAG_PAGES + p.page) {
        if (p.status != ZSA_DIAG_PAGE_OK) {
            /* Nothing more in this record. */
            left_fetch_step = (uint8_t)((p.record + 1u) * LEFT_DIAG_PAGES - 1u);
        }
        left_fetch_next();
    }
}

/* One query in flight; its answer is at most 28 B of payload. */
static void left_fetch_task(void) {
    if (!left_fetch_active) {
        return;
    }
    if (left_fetch_waiting) {
        if (timer_elapsed32(left_fetch_sent_ms) < LEFT_DIAG_REPLY_MS) {
            return;
        }
        left_fetch_waiting = false;
        if (++left_fetch_tries >= LEFT_DIAG_TRIES) {
            left_fetch_next();
        }
    }
    for (;;) {
        if (left_fetch_step >= LEFT_DIAG_STEPS) {
            left_fetch_active = false;
            return;
        }
        uint8_t rec  = left_fetch_step / LEFT_DIAG_PAGES;
        uint8_t page = left_fetch_step % LEFT_DIAG_PAGES;
        /* Pages past the record's reported size are skipped. */
        if (page > 0 && (left_diag_pages_ok[rec] & 1u) && (uint16_t)page * ZSA_DIAG_PAGE_DATA >= left_diag_len[rec]) {
            left_fetch_step++;
            continue;
        }
        struct zsa_diag_query q = {.record = rec, .page = page};
        zsa_wireless_send_frame(ZSA_MSG_QUERY_DIAG, (const uint8_t *)&q, sizeof(q));
        left_fetch_waiting = true;
        left_fetch_sent_ms = timer_read32();
        return;
    }
}

#ifdef COMMUNITY_MODULE_ORYX_ENABLE
static void diag_page_copy(oryx_diag_t *d, const uint8_t *rec, uint8_t rec_len, uint8_t page) {
    uint16_t off = (uint16_t)page * ORYX_DIAG_PAGE_DATA;
    if (off >= rec_len) {
        d->status = ORYX_DIAG_RANGE;
        return;
    }
    uint16_t n = rec_len - off;
    if (n > ORYX_DIAG_PAGE_DATA) {
        n = ORYX_DIAG_PAGE_DATA;
    }
    d->status    = ORYX_DIAG_OK;
    d->total_len = rec_len;
    memcpy(d->data, rec + off, n);
}

_Static_assert(ORYX_DIAG_PAGE_DATA == ZSA_DIAG_PAGE_DATA, "oryx pages carry whole UART pages");

/* Strong override of oryx.c's weak hook. */
void oryx_diag_fill(oryx_diag_t *d, uint8_t record, uint8_t page, uint8_t flags) {
    oryx_diag_reset(d);
    d->version = ORYX_DIAG_VERSION;
    d->record  = record;
    d->page    = page;

    if (flags & ORYX_DIAG_FLAG_FETCH) {
        left_fetch_start();
    }

    switch (record) {
        case ORYX_DIAG_REC_STM32: {
            struct zsa_stm32_diag r;
            stm32_diag_build(&r);
            diag_page_copy(d, (const uint8_t *)&r, sizeof(r), page);
            break;
        }
        case ORYX_DIAG_REC_STM32_PREV:
            if (!stm32_slot_valid(&stm32_diag_ret[1])) {
                d->status = ORYX_DIAG_NONE;
                break;
            }
            diag_page_copy(d, (const uint8_t *)&stm32_diag_ret[1].rec, sizeof(stm32_diag_ret[1].rec), page);
            break;
        case ORYX_DIAG_REC_LEFT:
        case ORYX_DIAG_REC_LEFT_PREV: {
            uint8_t rec = record - ORYX_DIAG_REC_LEFT;
            d->age_ms   = ORYX_DIAG_AGE_MAX;
            if (page >= LEFT_DIAG_PAGES) {
                d->status = ORYX_DIAG_RANGE;
            } else if (!(left_diag_pages_ok[rec] & (1u << page))) {
                d->status = ORYX_DIAG_NONE;
            } else {
                uint8_t len = left_diag_len[rec];
                if (len > sizeof(left_diag_data[rec])) {
                    len = sizeof(left_diag_data[rec]);
                }
                diag_page_copy(d, left_diag_data[rec], len, page);
                uint32_t age = timer_elapsed32(left_diag_page_ms[rec][page]);
                d->age_ms    = age > ORYX_DIAG_AGE_MAX ? ORYX_DIAG_AGE_MAX : (uint16_t)age;
            }
            break;
        }
        default:
            d->status = ORYX_DIAG_RANGE;
            break;
    }
}
#endif // COMMUNITY_MODULE_ORYX_ENABLE

/* ---- Radio firmware (ORYX_CMD_GET_RADIO_INFO) ----
 *
 * One ZSA_MSG_QUERY_RADIO_INFO in flight; its EVT_RADIO_INFO answers every
 * transport that asked. No reply after RADIO_INFO_TRIES waits, or no link:
 * the left fields stay 0.
 *
 * Wired, the right's radio is off and the left's copy of its tag lapses. When
 * the left's answer has no right tag and the STM32 owns the right bus, the
 * right's own confirm mailbox (0x54, twis0.c) is asked in READ mode before
 * answering, with the sequence ignition's confirm.c uses. */

#ifdef COMMUNITY_MODULE_ORYX_ENABLE
#    define RADIO_INFO_REPLY_MS LEFT_DIAG_REPLY_MS
#    define RADIO_INFO_TRIES    LEFT_DIAG_TRIES
/* Right mailbox: whole exchange, and STATUS poll interval. */
#    define RADIO_INFO_RIGHT_MS      250u
#    define RADIO_INFO_RIGHT_POLL_MS 5u

/* Right mailbox registers (twis0.c, MCUboot's twis21 scheme). */
#    define RIGHT_MBOX_REG_STATUS            0x00u
#    define RIGHT_MBOX_REG_LINE_IN_DATA      0x01u
#    define RIGHT_MBOX_REG_LINE_OUT_DATA     0x02u
#    define RIGHT_MBOX_REG_LEN_OUT           0x03u
#    define RIGHT_MBOX_STATUS_LINE_OUT_READY 0x02u

_Static_assert(sizeof(oryx_radio_info_t) == ZSA_RADIO_INFO_LEN, "oryx radio info mirrors the UART one");
_Static_assert(ORYX_RADIO_INFO_HASH_LEN == ZSA_RADIO_INFO_HASH_LEN, "same hash prefix");
_Static_assert(ORYX_RADIO_INFO_HASH_LEN <= ZSA_CONFIRM_HASH_LEN, "right_tag is a prefix of the mailbox hash");
_Static_assert(sizeof(struct zsa_confirm_query) == ZSA_CONFIRM_QUERY_LEN && sizeof(struct zsa_confirm_reply) == ZSA_CONFIRM_REPLY_LEN, "mailbox wire layouts");
_Static_assert(ORYX_RADIO_INFO_F_LEFT_VALID == ZSA_RADIO_INFO_F_LEFT_VALID && ORYX_RADIO_INFO_F_LEFT_CONFIRMED == ZSA_RADIO_INFO_F_LEFT_CONFIRMED && ORYX_RADIO_INFO_F_RIGHT_VALID == ZSA_RADIO_INFO_F_RIGHT_VALID && ORYX_RADIO_INFO_F_RIGHT_CONFIRMED == ZSA_RADIO_INFO_F_RIGHT_CONFIRMED, "same flag bits");

/* Board-provided (wireless_voyager.c), like voyager_right_nrf_read_telemetry(). */
extern bool voyager_right_nrf_mailbox_write(uint8_t reg, const uint8_t *data, uint16_t len);
extern bool voyager_right_nrf_mailbox_read(uint8_t reg, uint8_t *out, uint16_t len);

static uint8_t  radio_info_waiting; /* bit per oryx_transport_t */
static uint8_t  radio_info_tries;
static uint32_t radio_info_sent_ms;

/* Set while the right mailbox is being read; radio_info_held is the answer. */
static bool              radio_info_right_busy;
static bool              radio_info_right_written;
static uint32_t          radio_info_right_ms;
static uint32_t          radio_info_poll_ms;
static oryx_radio_info_t radio_info_held;

static void radio_info_answer(const oryx_radio_info_t *info) {
    uint8_t waiting       = radio_info_waiting;
    radio_info_waiting    = 0;
    radio_info_right_busy = false;
    for (uint8_t t = ORYX_TRANSPORT_USB; t <= ORYX_TRANSPORT_BLE; t++) {
        if (waiting & (1u << t)) {
            oryx_radio_info_send((oryx_transport_t)t, info);
        }
    }
}

/* The left part is settled: answer, or read the right mailbox first. */
static void radio_info_left_done(const oryx_radio_info_t *info) {
    if ((info->flags & ORYX_RADIO_INFO_F_RIGHT_VALID) || !zsa_stm32_owns_right_bus()) {
        radio_info_answer(info);
        return;
    }
    radio_info_held          = *info;
    radio_info_right_busy    = true;
    radio_info_right_written = false;
    radio_info_right_ms      = timer_read32();
    radio_info_poll_ms       = radio_info_right_ms - RADIO_INFO_RIGHT_POLL_MS;
}

/* One mailbox step: write a READ query, then poll STATUS for LINE_OUT_READY
 * and read LEN_OUT and LINE_OUT_DATA. Failed transfers are retried until
 * RADIO_INFO_RIGHT_MS. True once finished, with or without a right tag. */
static bool radio_info_right_step(void) {
    if (!zsa_stm32_owns_right_bus() || timer_elapsed32(radio_info_right_ms) >= RADIO_INFO_RIGHT_MS) {
        return true;
    }
    if (timer_elapsed32(radio_info_poll_ms) < RADIO_INFO_RIGHT_POLL_MS) {
        return false;
    }
    radio_info_poll_ms = timer_read32();

    if (!radio_info_right_written) {
        /* READ ignores the hash; zero never matches a running image. */
        struct zsa_confirm_query query = {.mode = ZSA_CONFIRM_MODE_READ};
        radio_info_right_written       = voyager_right_nrf_mailbox_write(RIGHT_MBOX_REG_LINE_IN_DATA, (const uint8_t *)&query, sizeof(query));
        return false;
    }

    uint8_t status;
    if (!voyager_right_nrf_mailbox_read(RIGHT_MBOX_REG_STATUS, &status, 1) || !(status & RIGHT_MBOX_STATUS_LINE_OUT_READY)) {
        return false;
    }
    uint8_t len_out;
    if (!voyager_right_nrf_mailbox_read(RIGHT_MBOX_REG_LEN_OUT, &len_out, 1)) {
        return false;
    }
    if (len_out != ZSA_CONFIRM_REPLY_LEN) {
        return true;
    }
    struct zsa_confirm_reply reply;
    if (!voyager_right_nrf_mailbox_read(RIGHT_MBOX_REG_LINE_OUT_DATA, (uint8_t *)&reply, sizeof(reply))) {
        return false;
    }

    /* READ answers ALREADY (confirmed) or RUNNING (not); anything else
     * carries no usable state. */
    if (reply.status == ZSA_CONFIRM_ALREADY || reply.status == ZSA_CONFIRM_RUNNING) {
        memcpy(radio_info_held.right_tag, reply.hash, sizeof(radio_info_held.right_tag));
        radio_info_held.flags &= (uint8_t)~ORYX_RADIO_INFO_F_RIGHT_CONFIRMED;
        radio_info_held.flags |= ORYX_RADIO_INFO_F_RIGHT_VALID;
        if (reply.status == ZSA_CONFIRM_ALREADY) {
            radio_info_held.flags |= ORYX_RADIO_INFO_F_RIGHT_CONFIRMED;
        }
    }
    return true;
}

static void radio_info_query_send(void) {
    send_command(ZSA_MSG_QUERY_RADIO_INFO);
    radio_info_sent_ms = timer_read32();
    radio_info_tries++;
}

/* Strong override of oryx.c's weak hook. */
void oryx_radio_info_request(oryx_transport_t from) {
    bool idle = radio_info_waiting == 0;
    radio_info_waiting |= (uint8_t)(1u << from);
    if (!idle) {
        return;
    }
    if (!link_ready) {
        oryx_radio_info_t info = {.format = ORYX_RADIO_INFO_FORMAT};
        radio_info_left_done(&info);
        return;
    }
    radio_info_tries = 0;
    radio_info_query_send();
}

static void radio_info_rx(const uint8_t *payload, uint16_t len) {
    struct zsa_radio_info r;
    if (!radio_info_waiting || radio_info_right_busy || len < sizeof(r)) {
        return;
    }
    memcpy(&r, payload, sizeof(r));

    oryx_radio_info_t info = {.format = ORYX_RADIO_INFO_FORMAT};
    if (r.format == ZSA_RADIO_INFO_FORMAT) {
        info.flags          = r.flags;
        info.left_major     = r.left_major;
        info.left_minor     = r.left_minor;
        info.left_revision  = r.left_revision;
        info.left_build_num = r.left_build_num;
        memcpy(info.left_hash, r.left_hash, sizeof(info.left_hash));
        if (r.flags & ZSA_RADIO_INFO_F_RIGHT_VALID) {
            memcpy(info.right_tag, r.right_tag, sizeof(info.right_tag));
        }
    }
    radio_info_left_done(&info);
}

static void radio_info_task(void) {
    if (!radio_info_waiting) {
        return;
    }
    if (radio_info_right_busy) {
        if (radio_info_right_step()) {
            radio_info_answer(&radio_info_held);
        }
        return;
    }
    if (timer_elapsed32(radio_info_sent_ms) < RADIO_INFO_REPLY_MS) {
        return;
    }
    if (link_ready && radio_info_tries < RADIO_INFO_TRIES) {
        radio_info_query_send();
        return;
    }
    oryx_radio_info_t info = {.format = ORYX_RADIO_INFO_FORMAT};
    radio_info_left_done(&info);
}
#else
static void radio_info_rx(const uint8_t *payload, uint16_t len) {
    (void)payload;
    (void)len;
}

static inline void radio_info_task(void) {}
#endif // COMMUNITY_MODULE_ORYX_ENABLE

/* ---- Bluetooth host slots (ORYX_CMD_GET_HOST_SLOTS) ----
 *
 * The left's EVT_HOST_SLOTS is cached; a request answers from a cache younger
 * than HOST_SLOTS_FRESH_MS, else sends one ZSA_MSG_QUERY_HOST_SLOTS and
 * answers every slot asked for when it replies. No reply after
 * HOST_SLOTS_TRIES waits, or no link: slot_count 0. */

#ifdef COMMUNITY_MODULE_ORYX_ENABLE
#    define HOST_SLOTS_REPLY_MS LEFT_DIAG_REPLY_MS
#    define HOST_SLOTS_TRIES    LEFT_DIAG_TRIES
#    define HOST_SLOTS_FRESH_MS 1000u

_Static_assert(ORYX_HOST_SLOT_F_PAIRED == ZSA_HOST_SLOT_F_PAIRED && ORYX_HOST_SLOT_F_CONNECTED == ZSA_HOST_SLOT_F_CONNECTED, "same flag bits");
_Static_assert(ORYX_HOST_SLOT_ADDR_UNKNOWN == ZSA_BLE_ADDR_TYPE_UNKNOWN, "same unknown address type");
_Static_assert(sizeof(((oryx_host_slot_t *)0)->addr) == sizeof(((struct zsa_host_slot_addr *)0)->addr), "same address length");

static struct zsa_host_slots host_slots_cache;
static bool                  host_slots_cached;
static uint32_t              host_slots_cached_ms;

/* Slots asked for, a bit per slot, per oryx_transport_t. */
static uint8_t  host_slots_waiting[ORYX_TRANSPORT_BLE + 1];
static uint8_t  host_slots_tries;
static uint32_t host_slots_sent_ms;

static bool host_slots_any_waiting(void) {
    for (uint8_t t = ORYX_TRANSPORT_USB; t <= ORYX_TRANSPORT_BLE; t++) {
        if (host_slots_waiting[t]) {
            return true;
        }
    }
    return false;
}

static void host_slot_answer_one(oryx_transport_t to, uint8_t slot, bool known) {
    oryx_host_slot_t info = {.slot = slot, .addr_type = ORYX_HOST_SLOT_ADDR_UNKNOWN};
    if (known) {
        info.slot_count = host_slots_cache.slot_count;
        if (slot < host_slots_cache.slot_count && slot < ZSA_HOST_SLOTS_MAX) {
            const struct zsa_host_slot_addr *e = &host_slots_cache.slot[slot];
            info.flags                         = e->flags;
            info.addr_type                     = e->addr_type;
            memcpy(info.addr, e->addr, sizeof(info.addr));
        }
    }
    oryx_host_slot_send(to, &info);
}

/* Answers every waiting slot, from the cache when known. */
static void host_slots_answer(bool known) {
    for (uint8_t t = ORYX_TRANSPORT_USB; t <= ORYX_TRANSPORT_BLE; t++) {
        uint8_t waiting       = host_slots_waiting[t];
        host_slots_waiting[t] = 0;
        for (uint8_t slot = 0; slot < 8; slot++) {
            if (waiting & (1u << slot)) {
                host_slot_answer_one((oryx_transport_t)t, slot, known);
            }
        }
    }
}

static void host_slots_query_send(void) {
    send_command(ZSA_MSG_QUERY_HOST_SLOTS);
    host_slots_sent_ms = timer_read32();
    host_slots_tries++;
}

/* Strong override of oryx.c's weak hook. */
void oryx_host_slots_request(oryx_transport_t from, uint8_t slot) {
    if (host_slots_cached && timer_elapsed32(host_slots_cached_ms) < HOST_SLOTS_FRESH_MS) {
        host_slot_answer_one(from, slot, true);
        return;
    }
    if (slot >= 8) {
        host_slot_answer_one(from, slot, false);
        return;
    }
    bool idle = !host_slots_any_waiting();
    host_slots_waiting[from] |= (uint8_t)(1u << slot);
    if (!idle) {
        return;
    }
    if (!link_ready) {
        host_slots_answer(false);
        return;
    }
    host_slots_tries = 0;
    host_slots_query_send();
}

static void host_slots_rx(const uint8_t *payload, uint16_t len) {
    if (len < sizeof(host_slots_cache)) {
        return;
    }
    memcpy(&host_slots_cache, payload, sizeof(host_slots_cache));
    host_slots_cached    = true;
    host_slots_cached_ms = timer_read32();
    if (host_slots_any_waiting()) {
        host_slots_answer(true);
    }
}

static void host_slots_task(void) {
    if (!host_slots_any_waiting()) {
        return;
    }
    if (timer_elapsed32(host_slots_sent_ms) < HOST_SLOTS_REPLY_MS) {
        return;
    }
    if (link_ready && host_slots_tries < HOST_SLOTS_TRIES) {
        host_slots_query_send();
        return;
    }
    host_slots_answer(false);
}
#else
static void host_slots_rx(const uint8_t *payload, uint16_t len) {
    (void)payload;
    (void)len;
}

static inline void host_slots_task(void) {}
#endif // COMMUNITY_MODULE_ORYX_ENABLE

/* ---- Left nRF blobs (ORYX_CMD_GET_BLOB, ORYX_CMD_FREEZE_SEEN) ----
 *
 * Pass-through, nothing cached: one ZSA_MSG_QUERY_BLOB in flight, and its
 * EVT_BLOB answers the transport that asked. No reply after BLOB_TRIES waits:
 * ORYX_BLOB_TIMEOUT. No link: ORYX_BLOB_NO_LINK. A request while one is in
 * flight: ORYX_BLOB_BUSY. */

_Static_assert(sizeof(struct zsa_blob_query) == 3, "zsa_blob_query is a wire layout");
_Static_assert(sizeof(struct zsa_blob_reply) == 7 + ZSA_BLOB_CHUNK, "zsa_blob_reply is a wire layout");

#ifdef COMMUNITY_MODULE_ORYX_ENABLE
#    define BLOB_REPLY_MS LEFT_DIAG_REPLY_MS
#    define BLOB_TRIES    LEFT_DIAG_TRIES
/* Reply bytes before data. */
#    define BLOB_REPLY_HEAD (sizeof(struct zsa_blob_reply) - ZSA_BLOB_CHUNK)

_Static_assert(ORYX_BLOB_CHUNK == ZSA_BLOB_CHUNK, "oryx chunks carry whole UART chunks");
_Static_assert(ORYX_BLOB_FREEZE == ZSA_BLOB_FREEZE && ORYX_BLOB_EVENTS == ZSA_BLOB_EVENTS, "same blob ids");
_Static_assert(ORYX_BLOB_OK == ZSA_BLOB_OK && ORYX_BLOB_NONE == ZSA_BLOB_NONE && ORYX_BLOB_BAD_OFFSET == ZSA_BLOB_BAD_OFFSET, "same status codes");

static bool             blob_waiting;
static oryx_transport_t blob_to;
static uint8_t          blob_which;
static uint16_t         blob_offset;
static uint8_t          blob_tries;
static uint32_t         blob_sent_ms;

static void blob_answer_status(oryx_transport_t to, uint8_t which, uint16_t offset, uint8_t status) {
    oryx_blob_t blob = {.which = which, .status = status, .offset = offset};
    oryx_blob_send(to, &blob);
}

static void blob_query_send(void) {
    struct zsa_blob_query q = {.which = blob_which, .offset = blob_offset};
    zsa_wireless_send_frame(ZSA_MSG_QUERY_BLOB, (const uint8_t *)&q, sizeof(q));
    blob_sent_ms = timer_read32();
    blob_tries++;
}

/* Strong override of oryx.c's weak hook. */
void oryx_blob_request(oryx_transport_t from, uint8_t which, uint16_t offset) {
    if (blob_waiting) {
        blob_answer_status(from, which, offset, ORYX_BLOB_BUSY);
        return;
    }
    if (!link_ready) {
        blob_answer_status(from, which, offset, ORYX_BLOB_NO_LINK);
        return;
    }
    blob_waiting = true;
    blob_to      = from;
    blob_which   = which;
    blob_offset  = offset;
    blob_tries   = 0;
    blob_query_send();
}

/* Strong override of oryx.c's weak hook. */
uint8_t oryx_freeze_seen(void) {
    if (!link_ready) {
        return ORYX_BLOB_NO_LINK;
    }
    send_command(ZSA_MSG_CMD_FREEZE_SEEN);
    return ORYX_BLOB_OK;
}

static void blob_rx(const uint8_t *payload, uint16_t len) {
    struct zsa_blob_reply r = {0};
    if (!blob_waiting || len < BLOB_REPLY_HEAD) {
        return;
    }
    memcpy(&r, payload, len < sizeof(r) ? len : sizeof(r));
    if (r.which != blob_which || r.offset != blob_offset || r.len > ZSA_BLOB_CHUNK || len < BLOB_REPLY_HEAD + r.len) {
        return;
    }
    oryx_blob_t blob = {
        .which     = r.which,
        .status    = r.status,
        .total_len = r.total_len,
        .offset    = r.offset,
        .len       = r.len,
    };
    memcpy(blob.data, r.data, r.len);
    blob_waiting = false;
    oryx_blob_send(blob_to, &blob);
}

static void blob_task(void) {
    if (!blob_waiting) {
        return;
    }
    if (timer_elapsed32(blob_sent_ms) < BLOB_REPLY_MS) {
        return;
    }
    if (link_ready && blob_tries < BLOB_TRIES) {
        blob_query_send();
        return;
    }
    blob_waiting = false;
    blob_answer_status(blob_to, blob_which, blob_offset, link_ready ? ORYX_BLOB_TIMEOUT : ORYX_BLOB_NO_LINK);
}
#else
static void blob_rx(const uint8_t *payload, uint16_t len) {
    (void)payload;
    (void)len;
}

static inline void blob_task(void) {}
#endif // COMMUNITY_MODULE_ORYX_ENABLE

/* ---- Diagnostic view ---- */

const uint8_t zsa_diag_keys[ZSA_DIAG_KEY_COUNT][2] = ZSA_DIAG_KEYS;

static bool         diag_view_is_open;
static uint32_t     diag_view_ms;  /* when it opened */
static bool         diag_holding;  /* BLE_MENU down, hold not yet resolved */
static keypos_t     diag_hold_key;
static uint32_t     diag_hold_ms;
/* Keys whose press the view swallowed; their release is swallowed too. */
static matrix_row_t diag_swallowed[MATRIX_ROWS];
#ifdef RGB_MATRIX_ENABLE
static bool diag_rgb_on;     /* matrix enabled at open */
static bool diag_mode_moved; /* mode moved off RGB_MATRIX_NONE at open */
#endif

bool zsa_wireless_diag_view_open(void) {
    return diag_view_is_open;
}

/* As ble_menu_rgb_assert(): the boot power gate keeps the matrix dark. */
static void diag_rgb_assert(void) {
#ifdef RGB_MATRIX_ENABLE
    if (!power_gate_allows_rgb()) {
        return;
    }
    if (!rgb_matrix_is_enabled()) {
        rgb_matrix_enable_noeeprom();
    }
    if (rgb_matrix_get_mode() == RGB_MATRIX_NONE) {
        rgb_matrix_mode_noeeprom(RGB_MATRIX_SOLID_COLOR);
        diag_mode_moved = true;
    }
#endif
}

static void diag_view_open(void) {
    if (diag_view_is_open) {
        return;
    }
    diag_view_is_open = true;
    diag_view_ms      = timer_read32();
#ifdef RGB_MATRIX_ENABLE
    diag_rgb_on     = rgb_on_after_overlay();
    diag_mode_moved = false;
#endif
    diag_rgb_assert();
    left_fetch_start();
}

static void diag_view_close(void) {
    if (!diag_view_is_open) {
        return;
    }
    diag_view_is_open = false;
#ifdef RGB_MATRIX_ENABLE
    if (diag_mode_moved) {
        rgb_matrix_config.mode = RGB_MATRIX_NONE;
    }
    if (!diag_rgb_on && rgb_matrix_is_enabled()) {
        rgb_matrix_disable_noeeprom();
    }
#endif
}

static void diag_hold_start(keypos_t key) {
    diag_holding  = true;
    diag_hold_key = key;
    diag_hold_ms  = timer_read32();
}

static void diag_hold_end(keypos_t key) {
    if (diag_holding && diag_hold_key.row == key.row && diag_hold_key.col == key.col) {
        diag_holding = false;
    }
}

/* False swallows the event. While open any press closes the view and is
 * swallowed with its release; keys held from before release normally. */
static bool diag_view_filter(keyrecord_t *record) {
    keypos_t key = record->event.key;

    if (!IS_KEYEVENT(record->event) || key.row >= MATRIX_ROWS || key.col >= MATRIX_COLS) {
        return true;
    }
    matrix_row_t pos = (matrix_row_t)1 << key.col;

    if (!record->event.pressed) {
        if (!(diag_swallowed[key.row] & pos)) {
            return true;
        }
        diag_swallowed[key.row] &= (matrix_row_t)~pos;
        return false;
    }
    if (!diag_view_is_open) {
        diag_swallowed[key.row] &= (matrix_row_t)~pos;
        return true;
    }
    diag_swallowed[key.row] |= pos;
    diag_view_close();
    return false;
}

static void diag_view_task(void) {
    if (diag_holding && timer_elapsed32(diag_hold_ms) >= ZSA_DIAG_HOLD_MS) {
        diag_holding = false;
        if (!zsa_wireless_dfu_active()) {
            ble_menu_close();
            diag_view_open();
        }
    }
    if (!diag_view_is_open) {
        return;
    }
    if (zsa_wireless_dfu_active() || timer_elapsed32(diag_view_ms) >= ZSA_DIAG_VIEW_TIMEOUT_MS) {
        diag_view_close();
        return;
    }
    diag_rgb_assert();
}

static void diag_task(void) {
    diag_sd_errors_poll();
    diag_view_task();
    if (!zsa_wireless_dfu_active()) {
        left_fetch_task();
    }
    if (timer_elapsed32(stm32_diag_saved_ms) >= ZSA_STM32_DIAG_SAVE_MS) {
        stm32_diag_save();
    }
}

static uint8_t diag_ok(bool ok) {
    return ok ? ZSA_DIAG_GREEN : ZSA_DIAG_RED;
}

void zsa_wireless_diag_colors(uint8_t colors[ZSA_DIAG_KEY_COUNT]) {
    bool rx_seen = ldiag.frames_rx != 0;
    uint32_t age = rx_seen ? timer_elapsed32(ldiag.last_frame_ms) : 0;
    bool fresh_link = link_state_fresh();

    colors[ZSA_DIAG_KEY_LINK]        = diag_ok(link_ready);
    colors[ZSA_DIAG_KEY_RX_FRESH]    = diag_ok(rx_seen && age < ZSA_DIAG_RX_FRESH_MS);
    colors[ZSA_DIAG_KEY_NRF_ANSWERS] = left_answered ? ZSA_DIAG_GREEN : left_fetch_active ? ZSA_DIAG_UNKNOWN : ZSA_DIAG_RED;
    colors[ZSA_DIAG_KEY_SERIAL_OK]   = diag_ok((ldiag.sd_overruns | ldiag.sd_framing | ldiag.sd_noise | ldiag.sd_parity | ldiag.sd_queue_full) == 0);
    colors[ZSA_DIAG_KEY_FRAMES_OK]   = diag_ok((ldiag.parser_resyncs | ldiag.frame_aborts) == 0);
    colors[ZSA_DIAG_KEY_VBUS]        = vbus_seen ? diag_ok(nrf_vbus_present) : ZSA_DIAG_UNKNOWN;
    colors[ZSA_DIAG_KEY_USB_HOST]    = diag_ok(usb_host_present());

    switch (usb_transport()) {
        case UT_USB:
            colors[ZSA_DIAG_KEY_TRANSPORT] = ZSA_DIAG_GREEN;
            break;
        case UT_BLE:
            colors[ZSA_DIAG_KEY_TRANSPORT] = ZSA_DIAG_BLUE;
            break;
        default:
            colors[ZSA_DIAG_KEY_TRANSPORT] = ZSA_DIAG_YELLOW;
            break;
    }

    colors[ZSA_DIAG_KEY_POWER_GATE]  = power_gate == PG_OK ? ZSA_DIAG_GREEN : power_gate == PG_WAIT ? ZSA_DIAG_YELLOW : ZSA_DIAG_RED;
    colors[ZSA_DIAG_KEY_NO_WATCHDOG] = diag_ok(!(stm32_reset_flags & (ZSA_STM32_RESET_IWDG | ZSA_STM32_RESET_WWDG)));
    colors[ZSA_DIAG_KEY_BLE]         = link_ready ? diag_ok(nrf_ble_connected) : ZSA_DIAG_UNKNOWN;
    colors[ZSA_DIAG_KEY_BATTERY]     = diag_ok(zsa_wireless_battery_fresh());

    if (!fresh_link) {
        colors[ZSA_DIAG_KEY_RIGHT_LINK] = ZSA_DIAG_UNKNOWN;
    } else if (nrf_link_state == ZSA_LINK_STATE_OK) {
        colors[ZSA_DIAG_KEY_RIGHT_LINK] = ZSA_DIAG_GREEN;
    } else if (nrf_link_state == ZSA_LINK_STATE_MISMATCH) {
        colors[ZSA_DIAG_KEY_RIGHT_LINK] = ZSA_DIAG_YELLOW;
    } else {
        colors[ZSA_DIAG_KEY_RIGHT_LINK] = ZSA_DIAG_RED;
    }
    colors[ZSA_DIAG_KEY_RIGHT_LED] = diag_ok(voyager_right_led_up());

    switch (usb_transport()) {
        case UT_BLE:
            colors[ZSA_DIAG_KEY_VBUS]     = ZSA_DIAG_NA;
            colors[ZSA_DIAG_KEY_USB_HOST] = ZSA_DIAG_NA;
            break;
        case UT_USB:
            colors[ZSA_DIAG_KEY_BLE] = ZSA_DIAG_NA;
            break;
        default:
            break;
    }
    if (zsa_trrs_plugged()) {
        colors[ZSA_DIAG_KEY_RIGHT_LINK] = ZSA_DIAG_NA;
    }

    /* Bar: one more key lit per bucket, colored by the bucket. */
    static const uint32_t bucket_ms[] = {1000u, 5000u, 30000u, 300000u};
    static const uint8_t  bucket_color[] = {ZSA_DIAG_GREEN, ZSA_DIAG_YELLOW, ZSA_DIAG_ORANGE, ZSA_DIAG_RED, ZSA_DIAG_RED};
    uint8_t bucket = 0;
    while (bucket < 4 && age >= bucket_ms[bucket]) {
        bucket++;
    }
    for (uint8_t i = 0; i <= ZSA_DIAG_KEY_AGE_OLDER - ZSA_DIAG_KEY_AGE_1S; i++) {
        colors[ZSA_DIAG_KEY_AGE_1S + i] = !rx_seen ? ZSA_DIAG_UNKNOWN : i <= bucket ? bucket_color[bucket] : ZSA_DIAG_OFF;
    }
}

/* Auto-generated per-module hook, called from pre_process_record_quantum()
 * before the tapping state machine and process_record_quantum() — returning
 * false drops the event before any keycode handling at all. This is the
 * lowest point a module can reach, and the only one that also covers held
 * keys, tap-hold resolution, combos and mouse keys in one place. */
bool pre_process_record_wireless(uint16_t keycode, keyrecord_t *record) {
    if (zsa_wireless_dfu_active()) {
        return false;
    }
    if (!diag_view_filter(record)) {
        return false;
    }
    if (!ble_menu_filter(record)) {
        return false;
    }
    return pre_process_record_wireless_kb(keycode, record);
}

#ifdef POINTING_DEVICE_ENABLE
/* Trackball motion and buttons, dropped at the report the module contributes
 * to pointing_device_task_modules(). */
report_mouse_t pointing_device_task_wireless(report_mouse_t mouse_report) {
    if (zsa_wireless_dfu_active()) {
        return (report_mouse_t){0};
    }
    return pointing_device_task_wireless_kb(mouse_report);
}
#endif

/* Auto-generated per-module hook, called from process_record_modules() before
 * process_record_kb/_user — returning false swallows the key before the keymap
 * sees it. Both edges are swallowed so no unmatched release leaks through. */
bool process_record_wireless(uint16_t keycode, keyrecord_t *record) {
    if (!process_record_wireless_kb(keycode, record)) {
        return false;
    }

    switch (keycode) {
        /* No-op with a USB host. */
        case BLE_MENU:
            if (record->event.pressed) {
                diag_hold_start(record->event.key);
                if (!usb_host_present()) {
                    ble_menu_open();
                }
            } else {
                diag_hold_end(record->event.key);
            }
            return false;
        /* Powers both halves off. The nRF refuses while USB is connected. On
         * the cable the right is told first, and the left only on its ACK. */
        case ZSA_SHIP_MODE:
            if (record->event.pressed && right_ship_on_cable()) {
                zsa_wireless_cmd_hibernate();
            }
            return false;
    }

    return true;
}

/* ---- bluetooth.h weak function implementations ---- */

void bluetooth_init(void) {
    zsa_uart_init(ZSA_WIRELESS_BAUD_RATE);
    active_pace_init();
    zsa_parser_init(&rx_parser);
    stm32_diag_boot();
    link_ready = false;
    last_link_up_ms = timer_read32();
    vbus_wait_ms    = timer_read32();
    power_gate_ms   = timer_read32();
    zsa_charge_stability_init(&chg_stab, nrf_power_budget_ma);
#ifdef ZSA_BLE_LOG
    zsa_log_tap_init();
    zsa_log("zsa_wireless: init (ZSA_BLE_LOG=on)");
#endif
    watchdog_start();
}

/* Charging policy: command both halves the rate the attached source allows.
 * See the adaptive-charging comment block at the top for the full rationale. */
static void power_budget_task(void) {
    /* Gated on the reported budget only, not usb_connected_state(): a wall
     * charger supplies VBUS without ever enumerating. The nRF reports a budget
     * only while VBUS is present, so the budget alone implies power. */
    /* Nothing is commanded before the nRF has said what the source is. The
     * PMICs are already sitting at the startup floor, so a guess made first
     * could only be wrong, and it would stop and restart both chargers to
     * apply a rate we are about to replace. */
    if (!link_ready || !pwr_budget_seen) {
        return;
    }

    /* Same pair for both halves: the right's LEDs no longer draw from the
     * cable's 5 V rail, so the right-only ceilings in the wire header are not
     * applied. */
    struct zsa_charge_limits want_left  = zsa_charge_limits_for_budget(zsa_charge_stability_budget(&chg_stab));
    struct zsa_charge_limits want_right = want_left;
#if defined(ZSA_RIGHT_VBUS_LIMIT_OVERRIDE_MA) && defined(ZSA_RIGHT_CHARGE_OVERRIDE_MA)
    /* Bench knob: command the right half a fixed pair instead of the policy's. */
    want_right.vbus_limit_ma = ZSA_RIGHT_VBUS_LIMIT_OVERRIDE_MA;
    want_right.charge_ma     = ZSA_RIGHT_CHARGE_OVERRIDE_MA;
#endif

    /* A changed budget is acted on at once; an unchanged one on the maintain
     * cadence. Both pairs are compared: the right's ceilings mean it can hold
     * still while the left moves. Both go out — the nRFs drop repeats, so the
     * resend is free. */
    bool changed = !limits_commanded || want_left.vbus_limit_ma != commanded_limits.vbus_limit_ma || want_left.charge_ma != commanded_limits.charge_ma || want_right.vbus_limit_ma != commanded_right_limits.vbus_limit_ma || want_right.charge_ma != commanded_right_limits.charge_ma;
    if (!changed && timer_elapsed32(last_pwr_maintain_ms) < PWR_BUDGET_MAINTAIN_INTERVAL_MS) {
        return;
    }

    zsa_wireless_send_frame(ZSA_MSG_CMD_CHARGE_LIMITS, (const uint8_t *)&want_left, sizeof(want_left));
    if (is_transport_connected()) {
        (void)voyager_right_nrf_set_charge_limits(want_right.vbus_limit_ma, want_right.charge_ma);
    }
    commanded_limits       = want_left;
    commanded_right_limits = want_right;
    limits_commanded       = true;
    last_pwr_maintain_ms   = timer_read32();
}

/* Feeds one wired right read (NULL: failed) to the VBUS stability detector. */
static void charge_stability_task(const struct zsa_right_telemetry *got) {
    struct zsa_pmic_rails rails;
    bool usable = got != NULL && nrf_vbus_present && zsa_trrs_plugged() && zsa_right_telemetry_rails(got, &rails) &&
                  (rails.flags & ZSA_PMIC_RAILS_PRESENT) && rails.vbusin_status != ZSA_PMIC_RAILS_REG_UNKNOWN;
    if (!usable) {
        zsa_charge_stability_break(&chg_stab);
        return;
    }
#ifdef ZSA_BENCH_FAKE_RIGHT_VBUS_LOSS
    /* Bench knob: right VBUS absent one sample in every 5 s. */
    bool present = (timer_read32() / 1000) % 5 != 0;
#else
    bool present = (rails.vbusin_status & ZSA_PMIC_RAILS_VBUS_PRESENT) != 0;
#endif
    if (zsa_charge_stability_sample(&chg_stab, timer_read32(), present)) {
        last_pwr_maintain_ms = 0;
    }
}

/* Refresh the right half's own reading while the STM32 masters its bus. Not
 * attempted otherwise: the right's TWIS slave is only reachable over the TRRS
 * net, and a read while the right owns that net would be two masters. Dropping
 * the cached value on the way out is the point — a wireless board must not
 * keep serving the last wired reading as if it were current. */
static void right_telemetry_task(void) {
    if (!zsa_stm32_owns_right_bus()) {
        right_tlm_valid = false;
        zsa_charge_stability_break(&chg_stab);
        return;
    }
    if (last_right_tlm_ms != 0 && timer_elapsed32(last_right_tlm_ms) < RIGHT_TLM_INTERVAL_MS) {
        return;
    }
    last_right_tlm_ms = timer_read32();

    struct zsa_right_telemetry got;
    right_tlm_valid = voyager_right_nrf_read_telemetry(&got) && zsa_right_telemetry_ok(&got);
    charge_stability_task(right_tlm_valid ? &got : NULL);
    if (right_tlm_valid) {
        right_tlm = got;
        /* Relay it to the left: wired, the right's radio is off, so this is
         * the only way the left learns the right's battery for BAS, its own
         * EVT_BATTERY and the BLE detail characteristic. Nothing is sent on a
         * failed read or when we do not own the bus — the left times the last
         * copy out instead. */
        if (link_ready) {
            zsa_wireless_send_frame(ZSA_MSG_CMD_RIGHT_TELEMETRY, (const uint8_t *)&got, sizeof(got));
            periodic_tx_ms = timer_read32();
        }
    }
}

#ifdef ZSA_SCAN_DIAG
#    ifdef ZSA_SLEEP_DIAG
static uint16_t sdiag_sat16(uint32_t v) {
    return v > UINT16_MAX ? UINT16_MAX : (uint16_t)v;
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* Next page as a CMD_SCAN_DIAG payload. */
static void sleep_diag_page(uint8_t *out) {
    uint8_t page = (uint8_t)(sdiag.page % SLEEP_DIAG_PAGES) + 1u;
    sdiag.page++;
    memset(out, 0, ZSA_SCAN_DIAG_SIZE);
    out[0]     = SLEEP_DIAG_PAGE_BASE + page;
    out[1]     = ZSA_SCAN_DIAG_LEN;
    uint8_t *p = out + 2;
    switch (page) {
        case 1:
            put16(p + 0, sdiag.stop_entries);
            put16(p + 2, sdiag.stop_nav_entries);
            put16(p + 4, sdiag.wake_input);
            put16(p + 6, sdiag.wake_uart);
            put16(p + 8, sdiag.wake_timeout);
            put16(p + 10, sdiag.wake_nav_activity);
            put16(p + 12, sdiag.wake_nav_error);
            break;
        case 2:
            put16(p + 0, sdiag.polls_idle);
            put16(p + 2, sdiag.polls_activity);
            put16(p + 4, sdiag.polls_error);
            p[6] = sdiag.last_poll;
            p[7] = (nav_sleep_ops == NULL) ? 0 : (nav_sleep_ops == zsa_nav_trackball_sleep_ops()) ? 1 : 2;
            memcpy(p + 8, sdiag.raw, sizeof(sdiag.raw));
            break;
        case 3:
            p[0] = sdiag.last_block;
            p[1] = sdiag.nav_fail;
            memcpy(p + 2, sdiag.ends, sizeof(sdiag.ends));
            p[6] = sdiag.i2c_err;
            p[7] = sdiag.i2c_snap;
            p[8] = sdiag.sleeps;
            p[9] = sdiag.wake_none;
            put16(p + 10, sdiag_sat16(sdiag.stop_ms / 1000u));
            put16(p + 12, sdiag_sat16((sdiag.sleep_ms + sdiag.stop_ms) / 1000u));
            break;
        case 4:
            for (uint8_t i = 0; i < 7; i++) {
                put16(p + 2 * i, sdiag_sat16(sdiag.block_ms[SB_WINDOW + i] / 100u));
            }
            break;
        case 6:
            put16(p + 0, sdiag.lsi_hz);
            put16(p + 2, sdiag.lsi_last_hz);
            put16(p + 4, sdiag.lsi_ok);
            put16(p + 6, sdiag.lsi_bad);
            put16(p + 8, sdiag.stop_by_rtc);
            put16(p + 10, sdiag.stop_by_wakes);
            put16(p + 12, sdiag.nav_noise_drops);
            break;
        default:
            for (uint8_t i = 0; i < 4; i++) {
                put16(p + 2 * i, sdiag_sat16(sdiag.block_ms[SB_NAV_NO_HOOK + i] / 100u));
            }
            put16(p + 8, (uint16_t)sdiag.motion_x);
            put16(p + 10, (uint16_t)sdiag.motion_y);
            put16(p + 12, sdiag.motion_reads);
            break;
    }
}
#    endif

/* One main-loop pass: fold the gap since the previous one into the window
 * and finalize the window every ZSA_SCAN_DIAG_INTERVAL_MS. */
static void scan_diag_task(void) {
    uint32_t now = timer_read32();

    if (!scan_diag_started) {
        scan_diag_started   = true;
        scan_diag_prev_ms   = now;
        scan_diag_window_ms = now;
        return;
    }

    uint32_t gap      = now - scan_diag_prev_ms;
    uint16_t gap_ms   = (gap > UINT16_MAX) ? UINT16_MAX : (uint16_t)gap;
    scan_diag_prev_ms = now;

    scan_diag_scans++;
    if (gap_ms > scan_diag_max_gap_ms) {
        scan_diag_max_gap_ms = gap_ms;
    }
    if (gap_ms > SCAN_DIAG_GAP_5MS) {
        scan_diag_over_5ms++;
    }
    if (gap_ms > SCAN_DIAG_GAP_20MS) {
        scan_diag_over_20ms++;
    }

    if ((now - scan_diag_window_ms) < ZSA_SCAN_DIAG_INTERVAL_MS) {
        return;
    }
    scan_diag_window_ms = now;

    uint16_t flags = 0;
    if (zsa_stm32_owns_right_bus()) {
        flags |= ZSA_SCAN_DIAG_FLAG_WIRED_RIGHT;
    }
    if (usb_hid_on_usb()) {
        flags |= ZSA_SCAN_DIAG_FLAG_USB_HOST;
    }

    scan_diag_last.version           = ZSA_SCAN_DIAG_VERSION;
    scan_diag_last.len               = ZSA_SCAN_DIAG_LEN;
    scan_diag_last.scans             = scan_diag_scans;
    scan_diag_last.max_gap_ms        = scan_diag_max_gap_ms;
    scan_diag_last.gaps_over_5ms     = scan_diag_over_5ms;
    scan_diag_last.gaps_over_20ms    = scan_diag_over_20ms;
    scan_diag_last.right_read_errors = zsa_matrix_right_read_errors();
    scan_diag_last.kbd_reports       = scan_diag_kbd_reports;
    scan_diag_last.flags             = flags;

#    ifdef ZSA_SLEEP_DIAG
    uint8_t page[ZSA_SCAN_DIAG_SIZE];
    sleep_diag_page(page);
    zsa_wireless_send_frame(ZSA_MSG_CMD_SCAN_DIAG, page, sizeof(page));
#    else
    zsa_wireless_send_frame(ZSA_MSG_CMD_SCAN_DIAG, (const uint8_t *)&scan_diag_last, sizeof(scan_diag_last));
#    endif
    periodic_tx_ms = timer_read32();

    scan_diag_scans      = 0;
    scan_diag_max_gap_ms = 0;
    scan_diag_over_5ms   = 0;
    scan_diag_over_20ms  = 0;
}
#else
static inline void scan_diag_task(void) {}
#endif

/* ---- Left nRF rescue ----
 *
 * An ignition update session that ends without restarting the left nRF leaves
 * it in MCUboot serial recovery, which only a reset leaves, and the keyboard
 * without USB or Bluetooth. After ZSA_LEFT_RESCUE_QUIET_MS of Active time with
 * no frame from it, an SMP request goes out on the shared UART (same uart00,
 * same 1 Mbaud in MCUboot). Only an NLIP answer leads to a reset: MCUboot does
 * not listen while it swaps, and the application ignores the line. Time in
 * Sleep, an update and the boot power gate's ship sequence restart the count.
 * At most ZSA_LEFT_RESCUE_MAX_PROBES probes and ZSA_LEFT_RESCUE_MAX_RESETS
 * resets per STM32 boot. */

/* "\n" ends any partial line, then NLIP: SMP v1 write, group 0, id 1 (console
 * echo control, answered rc 0 without side effects), payload {}. */
static const uint8_t left_rescue_probe[] = {
    0x0a, 0x06, 0x09, 0x41, 0x41, 0x73, 0x4b, 0x41, 0x41, 0x41, 0x42, 0x41, 0x41,
    0x41, 0x41, 0x41, 0x61, 0x41, 0x73, 0x34, 0x77, 0x3d, 0x3d, 0x0a,
};

static struct {
    uint32_t frames_seen;  /* ldiag.frames_rx at the last pass */
    uint32_t quiet_ms;     /* start of the counted silence */
    uint32_t due_ms;       /* silence before the next probe */
    uint32_t probe_ms;
    bool     probing;
    bool     answered;
    bool     no_hook;      /* the keyboard cannot reset the left nRF */
    bool     log_back;     /* log the first frame after a reset */
    uint8_t  nlip;         /* answer match: 0 hunt, 1 after 0x06, 2 in base64 */
    uint8_t  b64;          /* base64 characters in the matched line */
} rescue = {.due_ms = ZSA_LEFT_RESCUE_QUIET_MS};

static bool nlip_b64(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
}

/* Raw UART bytes while a probe is out: 0x06 0x09, base64, '\n'. */
static void left_rescue_rx(const uint8_t *p, uint16_t n) {
    if (!rescue.probing) {
        return;
    }
    for (uint16_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (rescue.nlip == 2) {
            if (c == '\n') {
                if (rescue.b64 >= 4) {
                    rescue.answered = true;
                }
                rescue.nlip = 0;
            } else if (nlip_b64(c)) {
                if (rescue.b64 < UINT8_MAX) {
                    rescue.b64++;
                }
            } else {
                rescue.nlip = c == 0x06 ? 1 : 0;
            }
        } else if (rescue.nlip == 1 && c == 0x09) {
            rescue.nlip = 2;
            rescue.b64  = 0;
        } else {
            rescue.nlip = c == 0x06 ? 1 : 0;
        }
    }
}

static bool left_rescue_excluded(void) {
    uint8_t phase = dfu_left_phase();
    return idle_step != ZSA_IDLE_ACTIVE || nrf_dfu_active || nrf_dfu_keep_awake || phase == ZSA_DFU_PHASE_UPLOAD || phase == ZSA_DFU_PHASE_SETTLE || power_gate == PG_CRITICAL || power_gate == PG_DONE;
}

static void left_rescue_task(void) {
    uint32_t now = timer_read32();

    if (ldiag.frames_rx != rescue.frames_seen) {
        rescue.frames_seen = ldiag.frames_rx;
        rescue.quiet_ms    = now;
        rescue.due_ms      = ldiag.left_resets ? ZSA_LEFT_RESCUE_AFTER_RESET_MS : ZSA_LEFT_RESCUE_QUIET_MS;
        rescue.probing     = false;
        if (rescue.log_back) {
            rescue.log_back = false;
            zsa_log("left: back after reset %u", (unsigned)ldiag.left_resets);
        }
        return;
    }
    if (left_rescue_excluded()) {
        rescue.quiet_ms = now;
        rescue.probing  = false;
        return;
    }

    if (rescue.probing) {
        if (rescue.answered) {
            rescue.probing  = false;
            rescue.quiet_ms = now;
            rescue.due_ms   = ZSA_LEFT_RESCUE_AFTER_RESET_MS;
            if (!zsa_wireless_left_nrf_reset_kb()) {
                rescue.no_hook = true;
                zsa_log("left: MCUboot answered, no reset line");
                return;
            }
            ldiag.left_resets++;
            rescue.log_back = true;
            zsa_log("left: MCUboot answered, reset %u", (unsigned)ldiag.left_resets);
        } else if (timer_elapsed32(rescue.probe_ms) >= ZSA_LEFT_RESCUE_ANSWER_MS) {
            rescue.probing  = false;
            rescue.quiet_ms = now;
            rescue.due_ms   = ZSA_LEFT_RESCUE_REPROBE_MS;
        }
        return;
    }

    if (rescue.no_hook || ldiag.left_resets >= ZSA_LEFT_RESCUE_MAX_RESETS || ldiag.left_probes >= ZSA_LEFT_RESCUE_MAX_PROBES) {
        return;
    }
    if (timer_elapsed32(rescue.quiet_ms) < rescue.due_ms) {
        return;
    }
    ldiag.left_probes++;
    zsa_log("left: silent, MCUboot probe %u", (unsigned)ldiag.left_probes);
    rescue.answered = false;
    rescue.nlip     = 0;
    rescue.probing  = true;
    rescue.probe_ms = timer_read32();
    zsa_uart_transmit(left_rescue_probe, sizeof(left_rescue_probe));
}

/* Feeds one byte from the nRF to the frame parser. */
static void uart_rx_byte(uint8_t byte) {
    enum zsa_parse_state state   = rx_parser.state;
    uint8_t              esc     = rx_parser.esc;
    uint16_t             resyncs = rx_parser.resyncs;
    if (byte == ZSA_SYNC_BYTE && state != ZSA_PARSE_HUNT) {
        ldiag_inc(&ldiag.frame_aborts);
    }
    int done = zsa_parser_feed(&rx_parser, byte);
    if (rx_parser.resyncs != resyncs) {
        ldiag_inc(&ldiag.parser_resyncs);
        if (state == ZSA_PARSE_CRC && !esc) {
            ldiag_inc(&ldiag.crc_errors);
        }
    }
    if (done) {
        if (ldiag.gap_armed) {
            uint32_t gap = last_rx_ms - ldiag.last_frame_ms;
            if (gap > ldiag.max_rx_gap_ms) {
                ldiag.max_rx_gap_ms = gap;
            }
        }
        ldiag.frames_rx++;
        ldiag.last_frame_ms = last_rx_ms;
        ldiag.gap_armed     = idle_step == ZSA_IDLE_ACTIVE;
        handle_rx_frame(&rx_parser.frame);
    }
}

/* Feeds every byte waiting from the nRF to the frame parser. A lap of the RX
 * ring counts in sd_queue_full and restarts the parser. */
static void uart_rx_drain(void) {
    /* static: called only from bluetooth_task() and active_pace_wait(). */
    static uint8_t chunk[64];

    for (;;) {
        bool     lapped = false;
        uint16_t n      = zsa_uart_read(chunk, sizeof(chunk), &lapped);
        if (lapped) {
            ldiag_inc(&ldiag.sd_queue_full);
            zsa_parser_init(&rx_parser);
            continue;
        }
        if (n == 0) {
            break;
        }
        last_rx_ms = timer_read32();
        left_rescue_rx(chunk, n);
        for (uint16_t i = 0; i < n; i++) {
            uart_rx_byte(chunk[i]);
        }
    }
}

#if ZSA_ACTIVE_PACE_US > 0 && defined(MCU_STM32)
/* ---- Main-loop pacing without VBUS ----
 *
 * Each pass ends by waiting for the next ZSA_ACTIVE_PACE_US boundary of the
 * system time, so the idle thread runs WFI. Reception from the nRF ends the
 * wait (zsa_uart_rx_event: idle line after a burst, or the RX DMA crossing half
 * or the end of its ring) and is drained at once. */
#    define PACE_RX_EVENT EVENT_MASK(0)

static event_listener_t pace_rx_listener;

static void active_pace_init(void) {
    chEvtRegisterMask(zsa_uart_rx_event(), &pace_rx_listener, PACE_RX_EVENT);
}

static void active_pace_wait(void) {
    if (nrf_vbus_present || usbGetDriverStateI(&USB_DRIVER) == USB_ACTIVE) {
        return;
    }
    /* Cleared before the ring check: a burst ending after the check signals. */
    chEvtGetAndClearEvents(PACE_RX_EVENT);
    osalSysLock();
    bool pending = zsa_uart_rx_pendingI();
    osalSysUnlock();
    if (!pending) {
        sysinterval_t period = TIME_US2I(ZSA_ACTIVE_PACE_US);
        systime_t     now    = chVTGetSystemTimeX();
        sysinterval_t left   = period - (sysinterval_t)(now % period);
        if (chEvtWaitAnyTimeout(PACE_RX_EVENT, left) == 0) {
            return;
        }
    }
    uart_rx_drain();
}

void housekeeping_task_wireless(void) {
    active_pace_wait();
}
#else
static inline void active_pace_init(void) {}
#endif

void bluetooth_task(void) {
    watchdog_kick();

    /* Process incoming frames */
    uart_rx_drain();

    /* Restart a left nRF left in MCUboot serial recovery */
    left_rescue_task();

    /* Periodically send LINK_UP until nRF responds */
    if (!link_ready && timer_elapsed32(last_link_up_ms) >= LINK_UP_INTERVAL_MS) {
        send_command(ZSA_MSG_LINK_UP);
        last_link_up_ms = timer_read32();
        nav_boost_dirty = true;
    }

    /* Announce our nav capabilities once the link is up (retries until acked) */
    nav_announce_task();

    /* Claim the left boost for a left nav device or a probe window */
    nav_boost_task();

    /* Nav presence level to the nRF */
    nav_state_task();

    /* Bank menu: forget holds, matrix kept on */
    ble_menu_task();

    /* Diagnostic view, UART error counts, left record fetch, CCM snapshot */
    diag_task();

    /* Oryx radio info: retry the left query, or answer without it */
    radio_info_task();

    /* Oryx host slots: retry the left query, or answer without it */
    host_slots_task();

    /* Oryx blob read: retry the left query, or answer without it */
    blob_task();

    /* Unblank if the nRF stopped refreshing the update state */
    dfu_state_task();

    /* Decide whether the matrix may come on after a brownout */
    power_gate_task();

    /* Maintain the adaptive-charging raise while a high-budget source is up */
    bus_grant_task();
    trrs_state_task();
    power_budget_task();

    /* Wired-mode source for the right half's battery */
    right_telemetry_task();

#if defined(RGB_MATRIX_ENABLE) && (ZSA_RIGHT_LED_SLICED || ZSA_LEFT_LED_SLICED)
    /* One PWM block of each sliced frame */
#    if ZSA_LEFT_LED_SLICED
    left_led_slice_task();
#    endif
#    if ZSA_RIGHT_LED_SLICED
    right_led_slice_task();
#    endif
#endif

    /* Main-loop regularity and link counters */
    scan_diag_task();

    dfu_led_task();
    low_battery_led_task();

    /* LSI frequency for the time spent in STOP */
    lsi_cal_task();

    idle_power_task();
}

/* USB gate for the HID routing below: QMK's usb_connected_state(), forced
 * false by the ZSA_BENCH_FORCE_NO_HOST bench knob. */
static bool usb_hid_on_usb(void) {
#ifdef ZSA_BENCH_FORCE_NO_HOST
    return false;
#else
    return usb_connected_state();
#endif
}

/* True whenever we are not on USB, so connection_auto_detect_host() picks
 * CONNECTION_HOST_BLUETOOTH and QMK hands every report to
 * bluetooth_send_keyboard() below. Deliberately not the BLE link state: the
 * nRF decides what to do with a report — including acting on key presses with
 * no host connected — so the STM32 no longer withholds reports when the link
 * is down. zsa_wireless_ble_connected() remains the real link state. */
bool bluetooth_is_connected(void) {
    return !usb_hid_on_usb();
}

bool bluetooth_can_send_nkro(void) {
    return false;
}

uint8_t bluetooth_keyboard_leds(void) {
    return nrf_led_state;
}

void bluetooth_send_keyboard(report_keyboard_t *report) {
    uint8_t payload[8];
    payload[0] = report->mods;
    payload[1] = report->reserved;
    for (uint8_t i = 0; i < KEYBOARD_REPORT_KEYS; i++) {
        payload[2 + i] = report->keys[i];
    }
    zsa_wireless_send_frame(ZSA_MSG_HID_KEYBOARD, payload, sizeof(payload));
    scan_diag_note_kbd_report();
}

void bluetooth_send_nkro(report_nkro_t *report) {
    /* NKRO not supported over BLE — nRF expects 6KRO */
    (void)report;
}

void bluetooth_send_mouse(report_mouse_t *report) {
    /*
     * 9-byte payload: buttons, boot_x int8, boot_y int8, x int16 LE,
     * y int16 LE, wheel int8, pan int8. Wheel/pan clamped to -127..127.
     */
    uint8_t frame[9];
    int16_t x = (int16_t)report->x;
    int16_t y = (int16_t)report->y;
    int16_t v = (int16_t)report->v;
    int16_t h = (int16_t)report->h;

    if (v > 127) v = 127;
    if (v < -127) v = -127;
    if (h > 127) h = 127;
    if (h < -127) h = -127;

    frame[0] = report->buttons;
#ifdef MOUSE_EXTENDED_REPORT
    frame[1] = (uint8_t)report->boot_x;
    frame[2] = (uint8_t)report->boot_y;
#else
    frame[1] = (uint8_t)(int8_t)x;
    frame[2] = (uint8_t)(int8_t)y;
#endif
    frame[3] = (uint8_t)((uint16_t)x & 0xFF);
    frame[4] = (uint8_t)((uint16_t)x >> 8);
    frame[5] = (uint8_t)((uint16_t)y & 0xFF);
    frame[6] = (uint8_t)((uint16_t)y >> 8);
    frame[7] = (uint8_t)(int8_t)v;
    frame[8] = (uint8_t)(int8_t)h;

    zsa_wireless_send_frame(ZSA_MSG_HID_MOUSE, frame, sizeof(frame));
}

#ifdef DIGITIZER_MODE_TOUCHPAD
/* Strong override of navigator_trackpad_ptp.c's weak
 * navigator_trackpad_output_touchpad() hook (see the extern declarations and
 * comment near the top of this file). Routes the PTP input report (report ID
 * 1, 16 B total) over UART as ZSA_MSG_HID_DIGITIZER — payload is the report
 * bytes minus the constant leading report_id byte — whenever we're not on
 * USB, mirroring the usb_connected_state() gate used by bluetooth_send_mouse()
 * above. Falls straight through to the real USB endpoint on USB so wired
 * behavior stays byte-identical. */
void navigator_trackpad_output_touchpad(report_digitizer_touchpad_t *report) {
    if (zsa_wireless_dfu_active()) {
        return;
    }
    /* keyboard.c does not count digitizer reports as input. */
    last_pointing_device_activity_trigger();
    if (usb_hid_on_usb()) {
        send_digitizer_touchpad(report);
        return;
    }
    _Static_assert(sizeof(report_digitizer_touchpad_t) == 1 + ZSA_HID_DIGITIZER_LEN,
                   "zsa_hid_digitizer payload size must track report_digitizer_touchpad_t");
    const uint8_t *bytes = (const uint8_t *)report;
    zsa_wireless_send_frame(ZSA_MSG_HID_DIGITIZER, bytes + 1, ZSA_HID_DIGITIZER_LEN);
}

/* Strong override of navigator_trackpad_ptp.c's weak
 * navigator_trackpad_output_touchpad_mouse() hook. The mouse-mode fallback
 * report (report ID 6: buttons + relative x/y) has no PTP-specific shape —
 * it's a plain relative pointer report — so rather than invent a second UART
 * message type, convert it to a report_mouse_t and reuse the existing mouse
 * path (ZSA_MSG_HID_MOUSE / bluetooth_send_mouse() above), which already
 * carries trackball motion over BLE. */
void navigator_trackpad_output_touchpad_mouse(report_digitizer_touchpad_mouse_t *report) {
    if (zsa_wireless_dfu_active()) {
        return;
    }
    last_pointing_device_activity_trigger();
    if (usb_hid_on_usb()) {
        send_digitizer_touchpad_mouse(report);
        return;
    }
    report_mouse_t mouse_report = {0};
    mouse_report.buttons        = report->buttons;
    mouse_report.x              = (mouse_xy_report_t)report->x;
    mouse_report.y              = (mouse_xy_report_t)report->y;
    bluetooth_send_mouse(&mouse_report);
}

/* Strong override of navigator_trackpad_ptp.c's weak
 * navigator_trackpad_wireless_input_mode() hook. Shadows the BLE host's PTP
 * input-mode writes (ZSA_MSG_EVT_DIGITIZER_MODE) whenever we're actually
 * wireless; on USB (or before any mode has ever arrived over UART) returns -1
 * so the USB feature-report state keeps governing. */
int16_t navigator_trackpad_wireless_input_mode(void) {
    if (usb_hid_on_usb() || !digitizer_wireless_mode_set) {
        return -1;
    }
    return (int16_t)digitizer_wireless_mode;
}
#endif // DIGITIZER_MODE_TOUCHPAD

void bluetooth_send_consumer(uint16_t usage) {
    uint8_t payload[3];
    payload[0] = REPORT_ID_CONSUMER;
    payload[1] = (uint8_t)(usage & 0xFF);
    payload[2] = (uint8_t)(usage >> 8);
    zsa_wireless_send_frame(ZSA_MSG_HID_SYSTEM, payload, sizeof(payload));
}

void bluetooth_send_system(uint16_t usage) {
    uint8_t payload[3];
    payload[0] = REPORT_ID_SYSTEM;
    payload[1] = (uint8_t)(usage & 0xFF);
    payload[2] = (uint8_t)(usage >> 8);
    zsa_wireless_send_frame(ZSA_MSG_HID_SYSTEM, payload, sizeof(payload));
}

#ifdef COMMUNITY_MODULE_ORYX_ENABLE
_Static_assert(RAW_EPSIZE == ZSA_ORYX_REPORT_LEN, "oryx report must match the wire report");
_Static_assert(ZSA_ORYX_REPORT_LEN <= ZSA_LOG_MAX_PAYLOAD, "oryx report must fit the send_frame buffer");

/* Strong override of oryx.c's weak hook. */
bool oryx_ble_send(const uint8_t *data) {
    if (!link_ready || !nrf_ble_connected) {
        return false;
    }
    zsa_wireless_send_frame(ZSA_MSG_ORYX_TO_HOST, data, ZSA_ORYX_REPORT_LEN);
    return true;
}
#endif

void bluetooth_send_raw_hid(uint8_t *data, uint8_t length) {
    /* Raw HID not supported over wireless */
    (void)data;
    (void)length;
}
