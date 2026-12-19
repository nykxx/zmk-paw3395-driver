/* PAW3395用のZephyr入力ドライバー。nazo6/rktk（MIT）を改変。
 * Copyright (c) 2024 nazo6. Realballへの移植は2026年。
 * SPIのタイミングと初期化手順の出典: README.md
 * SPDX-License-Identifier: MIT */
#define DT_DRV_COMPAT pixart_paw3395
#include "paw3395_init.h"
#include <errno.h>
#include <paw3395/paw3395.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/atomic.h>
LOG_MODULE_REGISTER(paw3395, LOG_LEVEL_INF);
#define NODE DT_DRV_INST(0)
#define SWITCHED_POWER DT_NODE_HAS_PROP(NODE, power_gpios)
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
             "The PAW3395 driver supports one sensor per firmware image");
BUILD_ASSERT(!SWITCHED_POWER || IS_ENABLED(CONFIG_PM_DEVICE),
             "PAW3395 switched power needs CONFIG_PM_DEVICE");
BUILD_ASSERT(!SWITCHED_POWER || DT_PROP_LEN_OR(NODE, off_gpios, 0) == 3,
             "PAW3395 switched power needs SCLK, MOSI and MISO in off-gpios");
BUILD_ASSERT(!DT_NODE_HAS_PROP(DT_BUS(NODE), cs_gpios),
             "PAW3395 needs a dedicated bus without bus-level CS");
BUILD_ASSERT(CONFIG_NUM_PREEMPT_PRIORITIES > 0, "PAW3395 needs a preemptible thread");
BUILD_ASSERT(CONFIG_PAW3395_CPI % PAW3395_CPI_STEP == 0);

static atomic_t requested_cpi = ATOMIC_INIT(CONFIG_PAW3395_CPI);
static uint16_t applied_cpi;
static K_SEM_DEFINE(motion_sem, 0, 1);
static const struct device *sensor_device;
static const struct device *bus = DEVICE_DT_GET(DT_BUS(NODE));
/* CSを手動で制御し、アドレス送信、tSRAD、データ読み取りを1回の通信にまとめる。
 * このSPIバスはドライバーが専有し、転送はモーションスレッドだけが行う。 */
static const struct spi_config spi_cfg = {
    .frequency = DT_PROP(NODE, spi_max_frequency),
    .operation = SPI_WORD_SET(8) | SPI_MODE_CPOL | SPI_MODE_CPHA | SPI_TRANSFER_MSB,
    .slave = DT_REG_ADDR(NODE),
};
static const struct gpio_dt_spec cs = GPIO_DT_SPEC_GET(NODE, cs_gpios);
static const struct gpio_dt_spec motion = GPIO_DT_SPEC_GET(NODE, motion_gpios);
#if SWITCHED_POWER
static const struct gpio_dt_spec power = GPIO_DT_SPEC_GET(NODE, power_gpios);
#define OFF_GPIO(node, prop, idx) GPIO_DT_SPEC_GET_BY_IDX(node, prop, idx),
static const struct gpio_dt_spec off_pins[] = {DT_FOREACH_PROP_ELEM(NODE, off_gpios, OFF_GPIO)};
#endif
static struct gpio_callback motion_cb;
static int select_sensor(void) {
    int ret = gpio_pin_set_dt(&cs, 1);
    k_busy_wait(1);
    return ret;
}
static void deselect_sensor(unsigned delay) {
    k_busy_wait(1);
    gpio_pin_set_dt(&cs, 0);
    k_busy_wait(delay);
}
static int write_reg(uint8_t reg, uint8_t value) {
    int ret = select_sensor();
    if (ret)
        return ret;
    uint8_t bytes[] = {reg | 0x80, value};
    struct spi_buf buf = {.buf = bytes, .len = sizeof(bytes)};
    struct spi_buf_set set = {.buffers = &buf, .count = 1};
    ret = spi_write(bus, &spi_cfg, &set);
    deselect_sensor(5);
    return ret;
}
static int read_data(uint8_t reg, uint8_t *bytes, size_t length) {
    int ret = select_sensor();
    if (ret)
        return ret;
    reg &= 0x7f;
    struct spi_buf tx = {.buf = &reg, .len = 1}, rx = {.buf = bytes, .len = length};
    struct spi_buf_set txs = {.buffers = &tx, .count = 1}, rxs = {.buffers = &rx, .count = 1};
    ret = spi_write(bus, &spi_cfg, &txs);
    k_busy_wait(2);
    if (!ret)
        ret = spi_read(bus, &spi_cfg, &rxs);
    deselect_sensor(2);
    return ret;
}
static int sequence(const uint8_t (*pairs)[2], size_t count) {
    for (size_t i = 0; i < count; i++) {
        int ret = write_reg(pairs[i][0], pairs[i][1]);
        if (ret)
            return ret;
    }
    return 0;
}
#define SEQUENCE(s) sequence(s, ARRAY_SIZE(s))
static int apply_cpi(void) {
    uint16_t cpi = atomic_get(&requested_cpi);
    if (cpi == applied_cpi)
        return 0;
    uint16_t resolution = cpi / PAW3395_CPI_STEP - 1;
    int ret = write_reg(0x48, resolution & 0xff);
    if (!ret)
        ret = write_reg(0x49, resolution >> 8);
    if (!ret)
        ret = write_reg(0x4a, resolution & 0xff);
    if (!ret)
        ret = write_reg(0x4b, resolution >> 8);
    if (!ret)
        ret = write_reg(0x47, 1);
    applied_cpi = ret ? 0 : cpi;
    return ret;
}
static int sensor_init(void) {
    int ret = write_reg(0x3a, 0x5a);
    if (ret)
        return ret;
    k_msleep(5);
    if ((ret = SEQUENCE(power_up_1)))
        return ret;
    uint8_t status = 0, value = 0, pid = 0, inv = 0;
    for (unsigned i = 0; i < 60; i++) {
        k_msleep(1);
        if ((ret = read_data(0x6c, &status, 1)))
            return ret;
        if (status == 0x80)
            break;
    }
    if (status != 0x80 && (ret = SEQUENCE(power_up_2)))
        return ret;
    if ((ret = SEQUENCE(power_up_3)))
        return ret;
    for (uint8_t r = 2; r <= 6; r++)
        if ((ret = read_data(r, &value, 1)))
            return ret;
    if ((ret = read_data(0, &pid, 1)) || (ret = read_data(0x5f, &inv, 1)))
        return ret;
    if (pid != 0x51 || inv != 0xae)
        return -ENODEV;
    k_busy_wait(100);
    if ((ret = SEQUENCE(high_performance)))
        return ret;
    if (IS_ENABLED(CONFIG_PAW3395_LOW_POWER)) {
        /* rktkのLP_MODEとHP_MODEの違いは、バンク5のこの2レジスタとビット0。 */
        const uint8_t lp[][2] = {{0x7f, 5}, {0x61, 0x3b}, {0x6e, 0x1f}, {0x7f, 0}};
        if ((ret = sequence(lp, ARRAY_SIZE(lp))))
            return ret;
        if ((ret = read_data(0x40, &value, 1)) || (ret = write_reg(0x40, value | 1)))
            return ret;
    }
    if ((ret = write_reg(0x7f, 0x0c)))
        return ret;
    if ((ret = read_data(0x4e, &value, 1)))
        return ret;
    if ((ret = write_reg(0x4e, value & ~2)) || (ret = write_reg(0x7f, 0)))
        return ret;
    applied_cpi = 0;
    return apply_cpi();
}
static void stop_sensor(void) {
    gpio_pin_interrupt_configure_dt(&motion, GPIO_INT_DISABLE);
    gpio_remove_callback(motion.port, &motion_cb);
#if SWITCHED_POWER
    /* GPIOの方向を変える前にバスを停止する。SPIMはPSELで選んだピンを上書きしうる。 */
    int ret = pm_device_action_run(bus, PM_DEVICE_ACTION_SUSPEND);
    if (ret && ret != -EALREADY) {
        LOG_ERR("Cannot suspend SPI (%d); keeping sensor power on", ret);
        return;
    }
    ret = gpio_pin_configure_dt(&cs, GPIO_DISCONNECTED);
    if (!ret)
        ret = gpio_pin_configure_dt(&motion, GPIO_DISCONNECTED);
    for (unsigned i = 0; !ret && i < ARRAY_SIZE(off_pins); i++)
        ret = gpio_pin_configure_dt(&off_pins[i], GPIO_DISCONNECTED);
    if (ret) {
        LOG_ERR("Cannot disconnect sensor pins (%d); keeping sensor power on", ret);
        return;
    }
    gpio_pin_set_dt(&power, 0);
#else
    gpio_pin_configure_dt(&cs, GPIO_OUTPUT_INACTIVE);
#endif
}
static void motion_irq(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    ARG_UNUSED(port);
    ARG_UNUSED(cb);
    ARG_UNUSED(pins);
    k_sem_give(&motion_sem);
}
enum { MOTION_REPORT_MIN_MS = 14 };

static struct {
    int64_t x, y;
    int64_t next_report_ms;
} motion_batch;

static void accumulate_motion(const uint8_t b[12]) {
    if (!(b[0] & 0x80) || (b[0] & 8))
        return;
    int32_t x = (uint16_t)b[2] | ((uint16_t)b[3] << 8), y = (uint16_t)b[4] | ((uint16_t)b[5] << 8);
    if (x & 0x8000)
        x -= 65536;
    if (y & 0x8000)
        y -= 65536;
    motion_batch.x += x;
    motion_batch.y += y;
}

static bool motion_report_pending(void) {
    return motion_batch.x || motion_batch.y;
}

static void flush_motion_report(int64_t start) {
    if (!motion_report_pending() || start < motion_batch.next_report_ms)
        return;

    int32_t x = (int32_t)CLAMP(motion_batch.x, INT16_MIN, INT16_MAX);
    int32_t y = (int32_t)CLAMP(motion_batch.y, INT16_MIN, INT16_MAX);
    motion_batch.x -= x;
    motion_batch.y -= y;
    motion_batch.next_report_ms = start + MOTION_REPORT_MIN_MS;
    /* YイベントでX/Yを同期する。 */
    input_report_rel(sensor_device, INPUT_REL_X, x, false, K_MSEC(20));
    input_report_rel(sensor_device, INPUT_REL_Y, y, true, K_MSEC(20));
}
static void motion_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    k_msleep(50);
    int ret = gpio_pin_configure_dt(&cs, GPIO_OUTPUT_INACTIVE);
    if (!ret)
        ret = sensor_init();
    if (ret) {
        LOG_ERR("PAW3395 initialization failed (%d)", ret);
        stop_sensor();
        return;
    }
    ret = gpio_pin_interrupt_configure_dt(&motion, GPIO_INT_EDGE_TO_ACTIVE);
    if (ret) {
        LOG_ERR("PAW3395 IRQ failed (%d)", ret);
        stop_sensor();
        return;
    }
    for (;;) {
        apply_cpi();
        if (gpio_pin_get_dt(&motion) > 0) {
            uint8_t data[12];
            ret = read_data(0x16, data, sizeof(data));
            if (!ret)
                accumulate_motion(data);
        }
        flush_motion_report(k_uptime_get());
        if (gpio_pin_get_dt(&motion) > 0 || applied_cpi != atomic_get(&requested_cpi)) {
            k_msleep(CONFIG_PAW3395_REPORT_INTERVAL_MS);
        } else if (motion_report_pending()) {
            /* 動きが止まっても、報告できる時刻に残りの移動量を送る。 */
            int64_t remaining = motion_batch.next_report_ms - k_uptime_get();
            k_sem_take(&motion_sem, K_MSEC(MAX(remaining, 0)));
        } else {
            k_sem_take(&motion_sem, K_FOREVER);
        }
    }
}
static K_THREAD_STACK_DEFINE(motion_stack, 2048);
static struct k_thread thread;
static int init(const struct device *dev) {
    int ret;
    sensor_device = dev;
    if (!device_is_ready(bus) || !gpio_is_ready_dt(&cs) || !gpio_is_ready_dt(&motion))
        return -ENODEV;
#if SWITCHED_POWER
    if (!gpio_is_ready_dt(&power))
        return -ENODEV;
    for (unsigned i = 0; i < ARRAY_SIZE(off_pins); i++)
        if (!gpio_is_ready_dt(&off_pins[i]))
            return -ENODEV;
    ret = gpio_pin_configure_dt(&power, GPIO_OUTPUT_INACTIVE);
    if (ret)
        return ret;
#endif
    /* モーションスレッドは、センサー電源が安定してからNCSを有効にする。 */
    ret = gpio_pin_configure_dt(&cs, GPIO_INPUT);
    if (!ret)
        ret = gpio_pin_configure_dt(&motion, GPIO_INPUT);
    gpio_init_callback(&motion_cb, motion_irq, BIT(motion.pin));
    if (!ret)
        ret = gpio_add_callback(motion.port, &motion_cb);
    if (ret)
        return ret;
#if SWITCHED_POWER
    ret = gpio_pin_set_dt(&power, 1);
    if (ret) {
        stop_sensor();
        return ret;
    }
#endif
    k_thread_create(&thread, motion_stack, K_THREAD_STACK_SIZEOF(motion_stack), motion_thread, NULL,
                    NULL, NULL, K_PRIO_PREEMPT(MIN(6, CONFIG_NUM_PREEMPT_PRIORITIES - 1)), 0,
                    K_NO_WAIT);
    k_thread_name_set(&thread, "paw3395");
    return 0;
}
DEVICE_DT_INST_DEFINE(0, init, NULL, NULL, NULL, POST_KERNEL, 90, NULL);

int paw3395_set_cpi(uint16_t cpi) {
    if (!paw3395_cpi_valid(cpi))
        return -EINVAL;
    atomic_set(&requested_cpi, cpi);
    k_sem_give(&motion_sem);
    return 0;
}
