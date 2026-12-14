/* Copyright 2023 Colin Lam (Ploopy Corporation)
 * Copyright 2020 Christopher Courtney, aka Drashna Jael're  (@drashna) <drashna@live.com>
 * Copyright 2019 Sunjun Kim
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#include QMK_KEYBOARD_H

#include "rgblight.h"
#include "print.h"
#include "action.h"
#include "secret.h"
#include <math.h>

#include "../../../common/tmag5273wheel.h"
#include "pointing_device_gestures.h"

/* Ploopy のドラッグスクロール積算値（ploopyco.c で定義）。 */
extern float scroll_accumulated_h;
extern float scroll_accumulated_v;

/* ========================================================================= */
/* 定数                                                                      */
/* ========================================================================= */

/* スクロール処理の実行間隔 (ms)。 */
#define WHEEL_READ_INTERVAL_MS 10
/* デッドゾーン判定の余裕。TMAG5273_WHEEL_DEADZONE がこれより大きいこと。 */
#define WHEEL_DEADZONE_MARGIN 10
/* |delta| がこれ以下なら「動いていない」とみなす。 */
#define WHEEL_MOVE_THRESHOLD 2
/* 読み取りに失敗したセンサーを再試行する間隔 (ms)。
   1回のI2C読み取りは設定されたI2Cタイムアウトまで待つ可能性があるため、
   失敗後は毎サイクル再試行せず、この間隔を空ける。 */
#define WHEEL_RETRY_INTERVAL_MS 200

/* ノブ押下を検出するマトリクス位置 (keymap の左ノブ/右ノブ)。 */
#define KNOB_ROW 0
#define LEFT_KNOB_COL 6
#define RIGHT_KNOB_COL 7

/* 起動LED: OS検出後の点灯時間と、OS検出が来なかった場合の保険タイムアウト。 */
#define STARTUP_LED_ON_MS 1000
#define STARTUP_LED_FALLBACK_MS 2000

/* mouse_report の v/h は WHEEL_EXTENDED_REPORT 有効時のみ int16_t。
   HIDレポートの論理最小値に合わせ、最小値は -128 / -32768 ではなく -127 / -32767 とする。 */
#ifdef WHEEL_EXTENDED_REPORT
#    define WHEEL_REPORT_MAX ((int32_t)INT16_MAX)
#    define WHEEL_REPORT_MIN ((int32_t)INT16_MIN + 1)
#else
#    define WHEEL_REPORT_MAX ((int32_t)INT8_MAX)
#    define WHEEL_REPORT_MIN ((int32_t)INT8_MIN + 1)
#endif

/* ========================================================================= */
/* ホイール状態                                                              */
/* ========================================================================= */

typedef struct {
    const uint8_t addr;    /* TMAG5273 の I2C アドレス */
    const pin_t   pwr_pin; /* センサーの電源制御ピン */

    bool     configured;      /* 起動時のセンサー初期化に成功したか (失敗なら再起動まで無効) */
    bool     valid;           /* position / deadzone_center が有効か (読み取り成功済みか) */
    uint32_t retry_timer;     /* 直近の失敗時刻 (再試行間隔の計測用) */
    uint16_t position;        /* 直近の角度 */
    uint16_t deadzone_center; /* デッドゾーン中心 */
    uint32_t idle_ms;         /* 無操作の継続時間 */
    bool     idle_handled;    /* 無操作によるデッドゾーン移動を実施済みか */

    int32_t lowres_tick; /* 低解像度スクロールの積算値 */
    int32_t highres_rem; /* 高解像度スクロールの余り */
} wheel_t;

static wheel_t left_wheel  = {.addr = TMAG5273_D0_I2C_ADDRESS, .pwr_pin = TMAG5273_D0_PWR_PIN};
static wheel_t right_wheel = {.addr = TMAG5273_D1_I2C_ADDRESS, .pwr_pin = TMAG5273_D1_PWR_PIN};

static uint32_t last_scroll_time = 0;

/* 起動LED。 */
static uint32_t startup_led_timer   = 0;
static uint32_t startup_led_timeout = STARTUP_LED_FALLBACK_MS;
static bool     startup_led_active  = false;

/* ワンショットジェスチャー状態。 */
#define GESTURE_TAIL_IDLE_MS 150
#define GESTURE_TAIL_MOTION_THRESHOLD 1

static bool    gesture_armed            = false;
static int32_t gesture_start_position_x = 0;
static int32_t gesture_start_position_y = 0;

/* ジェスチャー成立後、ボールの慣性が収まるまでカーソル移動を抑制する。 */
static bool     gesture_tail_suppressing  = false;
static uint32_t gesture_last_motion_timer = 0;

/* ドラッグスクロールの切り替えと、積算値の初期化をまとめる。 */
static void drag_scroll_set_mode(bool enabled) {
    is_drag_scroll = enabled;

    /* モード切り替え時に前回の端数が残らないようにする。 */
    scroll_accumulated_h = 0.0f;
    scroll_accumulated_v = 0.0f;
}

/* ========================================================================= */
/* LED レイヤー                                                              */
/* ========================================================================= */

const rgblight_segment_t PROGMEM mac_layer_colour[]     = RGBLIGHT_LAYER_SEGMENTS({0, 2, HSV_GREEN});
const rgblight_segment_t PROGMEM windows_layer_colour[] = RGBLIGHT_LAYER_SEGMENTS({0, 2, HSV_BLUE});
const rgblight_segment_t PROGMEM other_layer_colour[]   = RGBLIGHT_LAYER_SEGMENTS({0, 2, HSV_YELLOW});

/* 起動時にホストOSを示すための点灯レイヤー。 */
const rgblight_segment_t *const PROGMEM my_rgb_layers[] = RGBLIGHT_LAYERS_LIST(mac_layer_colour, windows_layer_colour, other_layer_colour);

enum { MAC_LAYER_COLOUR = 0, WINDOWS_LAYER_COLOUR, OTHER_LAYER_COLOUR };

enum my_keycodes {
    PKC_GESTURE = SAFE_RANGE,
    PKC_DRAG_SCROLL,
};

enum { LAYER_BASE = 0 };

/* ========================================================================= */
/* OS 判定                                                                   */
/* ========================================================================= */

/* Cmd 系ショートカットを使うOS。 */
static inline bool host_is_apple(os_variant_t os) {
    return os == OS_MACOS || os == OS_IOS;
}

/* 高解像度スクロールを使うOS。macOS などは非対応のため低解像度にする。
   参考: https://github.com/qmk/qmk_firmware/issues/17585#issuecomment-2325248167 */
static inline bool host_uses_hires_scroll(os_variant_t os) {
    return os == OS_WINDOWS || os == OS_LINUX;
}

/* ========================================================================= */
/* ウィンドウ操作                                                            */
/* ========================================================================= */

static void window_left(void) {
    const os_variant_t os = detected_host_os();

    if (host_is_apple(os)) {
        tap_code16(LALT(KC_LEFT));
    } else if (os == OS_WINDOWS) {
        tap_code16(LGUI(KC_LEFT));
    }
}

static void window_right(void) {
    const os_variant_t os = detected_host_os();

    if (host_is_apple(os)) {
        tap_code16(LALT(KC_RIGHT));
    } else if (os == OS_WINDOWS) {
        tap_code16(LGUI(KC_RIGHT));
    }
}

static void window_maximize(void) {
    const os_variant_t os = detected_host_os();

    if (host_is_apple(os)) {
        tap_code16(LALT(KC_UP));
    } else if (os == OS_WINDOWS) {
        tap_code16(LGUI(KC_UP));
    }
}

static void window_minimize(void) {
    const os_variant_t os = detected_host_os();

    if (host_is_apple(os)) {
        tap_code16(G(KC_M));
    } else if (os == OS_WINDOWS) {
        tap_code16(LGUI(KC_DOWN));
    }
}

static void mission_control(void) {
    const os_variant_t os = detected_host_os();

    if (host_is_apple(os)) {
        tap_code16(LCTL(KC_UP));
    } else if (os == OS_WINDOWS) {
        tap_code16(LGUI(KC_TAB));
    }
}

/* ========================================================================= */
/* ジェスチャー                                                              */
/* ========================================================================= */

/* サブモジュール側の既定関数を上書きし、方向ごとの動作をここで定義する。 */
void pointing_device_gestures_trigger(uint8_t direction) {
    const os_variant_t host_os  = detected_host_os();
    const bool         is_apple = host_is_apple(host_os);

    /* 方向は 0-7、東から時計回り。 */
    switch (direction) {
        case 0: /* East: 次の仮想デスクトップ */
            if (host_os == OS_WINDOWS) {
                tap_code16(LCG(KC_RIGHT)); /* CTRL + GUI + RIGHT */
            } else if (host_os == OS_LINUX) {
                tap_code16(LCA(KC_RIGHT)); /* CTRL + ALT + RIGHT */
            } else {
                tap_code16(LCTL(KC_RIGHT)); /* macOS: CTRL + RIGHT */
            }
            break;

        case 1: /* South-East: ペースト */
            tap_code16(is_apple ? G(KC_V) : C(KC_V));
            break;

        case 2: /* South: コピー */
            tap_code16(is_apple ? G(KC_C) : C(KC_C));
            break;

        case 3: /* South-West: カット */
            tap_code16(is_apple ? G(KC_X) : C(KC_X));
            break;

        case 4: /* West: 前の仮想デスクトップ */
            if (host_os == OS_WINDOWS) {
                tap_code16(LCG(KC_LEFT)); /* CTRL + GUI + LEFT */
            } else if (host_os == OS_LINUX) {
                tap_code16(LCA(KC_LEFT)); /* CTRL + ALT + LEFT */
            } else {
                tap_code16(LCTL(KC_LEFT)); /* macOS: CTRL + LEFT */
            }
            break;

        case 5: /* North-West: Undo */
            tap_code16(is_apple ? G(KC_Z) : C(KC_Z));
            break;

        case 6: /* North: Task View / Mission Control (Linux は未割り当て) */
            if (host_os == OS_WINDOWS) {
                tap_code16(LGUI(KC_TAB));
            } else if (is_apple) {
                tap_code16(LCTL(KC_UP));
            }
            break;

        case 7: /* North-East: Redo */
            tap_code16(is_apple ? LSG(KC_Z) : C(KC_Y));
            break;

        default:
            break;
    }
}

/* 上記関数を上書きしているため、配列自体はコンパイルを通すためのダミー。 */
const uint16_t PROGMEM pointing_device_gestures[NUM_GESTURE_DIRECTIONS] = GESTURES_CARDINAL_AND_ORDINAL_DIRECTIONS(KC_NO, KC_NO, KC_NO, KC_NO, KC_NO, KC_NO, KC_NO, KC_NO);

/* ========================================================================= */
/* キーマップ                                                                */
/* ========================================================================= */

// clang-format off
#define LAYER_TRANSPARENT LAYOUT( \
    _______, _______, _______, _______, \
    _______, _______, _______, _______)

const uint16_t PROGMEM keymaps[][MATRIX_ROWS][MATRIX_COLS] = {
    // キー配置は物理的な見た目の並び
    // 上段: 左上外側 | 左上内側 | 右上内側 | 右上外側
    // 下段: 左下 | 右下 | 左ノブ | 右ノブ

    [LAYER_BASE] = LAYOUT(
        MS_BTN4,    MS_BTN5,    MS_BTN3,            MS_BTN2,
        MS_BTN1,    KC_F12,     PKC_DRAG_SCROLL,    PKC_GESTURE
    ),
    [1] = LAYER_TRANSPARENT,
    [2] = LAYER_TRANSPARENT,
    [3] = LAYER_TRANSPARENT,
    [4] = LAYER_TRANSPARENT,
    [5] = LAYER_TRANSPARENT,
    [6] = LAYER_TRANSPARENT,
    [7] = LAYER_TRANSPARENT,
};
// clang-format on

/* ========================================================================= */
/* 初期化                                                                    */
/* ========================================================================= */

/* 角度の基準位置を現在角度に合わせ直し、状態をリセットする。 */
static void wheel_resync(wheel_t *w, uint16_t angle) {
    w->position        = angle;
    w->deadzone_center = angle;
    w->idle_ms         = 0;
    w->idle_handled    = false;
    w->lowres_tick     = 0;
    w->highres_rem     = 0;
    w->valid           = true;
}

/* センサーに給電し、初期化して現在角度を基準にする。
   センサーの初期化に失敗した場合は configured = false とし、そのセンサーだけ無効にする
   (もう一方は影響を受けない)。
   初期角度の読み取りに失敗した場合は valid = false のままにし、
   wheel_poll() が最初に読み取りに成功した時点で基準を設定する。 */
static void wheel_init(wheel_t *w) {
    w->valid       = false;
    w->retry_timer = timer_read32();

    gpio_write_pin_high(w->pwr_pin);
    wait_us(370); /* TMAG tstart_power_up + 100us の余裕 */

    w->configured = tmag5273_init_device(w->addr);
    if (!w->configured) {
        dprintf("Wheel 0x%02X: sensor init failed, disabled\n", w->addr);
        return;
    }
    wait_ms(20);

    uint16_t angle;
    if (tmag5273_read_angle(w->addr, &angle)) {
        wheel_resync(w, angle);
    } else {
        w->retry_timer = timer_read32();
        dprintf("Wheel 0x%02X: initial angle read failed\n", w->addr);
    }
}

void keyboard_pre_init_user(void) {
    /* 両センサーの電源ピンを出力にして OFF にしておく。 */
    wheel_t *const wheels[] = {&left_wheel, &right_wheel};
    for (uint8_t i = 0; i < ARRAY_SIZE(wheels); i++) {
        gpio_set_pin_output_push_pull(wheels[i]->pwr_pin);
        gpio_write_pin_low(wheels[i]->pwr_pin);
    }
}

void keyboard_post_init_user(void) {
    /* ---- デバッグ ----
       有効にする場合は post_rules.mk の CONSOLE_ENABLE = yes も有効にすること。 */
    // debug_enable   = true;
    // debug_matrix   = true;
    // debug_keyboard = true;
    // debug_mouse    = true;

    /* ---- スクロールホイール ---- */
    tmag5273_init();
    wheel_init(&left_wheel);
    wheel_init(&right_wheel);
    last_scroll_time = timer_read32();

    /* ---- LED ---- */
    rgblight_layers = my_rgb_layers;

    rgblight_enable_noeeprom();
    rgblight_mode_noeeprom(RGBLIGHT_MODE_STATIC_LIGHT);
    rgblight_sethsv_noeeprom(0, 0, RGBLIGHT_VAL_STEP * 4);

    /* OS検出が来なくても消灯できるよう、保険のタイマーを始動する。 */
    startup_led_timer   = timer_read32();
    startup_led_timeout = STARTUP_LED_FALLBACK_MS;
    startup_led_active  = true;
}

/* ========================================================================= */
/* キー処理                                                                  */
/* ========================================================================= */

static bool physical_combo_process_record(uint16_t keycode, keyrecord_t *record);

/* 物理位置ベースの判定。通常のキー処理より前に実行する。 */
bool pre_process_record_user(uint16_t keycode, keyrecord_t *record) {
    return !physical_combo_process_record(keycode, record);
}

bool process_record_user(uint16_t keycode, keyrecord_t *record) {
    switch (keycode) {
        case PKC_GESTURE:
            if (record->event.pressed) {
                /* もう一度押すと待機中のジェスチャーをキャンセルする。 */
                gesture_armed            = !gesture_armed;
                gesture_start_position_x = 0;
                gesture_start_position_y = 0;

                /* 新しいジェスチャー操作を開始／キャンセルしたら、残留抑制をリセットする。 */
                gesture_tail_suppressing  = false;
                gesture_last_motion_timer = 0;
            }
            return false;

        case PKC_DRAG_SCROLL:
            /* 押すたびにトグル。解放イベントでは状態を変えない。 */
            if (record->event.pressed) {
                drag_scroll_set_mode(!is_drag_scroll);
            }
            return false;

        default:
            return true;
    }
}

/* ========================================================================= */
/* 物理位置ベースのコンボ                                                    */
/* ========================================================================= */

/* コンボの判定時間。 */
#define PHYSICAL_COMBO_TERM_MS 50

/* パスワードコンボは、2ボタンを同時に1秒間押し続けた場合だけ実行する。 */
#define PHYSICAL_PASSWORD_HOLD_MS 1000

/* 50ms内に現実的に発生する押下・解放イベント数より十分大きなバッファ。 */
#define PHYSICAL_EVENT_BUFFER_SIZE 64

/* info.json の物理マトリクス座標に対応するボタンID。 */
enum physical_buttons {
    PHYS_BOTTOM_LEFT = 0, // (0, 0)
    PHYS_TOP_LEFT,        // (0, 1)
    PHYS_TOP_LEFT_INNER,  // (0, 2)
    PHYS_TOP_RIGHT_INNER, // (0, 3)
    PHYS_TOP_RIGHT,       // (0, 4)
    PHYS_BOTTOM_RIGHT,    // (0, 5)
    PHYS_LEFT_KNOB,       // (0, 6)
    PHYS_RIGHT_KNOB,      // (0, 7)
    PHYS_BUTTON_COUNT,
};

#define PHYS_BIT(id) ((uint8_t)(1U << (id)))

#define PHYS_BOOTLOADER_MASK (PHYS_BIT(PHYS_BOTTOM_LEFT) | PHYS_BIT(PHYS_TOP_LEFT) | PHYS_BIT(PHYS_TOP_RIGHT) | PHYS_BIT(PHYS_BOTTOM_RIGHT))

enum physical_combo_actions {
    PHYS_ACTION_NONE,
    PHYS_ACTION_WINDOW_LEFT,
    PHYS_ACTION_WINDOW_RIGHT,
    PHYS_ACTION_MAXIMIZE,
    PHYS_ACTION_MINIMIZE,
    PHYS_ACTION_MISSION_CONTROL,
    PHYS_ACTION_PASSWORD,
};

/* 押下・解放イベントと、その押下を識別するID。 */
typedef struct {
    keyevent_t event;
    uint16_t   press_id;
} physical_buffered_event_t;

static physical_buffered_event_t physical_event_buffer[PHYSICAL_EVENT_BUFFER_SIZE];
static uint8_t                   physical_event_count = 0;

static uint16_t physical_current_press_id[PHYS_BUTTON_COUNT] = {0};
static uint16_t physical_next_press_id                       = 1;

static uint32_t physical_pressed_at[PHYS_BUTTON_COUNT] = {0};
static uint32_t physical_group_started_at              = 0;
static uint32_t physical_candidate_started_at          = 0;
static uint32_t physical_password_hold_started_at      = 0;

static uint8_t physical_down_mask        = 0;
static uint8_t physical_consumed_mask    = 0;
static uint8_t physical_passthrough_mask = 0;
/* スクロールモード解除に使ったクリックは、解放まで通常処理へ流さない。 */
static uint8_t physical_drag_scroll_exit_mask = 0;

static bool physical_combo_active       = false;
static bool physical_bootloader_pending = false;
static bool physical_replaying          = false;

static enum physical_combo_actions physical_combo_candidate      = PHYS_ACTION_NONE;
static uint16_t                    physical_candidate_press_id_a = 0;
static uint16_t                    physical_candidate_press_id_b = 0;

/* row / col から物理ボタンIDを取得する。 */
static int8_t physical_button_from_position(uint8_t row, uint8_t col) {
    if (row != 0) {
        return -1;
    }

    switch (col) {
        case 0:
            return PHYS_BOTTOM_LEFT;
        case 1:
            return PHYS_TOP_LEFT;
        case 2:
            return PHYS_TOP_LEFT_INNER;
        case 3:
            return PHYS_TOP_RIGHT_INNER;
        case 4:
            return PHYS_TOP_RIGHT;
        case 5:
            return PHYS_BOTTOM_RIGHT;
        case 6:
            return PHYS_LEFT_KNOB;
        case 7:
            return PHYS_RIGHT_KNOB;
        default:
            return -1;
    }
}

/* 押下イベントごとの一意なIDを発行する。0は未使用。 */
static uint16_t physical_allocate_press_id(void) {
    uint16_t id = physical_next_press_id++;

    if (physical_next_press_id == 0) {
        physical_next_press_id = 1;
    }

    if (id == 0) {
        id = physical_next_press_id++;
    }

    return id;
}

/* イベントを保存する。 */
static bool physical_buffer_event(keyevent_t event, uint16_t press_id) {
    if (physical_event_count >= PHYSICAL_EVENT_BUFFER_SIZE) {
        return false;
    }

    physical_event_buffer[physical_event_count++] = (physical_buffered_event_t){
        .event    = event,
        .press_id = press_id,
    };

    return true;
}

/* 指定した2ボタンが同時に押され、押下間隔が判定時間内か調べる。 */
static bool physical_pair_is_down(uint8_t a, uint8_t b) {
    const uint8_t mask = PHYS_BIT(a) | PHYS_BIT(b);

    if ((physical_down_mask & mask) != mask) {
        return false;
    }

    const uint32_t age_a     = timer_elapsed32(physical_pressed_at[a]);
    const uint32_t age_b     = timer_elapsed32(physical_pressed_at[b]);
    const uint32_t older_age = (age_a > age_b) ? age_a : age_b;

    return older_age <= PHYSICAL_COMBO_TERM_MS;
}

/* コンボを記録する。判定期限はペアのうち先に押されたボタンから数える。 */
static void physical_combo_set_candidate(enum physical_combo_actions action, uint8_t a, uint8_t b) {
    const uint32_t age_a = timer_elapsed32(physical_pressed_at[a]);
    const uint32_t age_b = timer_elapsed32(physical_pressed_at[b]);

    physical_combo_candidate = action;

    if (age_a >= age_b) {
        physical_candidate_started_at = physical_pressed_at[a];
    } else {
        physical_candidate_started_at = physical_pressed_at[b];
    }

    physical_candidate_press_id_a = physical_current_press_id[a];
    physical_candidate_press_id_b = physical_current_press_id[b];

    /* パスワードは2つ目のボタンが押され、ペアが成立した時点から長押し時間を計測する。 */
    if (action == PHYS_ACTION_PASSWORD) {
        physical_password_hold_started_at = timer_read32();
    }
}

/* 4隅がすべて押され、4つの押下が判定時間内に収まっているか調べる。 */
static bool physical_bootloader_chord_is_down(void) {
    if ((physical_down_mask & PHYS_BOOTLOADER_MASK) != PHYS_BOOTLOADER_MASK) {
        return false;
    }

    const uint8_t corners[] = {
        PHYS_BOTTOM_LEFT,
        PHYS_TOP_LEFT,
        PHYS_TOP_RIGHT,
        PHYS_BOTTOM_RIGHT,
    };

    uint32_t oldest_age = 0;

    for (uint8_t i = 0; i < ARRAY_SIZE(corners); i++) {
        const uint32_t age = timer_elapsed32(physical_pressed_at[corners[i]]);
        if (age > oldest_age) {
            oldest_age = age;
        }
    }

    return oldest_age <= PHYSICAL_COMBO_TERM_MS;
}

/* 現在の押下状態からコンボを検出する。 */
static void physical_combo_detect(void) {
    /* ブートローダーは他のコンボより優先する。 */
    if (physical_bootloader_chord_is_down()) {
        physical_bootloader_pending = true;
        return;
    }

    /* 最初に成立した2ボタンコンボを維持する。 */
    if (physical_combo_candidate != PHYS_ACTION_NONE) {
        return;
    }

    /*
     * 1回の押下で複数のペアが同時に成立した場合の優先順位:
     * 最小化 > 左寄せ > 右寄せ > 最大化 > Mission Control > パスワード
     */
    if (physical_pair_is_down(PHYS_BOTTOM_LEFT, PHYS_BOTTOM_RIGHT)) {
        physical_combo_set_candidate(PHYS_ACTION_MINIMIZE, PHYS_BOTTOM_LEFT, PHYS_BOTTOM_RIGHT);
    } else if (physical_pair_is_down(PHYS_TOP_LEFT, PHYS_BOTTOM_LEFT)) {
        physical_combo_set_candidate(PHYS_ACTION_WINDOW_LEFT, PHYS_TOP_LEFT, PHYS_BOTTOM_LEFT);
    } else if (physical_pair_is_down(PHYS_TOP_RIGHT, PHYS_BOTTOM_RIGHT)) {
        physical_combo_set_candidate(PHYS_ACTION_WINDOW_RIGHT, PHYS_TOP_RIGHT, PHYS_BOTTOM_RIGHT);
    } else if (physical_pair_is_down(PHYS_TOP_LEFT_INNER, PHYS_TOP_RIGHT_INNER)) {
        physical_combo_set_candidate(PHYS_ACTION_MAXIMIZE, PHYS_TOP_LEFT_INNER, PHYS_TOP_RIGHT_INNER);
    } else if (physical_pair_is_down(PHYS_LEFT_KNOB, PHYS_RIGHT_KNOB)) {
        physical_combo_set_candidate(PHYS_ACTION_MISSION_CONTROL, PHYS_LEFT_KNOB, PHYS_RIGHT_KNOB);
    } else if (
        SECRET_PASSWORD_BUTTON_A < PHYS_BUTTON_COUNT &&
        SECRET_PASSWORD_BUTTON_B < PHYS_BUTTON_COUNT &&
        SECRET_PASSWORD_BUTTON_A != SECRET_PASSWORD_BUTTON_B &&
        physical_pair_is_down(SECRET_PASSWORD_BUTTON_A, SECRET_PASSWORD_BUTTON_B)
    ) {
        physical_combo_set_candidate(PHYS_ACTION_PASSWORD, SECRET_PASSWORD_BUTTON_A, SECRET_PASSWORD_BUTTON_B);
    }
}

/* 成立したコンボに対応するOSショートカットを実行する。 */
static void physical_combo_execute(enum physical_combo_actions action) {
    switch (action) {
        case PHYS_ACTION_WINDOW_LEFT:
            window_left();
            break;

        case PHYS_ACTION_WINDOW_RIGHT:
            window_right();
            break;

        case PHYS_ACTION_MAXIMIZE:
            window_maximize();
            break;

        case PHYS_ACTION_MINIMIZE:
            window_minimize();
            break;

        case PHYS_ACTION_MISSION_CONTROL:
            mission_control();
            break;

        case PHYS_ACTION_PASSWORD: {
            const os_variant_t os = detected_host_os();

            if (host_is_apple(os)) {
                SEND_STRING(SECRET_PASSWORD_MACOS SS_TAP(X_ENTER));
            } else if (os == OS_WINDOWS) {
                SEND_STRING(SECRET_PASSWORD_WINDOWS SS_TAP(X_ENTER));
            } else {
                dprintf("Password combo ignored: unsupported host OS\n");
            }
            break;
        }

        default:
            break;
    }
}

/* 判定グループを初期化する。消費中・通常処理中のキー状態は保持する。 */
static void physical_combo_reset_group(void) {
    physical_event_count        = 0;
    physical_down_mask          = 0;
    physical_combo_active       = false;
    physical_bootloader_pending = false;
    physical_combo_candidate    = PHYS_ACTION_NONE;

    physical_group_started_at         = 0;
    physical_candidate_started_at     = 0;
    physical_password_hold_started_at = 0;
    physical_candidate_press_id_a     = 0;
    physical_candidate_press_id_b = 0;

    for (uint8_t i = 0; i < PHYS_BUTTON_COUNT; i++) {
        physical_current_press_id[i] = 0;
    }
}

/* 保留イベントを確定する。
   allow_combo=false はバッファあふれ時の安全なフォールバック。 */
static void physical_combo_finish(bool allow_combo) {
    if (!physical_combo_active) {
        return;
    }

    if (allow_combo && physical_bootloader_pending) {
        physical_combo_reset_group();
        reset_keyboard();
        return;
    }

    const enum physical_combo_actions action = allow_combo ? physical_combo_candidate : PHYS_ACTION_NONE;

    const uint16_t consumed_press_id_a = physical_candidate_press_id_a;
    const uint16_t consumed_press_id_b = physical_candidate_press_id_b;

    physical_replaying = true;

    for (uint8_t i = 0; i < physical_event_count; i++) {
        const physical_buffered_event_t *buffered = &physical_event_buffer[i];

        if (action != PHYS_ACTION_NONE && (buffered->press_id == consumed_press_id_a || buffered->press_id == consumed_press_id_b)) {
            continue;
        }

        action_exec(buffered->event);
    }

    physical_replaying = false;

    /*
     * この時点で押されたままのキーを分類する。
     * コンボ構成キーの解放は抑制し、それ以外は再生済みの押下を通常どおり解放する。
     */
    for (uint8_t i = 0; i < PHYS_BUTTON_COUNT; i++) {
        const uint8_t bit = PHYS_BIT(i);

        if ((physical_down_mask & bit) == 0) {
            continue;
        }

        const uint16_t press_id = physical_current_press_id[i];

        if (action != PHYS_ACTION_NONE && (press_id == consumed_press_id_a || press_id == consumed_press_id_b)) {
            physical_consumed_mask |= bit;
        } else {
            physical_passthrough_mask |= bit;
        }
    }

    physical_combo_reset_group();

    /* 通常イベントの再生後にコンボのショートカットを実行する。 */
    physical_combo_execute(action);
}

/* 判定時間が経過したグループを確定する。 */
static void physical_combo_task(void) {
    if (!physical_combo_active) {
        return;
    }

    if (physical_bootloader_pending) {
        physical_combo_finish(true);
        return;
    }

    if (physical_combo_candidate == PHYS_ACTION_PASSWORD) {
        const uint8_t password_mask = PHYS_BIT(SECRET_PASSWORD_BUTTON_A) | PHYS_BIT(SECRET_PASSWORD_BUTTON_B);

        /* どちらかを離す、または別のボタンも押された場合は送信せず通常入力として再生する。 */
        if (physical_down_mask != password_mask) {
            physical_combo_finish(false);
        } else if (timer_elapsed32(physical_password_hold_started_at) >= PHYSICAL_PASSWORD_HOLD_MS) {
            physical_combo_finish(true);
        }
        return;
    }

    if (physical_combo_candidate != PHYS_ACTION_NONE) {
        if (timer_elapsed32(physical_candidate_started_at) > PHYSICAL_COMBO_TERM_MS) {
            physical_combo_finish(true);
        }
        return;
    }

    /* コンボ不成立で全ボタンが離された場合は、待たずに通常イベントを再生する。 */
    if (physical_down_mask == 0 || timer_elapsed32(physical_group_started_at) > PHYSICAL_COMBO_TERM_MS) {
        physical_combo_finish(true);
    }
}

/* 物理位置ベースのイベント保留・コンボ判定。
   true を返したイベントは通常のQMK処理へ流さない。 */
static bool physical_combo_process_record(uint16_t keycode, keyrecord_t *record) {
    (void)keycode;

    /* エンコーダー等の非マトリクスイベントには row / col がない。 */
    if (!IS_KEYEVENT(record->event)) {
        return false;
    }

    const int8_t index = physical_button_from_position(record->event.key.row, record->event.key.col);

    if (index < 0) {
        return false;
    }

    const uint8_t bit     = PHYS_BIT(index);
    const bool    pressed = record->event.pressed;

    /* スクロール解除に使ったボタンは、解放イベントも通常処理へ流さない。 */
    if (physical_drag_scroll_exit_mask & bit) {
        if (!pressed) {
            physical_drag_scroll_exit_mask &= (uint8_t)~bit;
        }
        return true;
    }

    /*
     * 期限切れグループを先に確定する。
     * action_exec() によるイベント再生中は再入を避けるため実行しない。
     */
    if (!physical_replaying) {
        physical_combo_task();
    }

    /* 直前のグループ再生中に同じボタンが解除用として消費された場合も抑制する。 */
    if (physical_drag_scroll_exit_mask & bit) {
        if (!pressed) {
            physical_drag_scroll_exit_mask &= (uint8_t)~bit;
        }
        return true;
    }

    /* スクロールモード中の次のボタンクリックは、解除専用として消費する。 */
    if (is_drag_scroll && pressed) {
        drag_scroll_set_mode(false);
        physical_drag_scroll_exit_mask |= bit;

        /* イベント再生中なら、押下状態の分類対象からも除外する。 */
        if (physical_replaying) {
            physical_down_mask &= ~bit;
            physical_current_press_id[index] = 0;
        }
        return true;
    }

    /* action_exec() で再生中の通常イベントは、ここからQMKへ通す。 */
    if (physical_replaying) {
        return false;
    }

    /* コンボに消費されたキーは、物理的に離されるまで抑制する。 */
    if (physical_consumed_mask & bit) {
        if (!pressed) {
            physical_consumed_mask &= ~bit;
        }
        return true;
    }

    /* 通常イベントとして再生済みのキーは、解放イベントだけQMKへ通す。 */
    if (physical_passthrough_mask & bit) {
        if (!pressed) {
            physical_passthrough_mask &= ~bit;
        }
        return false;
    }

    if (pressed) {
        /* 同じキーの重複した押下イベントは無視する。 */
        if (physical_current_press_id[index] != 0) {
            return true;
        }

        if (!physical_combo_active) {
            physical_combo_active     = true;
            physical_group_started_at = timer_read32();
        }

        const uint16_t press_id = physical_allocate_press_id();

        if (!physical_buffer_event(record->event, press_id)) {
            dprintf("Physical combo event buffer full; replaying pending events\n");
            physical_combo_finish(false);

            /* 今回のイベントは通常のQMK処理へ流す。 */
            return false;
        }

        physical_current_press_id[index] = press_id;
        physical_pressed_at[index]       = timer_read32();
        physical_down_mask |= bit;

        physical_combo_detect();

    } else {
        const uint16_t press_id = physical_current_press_id[index];

        /* 対応する保留中の押下がなければ通常処理へ流す。 */
        if (press_id == 0) {
            return false;
        }

        if (!physical_buffer_event(record->event, press_id)) {
            dprintf("Physical combo event buffer full; replaying pending events\n");
            physical_combo_finish(false);

            /*
             * バッファ内の押下は再生済み。
             * この解放イベントを通常処理へ通すため、passthrough状態を解除する。
             */
            physical_passthrough_mask &= ~bit;
            return false;
        }

        physical_current_press_id[index] = 0;
        physical_down_mask &= (uint8_t)~bit;
    }

    /* 押下・解放後の状態で再判定し、パスワード長押しのキャンセルを即時反映する。 */
    physical_combo_task();

    return true;
}

/* ========================================================================= */
/* スクロール処理                                                            */
/* ========================================================================= */

static inline bool wheel_outside_deadzone(int16_t distance) {
    const int16_t limit = TMAG5273_WHEEL_DEADZONE - WHEEL_DEADZONE_MARGIN;
    return distance > limit || distance < -limit;
}

static inline void wheel_clear_accumulators(wheel_t *w) {
    w->lowres_tick = 0;
    w->highres_rem = 0;
}

/* 角度を読み取り、変化量を返す。デッドゾーン外かどうかは *outside に入る。
   一定時間動きがなければ、デッドゾーン中心を現在位置へ移す (誤スクロール防止)。

   読み取りに失敗したサイクルは、そのセンサーだけスクロールなし (0, outside = false) とする。
   失敗後に最初に成功した読み取りは基準位置の再設定にのみ使い、スクロールは出さない
   (失敗前後の角度差による突然のスクロールを防ぐ)。左右のセンサーは独立して扱う。 */
static int16_t wheel_poll(wheel_t *w, uint32_t elapsed_ms, bool *outside) {
    uint16_t raw;

    /* 初期化に失敗したセンサー、または再試行間隔の待機中は何もしない。 */
    if (!w->configured || (!w->valid && timer_elapsed32(w->retry_timer) < WHEEL_RETRY_INTERVAL_MS)) {
        *outside = false;
        return 0;
    }

    if (!tmag5273_read_angle(w->addr, &raw)) {
        if (w->valid) {
            dprintf("Wheel 0x%02X: angle read failed\n", w->addr);
        }
        w->valid       = false;
        w->retry_timer = timer_read32();
        wheel_clear_accumulators(w);
        *outside = false;
        return 0;
    }

    if (!w->valid) {
        /* 初回、または失敗からの復帰。ここで基準を取り直す。 */
        wheel_resync(w, raw);
        dprintf("Wheel 0x%02X: angle read OK, resynced to %u\n", w->addr, (unsigned)raw);
        *outside = false;
        return 0;
    }

    *outside = wheel_outside_deadzone(calculate_deadzone_distance(raw, &w->deadzone_center));

    const int16_t delta = calculate_wheel_delta(raw, w->position);
    w->position         = raw;

    if (abs(delta) > WHEEL_MOVE_THRESHOLD) {
        w->idle_ms      = 0;
        w->idle_handled = false;
    } else if (!w->idle_handled) {
        w->idle_ms += elapsed_ms;
        if (w->idle_ms >= TMAG5273_DEADZONE_PROTECTOR_TIMEOUT) {
            w->deadzone_center = w->position;
            w->idle_handled    = true; /* 動くまでは1回だけ移動する */
            dprintf("Wheel 0x%02X idle, deadzone moved to: %u\n", w->addr, (unsigned)w->deadzone_center);
        }
    }

    return delta;
}

/* 変化量をスクロール量に変換する。
   sign: 回転方向の向き (+1 / -1)。戻り値の正負は mouse_report の v/h と同じ向き。
   余りは次回に持ち越し、デッドゾーン内では積算をクリアする。 */
static int16_t wheel_scroll(wheel_t *w, int16_t delta, int8_t sign, bool outside, bool hires, int32_t speed_div) {
    if (!outside) {
        wheel_clear_accumulators(w);
        return 0;
    }

    const int32_t signed_delta = (int32_t)sign * delta;

    if (hires) {
        const int32_t total = w->highres_rem + signed_delta;
        int32_t       ticks = total / speed_div;

        if (ticks > WHEEL_REPORT_MAX || ticks < WHEEL_REPORT_MIN) {
            /* センサーのグリッチ等で巨大な値が出た場合は、頭打ちにして余りを捨てる。 */
            ticks          = (ticks > 0) ? WHEEL_REPORT_MAX : WHEEL_REPORT_MIN;
            w->highres_rem = 0;
        } else {
            w->highres_rem = total % speed_div;
        }
        return (int16_t)ticks;
    }

    w->lowres_tick += signed_delta;
    if (w->lowres_tick >= TMAG5273_LOWRES_TICK_SIZE) {
        w->lowres_tick -= TMAG5273_LOWRES_TICK_SIZE;
        return 1;
    }
    if (w->lowres_tick <= -TMAG5273_LOWRES_TICK_SIZE) {
        w->lowres_tick += TMAG5273_LOWRES_TICK_SIZE;
        return -1;
    }
    return 0;
}

/* Ploopy標準処理の浮動小数点積算へ渡す前に、macOS/iOSの倍率を適用する。 */
void pointing_device_task_pre_drag_scroll_user(float *movement_x, float *movement_y) {
    if (host_is_apple(detected_host_os())) {
        *movement_x *= PLOOPY_DRAGSCROLL_MAC_SCALE_H;
        *movement_y *= PLOOPY_DRAGSCROLL_MAC_SCALE_V;
    }
}

report_mouse_t pointing_device_task_user(report_mouse_t mouse_report) {
    /* ジェスチャー待機中はボール移動を蓄積し、閾値に達したら方向を確定する。 */
    if (gesture_armed) {
        gesture_start_position_x += mouse_report.x;
        gesture_start_position_y += mouse_report.y;

        /* ジェスチャー操作中のボール移動はカーソル・スクロールとして送信しない。 */
        mouse_report.x = 0;
        mouse_report.y = 0;
        mouse_report.v = 0;
        mouse_report.h = 0;

        const float gesture_x        = (float)gesture_start_position_x;
        const float gesture_y        = (float)gesture_start_position_y;
        const float gesture_distance = sqrtf((gesture_x * gesture_x) + (gesture_y * gesture_y));

        if (gesture_distance >= POINTING_DEVICE_GESTURES_THRESHOLD) {
            const float   radians         = atan2f(gesture_y, gesture_x);
            const float   degrees         = 180.0f * radians / M_PI;
            const int16_t angle           = (int16_t)degrees;
            const uint8_t direction_count = 8;
            const uint8_t direction       = ((angle + 360 + 360 / direction_count / 2) % 360 / (360 / direction_count)) % direction_count;

            /* 方向を一度だけ実行し、ボールの慣性が収まるまでカーソル抑制を継続する。 */
            gesture_armed             = false;
            gesture_start_position_x  = 0;
            gesture_start_position_y  = 0;
            gesture_tail_suppressing  = true;
            gesture_last_motion_timer = timer_read32();
            pointing_device_gestures_trigger(direction);
        }
    }

    /* ジェスチャー成立直後のボールの慣性移動を抑制する。
       指定時間、一定以上の移動がなければ通常のカーソル操作に戻す。
       縦・横のノブスクロールは独立したセンサーなので、ここでは抑制しない。 */
    if (gesture_tail_suppressing) {
        if (mouse_report.x > GESTURE_TAIL_MOTION_THRESHOLD || mouse_report.x < -GESTURE_TAIL_MOTION_THRESHOLD || mouse_report.y > GESTURE_TAIL_MOTION_THRESHOLD || mouse_report.y < -GESTURE_TAIL_MOTION_THRESHOLD) {
            gesture_last_motion_timer = timer_read32();
        }

        mouse_report.x = 0;
        mouse_report.y = 0;

        if (timer_elapsed32(gesture_last_motion_timer) >= GESTURE_TAIL_IDLE_MS) {
            gesture_tail_suppressing = false;
        }
    }
    /* 読み取りを間引く。 */
    const uint32_t elapsed_ms = timer_elapsed32(last_scroll_time);
    if (elapsed_ms <= WHEEL_READ_INTERVAL_MS) {
        return mouse_report;
    }
    last_scroll_time = timer_read32();

    const bool hires = host_uses_hires_scroll(detected_host_os());

    bool          left_outside, right_outside;
    const int16_t left_delta  = wheel_poll(&left_wheel, elapsed_ms, &left_outside);
    const int16_t right_delta = wheel_poll(&right_wheel, elapsed_ms, &right_outside);

    /* 左ホイール: 縦スクロール (向きは反転)。右ホイール: 横スクロール。 */
    const int16_t v = wheel_scroll(&left_wheel, left_delta, -1, left_outside, hires, TMAG5273_VERTICAL_WHEEL_SPEED_DIV);
    const int16_t h = wheel_scroll(&right_wheel, right_delta, +1, right_outside, hires, TMAG5273_HORIZONAL_WHEEL_SPEED_DIV);

    /* ノブ押下中はスクロールを出さず、積算もクリアする。 */
    if (matrix_is_on(KNOB_ROW, LEFT_KNOB_COL)) {
        mouse_report.v = 0;
        wheel_clear_accumulators(&left_wheel);
    } else if (v != 0) {
        mouse_report.v = v;
    }

    if (matrix_is_on(KNOB_ROW, RIGHT_KNOB_COL)) {
        mouse_report.h = 0;
        wheel_clear_accumulators(&right_wheel);
    } else if (h != 0) {
        mouse_report.h = h;
    }

    return mouse_report;
}

/* ========================================================================= */
/* 起動時のOS表示LED                                                         */
/* ========================================================================= */

static void startup_led_layers_off(void) {
    rgblight_set_layer_state(MAC_LAYER_COLOUR, false);
    rgblight_set_layer_state(WINDOWS_LAYER_COLOUR, false);
    rgblight_set_layer_state(OTHER_LAYER_COLOUR, false);
}

/* OS検出が確定したら、そのOSに応じた色を1秒だけ点灯する。 */
bool process_detected_host_os_user(os_variant_t detected_os) {
    /* 検出が安定するまで待つ (保険タイマーは post_init で動いている)。 */
    if (detected_os == OS_UNSURE) {
        return true;
    }

    /* 消灯済みでも再点灯できるようにする (KVM切替などでの再検出対策)。 */
    rgblight_enable_noeeprom();
    startup_led_layers_off();

    switch (detected_os) {
        case OS_MACOS:
        case OS_IOS:
            rgblight_set_layer_state(MAC_LAYER_COLOUR, true);
            break;

        case OS_WINDOWS:
            rgblight_set_layer_state(WINDOWS_LAYER_COLOUR, true);
            break;

        default:
            rgblight_set_layer_state(OTHER_LAYER_COLOUR, true);
            break;
    }

    startup_led_timer   = timer_read32();
    startup_led_timeout = STARTUP_LED_ON_MS;
    startup_led_active  = true;

    return true;
}

/* 時間が経ったらLEDを消す。 */
void housekeeping_task_user(void) {
    physical_combo_task();

    if (startup_led_active && timer_elapsed32(startup_led_timer) >= startup_led_timeout) {
        startup_led_layers_off();
        rgblight_disable_noeeprom();
        startup_led_active = false;
    }
}