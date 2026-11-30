/*
 * Copyright (c) 2026
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/devicetree.h>
#include <zephyr/logging/log.h>

#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define BATTERY_RGB_NODE DT_NODELABEL(battery_rgb)
#define UPDATE_PERIOD_MS 500
#define MAX_LEDS 8

BUILD_ASSERT(DT_PROP(BATTERY_RGB_NODE, chain_length) <= MAX_LEDS,
             "battery_rgb supports at most 8 pixels");

/* Battery level per peripheral (0-100). Updated by the battery-state event. */
static uint8_t battery_levels[ZMK_SPLIT_BLE_PERIPHERAL_COUNT];
static bool battery_reported[ZMK_SPLIT_BLE_PERIPHERAL_COUNT];

static int battery_rgb_battery_cb(const zmk_event_t *eh) {
    const struct zmk_peripheral_battery_state_changed *ev =
        as_zmk_peripheral_battery_state_changed(eh);
    if (ev && ev->source < ZMK_SPLIT_BLE_PERIPHERAL_COUNT) {
        battery_levels[ev->source] = ev->state_of_charge;
        battery_reported[ev->source] = true;
    }
    return 0;
}

ZMK_LISTENER(battery_rgb_battery, battery_rgb_battery_cb);
ZMK_SUBSCRIPTION(battery_rgb_battery, zmk_peripheral_battery_state_changed);

/* Three coarse buckets; no gradients, this is just an indicator. */
static struct led_rgb color_for_level(uint8_t level) {
    if (level < 20) {
        return (struct led_rgb){.r = 255};
    }
    if (level < 50) {
        return (struct led_rgb){.r = 255, .g = 128};
    }
    return (struct led_rgb){.g = 255};
}

static bool any_reported(void) {
    for (int i = 0; i < ZMK_SPLIT_BLE_PERIPHERAL_COUNT; i++) {
        if (battery_reported[i]) {
            return true;
        }
    }
    return false;
}

static uint8_t min_battery_level(void) {
    uint8_t min = 100;
    for (int i = 0; i < ZMK_SPLIT_BLE_PERIPHERAL_COUNT; i++) {
        if (battery_reported[i] && battery_levels[i] < min) {
            min = battery_levels[i];
        }
    }
    return min;
}

static void battery_rgb_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);

    const struct device *led = DEVICE_DT_GET(BATTERY_RGB_NODE);
    if (!device_is_ready(led)) {
        LOG_ERR("battery_rgb device is not ready");
        return;
    }

    const uint8_t chain = DT_PROP(BATTERY_RGB_NODE, chain_length);
    struct led_rgb pixels[MAX_LEDS];
    int errors = 0;

    while (true) {
        memset(pixels, 0, sizeof(pixels));

        if (any_reported()) {
            uint8_t level = min_battery_level();
            struct led_rgb color = color_for_level(level);
            uint8_t lit = (uint8_t)((level * chain + 99) / 100);

            if (lit == 0 && level > 0) {
                lit = 1;
            }

            for (uint8_t i = 0; i < chain && i < lit; i++) {
                pixels[i] = color;
            }
        }

        int err = led_strip_update_rgb(led, pixels, chain);
        if (err != 0 && errors++ < 3) {
            LOG_ERR("led_strip_update_rgb failed: %d", err);
        }

        k_sleep(K_MSEC(UPDATE_PERIOD_MS));
    }
}

K_THREAD_DEFINE(battery_rgb_tid, 1024, battery_rgb_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
