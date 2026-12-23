//
// Created by wolfboy on 2/16/2026.
//

#include <stdio.h>

#include "governor.h"
#include "kernel_config.h"
#include "scheduler.h"
#include "scheduler_internal.h"
#include "hardware/clocks.h"
#include "hardware/timer.h"
#include "hardware/uart.h"

const uint32_t governor_frequencies[] = GOVERNOR_FREQUENCIES;
const enum vreg_voltage governor_voltages[] = GOVERNOR_VOLTAGES;

uint8_t current_power_mode = GOVERNOR_BALANCED;
uint8_t target_utilization = GOVERNOR_TARGET_BALANCED;

uint32_t current_freq = GOVERNOR_DEFAULT_FREQ;

void governor_set_mode(uint8_t power_mode) {
    current_power_mode = power_mode;

    switch (power_mode) {
    case (GOVERNOR_PERFORMANCE):
        target_utilization = GOVERNOR_TARGET_PERFORMANCE;
        break;
    case (GOVERNOR_BALANCED):
        target_utilization = GOVERNOR_TARGET_BALANCED;
        break;
    case (GOVERNOR_POWER_SAVE):
        target_utilization = GOVERNOR_TARGET_POWER_SAVE;
        break;
    default:
        target_utilization = GOVERNOR_TARGET_BALANCED;
        break;
    }
}

uint8_t governor_get_mode() {
    return current_power_mode;
}

static void update_peripherals(uint32_t peri_clock_freq) {
    // recalculate uart baud
    if (uart_is_enabled(uart0)) {
        uint32_t baud_ibrd = uart_get_hw(uart0)->ibrd;
        uint32_t baud_fbrd = uart_get_hw(uart0)->fbrd;
        // See datasheet
        uint32_t baud = (4 * peri_clock_freq) / (64 * baud_ibrd + baud_fbrd);
        uart_tx_wait_blocking(uart0);
        uart_set_baudrate(uart0, baud);
    }

    if (uart_is_enabled(uart1)) {
        uint32_t baud_ibrd = uart_get_hw(uart1)->ibrd;
        uint32_t baud_fbrd = uart_get_hw(uart1)->fbrd;
        // See datasheet
        uint32_t baud = (4 * peri_clock_freq) / (64 * baud_ibrd + baud_fbrd);
        uart_tx_wait_blocking(uart1);
        uart_set_baudrate(uart1, baud);
    }
}

void governor_init() {
    KERNEL_DEBUG("Initializing governor...");
    current_power_mode = GOVERNOR_BALANCED;
    target_utilization = GOVERNOR_TARGET_BALANCED;
    current_freq = GOVERNOR_DEFAULT_FREQ;

    uint32_t peri_clock_freq = clock_get_hz(clk_peri);

    if (set_sys_clock_khz(governor_frequencies[current_freq], false)) {
        busy_wait_us(100);

        // When `set_sys_clock_khz` is run, it will move peripherals to the USB clock.
        // This is *very* good, but we need to re-calculate clock dividers
        // for peripherals

        update_peripherals(peri_clock_freq);
    }
}

void governor_update() {
    uint32_t new_freq = current_freq;

    uint8_t core_usage = 0;
    for (uint8_t c = 0; c < CORE_COUNT; c++) {
        core_usage += get_core_usage(c);
    }
    core_usage /= CORE_COUNT;

    if (core_usage > target_utilization + GOVERNOR_TARGET_TOLERANCE) {
        if (new_freq < GOVERNOR_MAX_FREQ) {
            new_freq++;
        }
    }
    else if (core_usage < target_utilization - GOVERNOR_TARGET_TOLERANCE) {
        if (new_freq > 0) {
            new_freq--;
        }
    }

    if (new_freq != current_freq) {
        enum vreg_voltage target_voltage = governor_voltages[new_freq];
        enum vreg_voltage current_voltage = governor_voltages[current_freq];

        // increase voltage before increasing frequency
        if (new_freq > current_freq) {
            vreg_set_voltage(target_voltage);
            busy_wait_us(100); // let voltage stabilize
        }

        if (!set_sys_clock_khz(governor_frequencies[new_freq], false)) {
            // failed to change clock speed
            // reset voltage
            vreg_set_voltage(current_voltage);
            busy_wait_us(10); // let voltage stabilize
            return;
        }

        // decrease voltage after decreasing frequency
        if (new_freq < current_freq) {
            busy_wait_us(10); // let clock stabilize
            vreg_set_voltage(target_voltage);
        }

        current_freq = new_freq;

        refresh_systick_all_cores();
    }
}