/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: MIT
 *
 * Dongle-side battery / output indicator.
 *
 * With a 3-pixel WS2812 chain:
 *   pixel 0 -> left half battery (red/orange/green, blinks below 20%)
 *   pixel 1 -> right half battery (same rules)
 *   pixel 2 -> output status (green USB, blue BLE connected, red otherwise)
 *
 * 2 pixels: left/right battery only. 1 pixel: the lower of the two halves.
 * Rendering is event driven; the only timer is the low-battery blink.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>

#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/usb.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define BATTERY_RGB_NODE DT_NODELABEL(battery_rgb)
#define MAX_LEDS 8

BUILD_ASSERT(DT_PROP(BATTERY_RGB_NODE, chain_length) <= MAX_LEDS,
             "battery_rgb supports at most 8 pixels");

#define BLINK_PERIOD_MS 500
#define LOW_THRESHOLD 20

static uint8_t battery_levels[ZMK_SPLIT_BLE_PERIPHERAL_COUNT];
static bool battery_reported[ZMK_SPLIT_BLE_PERIPHERAL_COUNT];

static struct k_work_delayable render_work;
static bool blink_phase = true;
static uint8_t breath_level = 8;
static int8_t breath_dir = 1;

static struct led_rgb scaled(struct led_rgb c) {
    c.r = (uint8_t)((uint16_t)c.r * CONFIG_ZMK_BATTERY_RGB_BRIGHTNESS / 255);
    c.g = (uint8_t)((uint16_t)c.g * CONFIG_ZMK_BATTERY_RGB_BRIGHTNESS / 255);
    c.b = (uint8_t)((uint16_t)c.b * CONFIG_ZMK_BATTERY_RGB_BRIGHTNESS / 255);
    return c;
}

static struct led_rgb color_for_level(uint8_t level) {
    if (level < LOW_THRESHOLD) {
        return scaled((struct led_rgb){.r = 255});
    }
    if (level < 50) {
        return scaled((struct led_rgb){.r = 255, .g = 128});
    }
    return scaled((struct led_rgb){.g = 255});
}

static struct led_rgb status_color(void) {
    struct zmk_endpoint_instance ep = zmk_endpoint_get_selected();

    if (ep.transport == ZMK_TRANSPORT_USB && zmk_usb_is_powered()) {
        return scaled((struct led_rgb){.g = 255});
    }
    if (ep.transport == ZMK_TRANSPORT_BLE && zmk_ble_active_profile_is_connected()) {
        return scaled((struct led_rgb){.b = 255});
    }
    return scaled((struct led_rgb){.r = 255});
}

static bool source_level(int index, uint8_t *level) {
    if (index < 0 || index >= ZMK_SPLIT_BLE_PERIPHERAL_COUNT || !battery_reported[index]) {
        return false;
    }
    *level = battery_levels[index];
    return true;
}

static bool any_reported(void) {
    for (int i = 0; i < ZMK_SPLIT_BLE_PERIPHERAL_COUNT; i++) {
        if (battery_reported[i]) {
            return true;
        }
    }
    return false;
}

static uint8_t min_reported_level(void) {
    uint8_t min = 100;

    for (int i = 0; i < ZMK_SPLIT_BLE_PERIPHERAL_COUNT; i++) {
        if (battery_reported[i] && battery_levels[i] < min) {
            min = battery_levels[i];
        }
    }
    return min;
}

static bool battery_pixel(struct led_rgb *pixel, int source) {
    uint8_t level;

    if (!source_level(source, &level)) {
        /* Unknown / no report yet: yellow, breathing. */
        *pixel = (struct led_rgb){.r = breath_level, .g = breath_level};
        return false;
    }

    if (level < LOW_THRESHOLD && !blink_phase) {
        *pixel = (struct led_rgb){0};
    } else {
        *pixel = color_for_level(level);
    }

    return level < LOW_THRESHOLD;
}

static void render_work_cb(struct k_work *work) {
    ARG_UNUSED(work);

    const struct device *led = DEVICE_DT_GET(BATTERY_RGB_NODE);
    const uint8_t chain = DT_PROP(BATTERY_RGB_NODE, chain_length);
    struct led_rgb pixels[MAX_LEDS] = {0};
    bool blink = false;
    bool breathe = false;

    if (!device_is_ready(led)) {
        LOG_ERR("battery_rgb device is not ready");
        return;
    }

#if IS_ENABLED(CONFIG_ZMK_BATTERY_RGB_DEMO)
    {
        static const uint8_t demo_levels[] = {100, 40, 10};
        uint8_t idx = (uint8_t)((k_uptime_get_32() / 4000) % 3);
        uint8_t level = demo_levels[idx];

        pixels[0] = level < LOW_THRESHOLD && !blink_phase ? (struct led_rgb){0}
                                                         : color_for_level(level);
        blink = level < LOW_THRESHOLD;
        k_work_reschedule(&render_work, K_MSEC(BLINK_PERIOD_MS));
    }
#else
    if (chain >= 3) {
        blink |= battery_pixel(&pixels[0], CONFIG_ZMK_BATTERY_RGB_LEFT_SOURCE);
        blink |= battery_pixel(&pixels[1], CONFIG_ZMK_BATTERY_RGB_RIGHT_SOURCE);
        pixels[2] = status_color();
    } else if (chain == 2) {
        blink |= battery_pixel(&pixels[0], CONFIG_ZMK_BATTERY_RGB_LEFT_SOURCE);
        blink |= battery_pixel(&pixels[1], CONFIG_ZMK_BATTERY_RGB_RIGHT_SOURCE);
    } else if (any_reported()) {
        uint8_t level = min_reported_level();
        pixels[0] = level < LOW_THRESHOLD && !blink_phase ? (struct led_rgb){0}
                                                         : color_for_level(level);
        blink = level < LOW_THRESHOLD;
    } else {
        pixels[0] = (struct led_rgb){.r = breath_level, .g = breath_level};
        breathe = true;
    }
#endif

    int err = led_strip_update_rgb(led, pixels, chain);
    if (err != 0) {
        LOG_ERR("led_strip_update_rgb failed: %d", err);
    } else {
        LOG_INF("render: chain=%u p0=%u/%u/%u p1=%u/%u/%u err=%d", chain,
                pixels[0].r, pixels[0].g, pixels[0].b, chain > 1 ? pixels[1].r : 0,
                chain > 1 ? pixels[1].g : 0, chain > 1 ? pixels[1].b : 0, err);
    }

    if (blink) {
        blink_phase = !blink_phase;
        k_work_reschedule(&render_work, K_MSEC(BLINK_PERIOD_MS));
    } else if (breathe) {
        if (breath_dir > 0 && breath_level >= 88) {
            breath_dir = -1;
        } else if (breath_dir < 0 && breath_level <= 6) {
            breath_dir = 1;
        }
        breath_level = (uint8_t)((int)breath_level + breath_dir * 4);
        k_work_reschedule(&render_work, K_MSEC(40));
    } else {
        blink_phase = true;
    }
}

static void schedule_render(void) {
    k_work_reschedule(&render_work, K_NO_WAIT);
}

static int battery_rgb_battery_cb(const zmk_event_t *eh) {
    const struct zmk_peripheral_battery_state_changed *ev =
        as_zmk_peripheral_battery_state_changed(eh);

    if (ev && ev->source < ZMK_SPLIT_BLE_PERIPHERAL_COUNT) {
        battery_levels[ev->source] = ev->state_of_charge;
        battery_reported[ev->source] = true;
        schedule_render();
    }
    return 0;
}

static int battery_rgb_endpoint_cb(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    schedule_render();
    return 0;
}

ZMK_LISTENER(battery_rgb_battery, battery_rgb_battery_cb);
ZMK_SUBSCRIPTION(battery_rgb_battery, zmk_peripheral_battery_state_changed);

ZMK_LISTENER(battery_rgb_endpoint, battery_rgb_endpoint_cb);
ZMK_SUBSCRIPTION(battery_rgb_endpoint, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(battery_rgb_endpoint, zmk_usb_conn_state_changed);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_RGB_SELFTEST)
static uint8_t selftest_left;
static void selftest_work_cb(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(selftest_work, selftest_work_cb);

static void selftest_write_green(void) {
    const struct device *led = DEVICE_DT_GET(BATTERY_RGB_NODE);
    const uint8_t chain = DT_PROP(BATTERY_RGB_NODE, chain_length);
    struct led_rgb px[MAX_LEDS] = {0};

    if (!device_is_ready(led)) {
        return;
    }

    struct led_rgb on = (struct led_rgb){.r = 255};
    for (uint8_t i = 0; i < chain; i++) {
        px[i] = on;
    }
    LOG_INF("selftest: green err=%d", led_strip_update_rgb(led, px, chain));
}

static void selftest_work_cb(struct k_work *work) {
    ARG_UNUSED(work);

    /* Hold bright red forever so the hardware path is unambiguous. */
    selftest_write_green();
    k_work_reschedule(&selftest_work, K_SECONDS(1));
}
#endif

#if IS_ENABLED(CONFIG_ZMK_BATTERY_RGB_SWEEP)
static void sweep_pin(const struct device *dev, struct led_rgb color) {
    struct led_rgb px[MAX_LEDS] = {0};
    uint8_t chain = 3;

    if (!device_is_ready(dev)) {
        LOG_ERR("sweep: device not ready");
        return;
    }
    for (uint8_t i = 0; i < chain; i++) {
        px[i] = color;
    }
    LOG_INF("sweep: write err=%d", led_strip_update_rgb(dev, px, chain));
}

static int battery_rgb_sweep_init(void) {
    /* magenta = P0.06 (red is the LEDs' idle state, so use a distinct hue) */
    sweep_pin(DEVICE_DT_GET(DT_NODELABEL(battery_rgb_a)), (struct led_rgb){.r = 255, .b = 255});
    sweep_pin(DEVICE_DT_GET(DT_NODELABEL(battery_rgb_b)), (struct led_rgb){.g = 255});
    sweep_pin(DEVICE_DT_GET(DT_NODELABEL(battery_rgb_c)), (struct led_rgb){.b = 255});
    return 0;
}

SYS_INIT(battery_rgb_sweep_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
#endif

static int battery_rgb_init(void) {
#if IS_ENABLED(CONFIG_ZMK_BATTERY_RGB_SWEEP)
    /* Pin-finder mode: leave the sweep colours untouched. */
    return 0;
#endif
    k_work_init_delayable(&render_work, render_work_cb);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_RGB_SELFTEST)
    selftest_left = 12;
    k_work_reschedule(&selftest_work, K_SECONDS(2));
#else
    schedule_render();
#endif
    return 0;
}

SYS_INIT(battery_rgb_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
