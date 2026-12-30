/*
 * 期末專案：阿爾法智慧宅「夜幕守護計畫」核心驅動 (/dev/smarthome)
 * 適用於 Jetson TX2 (L4T Linux Kernel 4.9)
 *
 * 功能：
 *  1. GPIO 控制 4 顆 LED（支援恆亮與核心計時器 400ms 閃爍，使用 workqueue 相容所有 GPIO）：
 *     LED1=396 (綠:系統正常), LED2=255 (黃:等待授權), LED3=397 (藍:驗證通過), LED4=298 (紅:異常警告)
 *  2. 內建軟體 SPI 讀取 MCP3008 CH0 光敏電阻 (CLK=427, MISO=428, MOSI=429, CS=430)
 *  3. 黑盒子 (Black-Box) Kernel Ring Buffer：每次 ioctl 解鎖或模式操作皆記錄時間戳記、密碼與結果
 *  4. 實作 read() 讓 User Space 讀取完整黑盒子紀錄並顯示於 GUI「操作歷史紀錄 (System Log)」
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/delay.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/time.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "smarthome_ioctl.h"

#define DEVICE_NAME "smarthome"
#define CLASS_NAME  "alpha_smarthome"
#define LOG_CAP     64
#define LOG_LINE_SZ 128

/* 可透過 insmod 參數覆蓋腳位與保險室密碼 */
static int led_gpios[4] = {396, 255, 397, 298};
static int led_count = 4;
module_param_array(led_gpios, int, &led_count, 0444);
MODULE_PARM_DESC(led_gpios, "4 LED Linux GPIO numbers (default: 396,255,397,298)");

static int spi_clk  = 427;
static int spi_miso = 428;
static int spi_mosi = 429;
static int spi_cs   = 430;
module_param(spi_clk,  int, 0444);
module_param(spi_miso, int, 0444);
module_param(spi_mosi, int, 0444);
module_param(spi_cs,   int, 0444);

static char *vault_pass = "2026";
module_param(vault_pass, charp, 0644);
MODULE_PARM_DESC(vault_pass, "Vault unlock password (default: 2026)");

static int major_num = 0;
static struct class *sh_class = NULL;
static struct device *sh_device = NULL;

static bool led_ok[4] = {false, false, false, false};
static bool spi_ok = false;

/* LED 狀態與核心閃爍計時器 (透過 workqueue 安全存取可睡眠 GPIO) */
static uint32_t g_solid_mask = 0x1; /* 預設綠燈恆亮 */
static uint32_t g_blink_mask = 0x0;
static int g_blink_phase = 0;
static struct timer_list g_blink_timer;
static struct work_struct g_blink_work;
static DEFINE_MUTEX(g_led_lock);

/* SPI 讀取互斥鎖 */
static DEFINE_MUTEX(g_spi_lock);

/* 黑盒子環形緩衝區 (Kernel Ring Buffer) */
static char g_log_buf[LOG_CAP][LOG_LINE_SZ];
static unsigned int g_log_head = 0;
static unsigned int g_log_count = 0;
static unsigned long g_log_seq = 0;
static DEFINE_MUTEX(g_log_lock);

static void apply_leds_locked(void)
{
    int i;
    for (i = 0; i < 4; ++i) {
        int val = 0;
        if (!led_ok[i]) continue;
        if (g_blink_mask & (1u << i)) {
            val = g_blink_phase ? 1 : 0;
        } else if (g_solid_mask & (1u << i)) {
            val = 1;
        }
        gpio_set_value_cansleep(led_gpios[i], val);
    }
}

static void blink_work_fn(struct work_struct *work)
{
    (void)work;
    mutex_lock(&g_led_lock);
    g_blink_phase = !g_blink_phase;
    if (g_blink_mask) {
        apply_leds_locked();
    }
    mutex_unlock(&g_led_lock);
}

static void blink_timer_cb(unsigned long data)
{
    (void)data;
    schedule_work(&g_blink_work);
    mod_timer(&g_blink_timer, jiffies + msecs_to_jiffies(400));
}

static void blackbox_append(const char *action, const char *pwd, const char *result)
{
    struct timeval tv;
    struct tm tm_now;
    unsigned int idx;

    do_gettimeofday(&tv);
    /* 轉換為台北時間 (UTC+8) */
    time_to_tm(tv.tv_sec, 8 * 3600, &tm_now);

    mutex_lock(&g_log_lock);
    g_log_seq++;
    idx = (g_log_head + g_log_count) % LOG_CAP;
    if (g_log_count == LOG_CAP) {
        g_log_head = (g_log_head + 1) % LOG_CAP;
    } else {
        g_log_count++;
    }

    scnprintf(g_log_buf[idx], LOG_LINE_SZ,
              "#%03lu [%04ld-%02d-%02d %02d:%02d:%02d] %-10s | PWD:%-8s | %s\n",
              g_log_seq,
              tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
              tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec,
              action ? action : "EVENT",
              (pwd && pwd[0]) ? pwd : "-",
              result ? result : "OK");
    mutex_unlock(&g_log_lock);
}

static int read_mcp3008_ch0(void)
{
    int i, cmd = 0x18, val = 0;

    if (!spi_ok) return 0;

    mutex_lock(&g_spi_lock);
    gpio_set_value(spi_cs, 1);
    gpio_set_value(spi_clk, 0);
    udelay(2);
    gpio_set_value(spi_cs, 0);
    udelay(2);

    /* 送出 5-bit 命令：Start=1, SGL=1, D2..D0=000 (CH0) */
    for (i = 4; i >= 0; --i) {
        gpio_set_value(spi_mosi, (cmd >> i) & 1);
        udelay(2);
        gpio_set_value(spi_clk, 1);
        udelay(2);
        gpio_set_value(spi_clk, 0);
    }

    /* 讀回 1 null bit + 10 data bits */
    for (i = 0; i < 11; ++i) {
        udelay(2);
        gpio_set_value(spi_clk, 1);
        udelay(2);
        gpio_set_value(spi_clk, 0);
        val <<= 1;
        if (gpio_get_value(spi_miso)) {
            val |= 1;
        }
    }

    gpio_set_value(spi_cs, 1);
    mutex_unlock(&g_spi_lock);

    return val & 0x3FF;
}

static long sh_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    switch (cmd) {
    case SMARTHOME_IOC_SET_LEDS: {
        struct smarthome_led_cfg cfg;
        if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
            return -EFAULT;

        mutex_lock(&g_led_lock);
        g_solid_mask = cfg.solid_mask & 0x0Fu;
        g_blink_mask = cfg.blink_mask & 0x0Fu;
        apply_leds_locked();
        mutex_unlock(&g_led_lock);
        return 0;
    }

    case SMARTHOME_IOC_READ_ADC: {
        int32_t adc = read_mcp3008_ch0();
        if (copy_to_user((void __user *)arg, &adc, sizeof(adc)))
            return -EFAULT;
        return 0;
    }

    case SMARTHOME_IOC_UNLOCK: {
        struct smarthome_unlock_req req;
        bool pwd_ok;

        if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
            return -EFAULT;

        req.password[sizeof(req.password) - 1] = '\0';
        pwd_ok = (strcmp(req.password, vault_pass) == 0);

        if (pwd_ok && req.remote_auth && req.ai_verified) {
            req.result = 1;
            scnprintf(req.reason, sizeof(req.reason), "SUCCESS (DualAuth+AI OK)");
            /* 驗證通過：藍燈(LED3)恆亮 + 綠燈(LED1)恆亮 */
            mutex_lock(&g_led_lock);
            g_solid_mask = (1u << 0) | (1u << 2);
            g_blink_mask = 0;
            apply_leds_locked();
            mutex_unlock(&g_led_lock);
        } else {
            req.result = 0;
            if (!pwd_ok) {
                scnprintf(req.reason, sizeof(req.reason), "DENIED (Wrong Password)");
            } else if (!req.remote_auth) {
                scnprintf(req.reason, sizeof(req.reason), "DENIED (No Mobile Authorize)");
            } else {
                scnprintf(req.reason, sizeof(req.reason), "DENIED (AI Badge/Motion Fail)");
            }
            /* 失敗：紅燈(LED4)閃爍警告 */
            mutex_lock(&g_led_lock);
            g_solid_mask = (1u << 0);
            g_blink_mask = (1u << 3);
            apply_leds_locked();
            mutex_unlock(&g_led_lock);
        }

        blackbox_append("UNLOCK", req.password, req.reason);

        if (copy_to_user((void __user *)arg, &req, sizeof(req)))
            return -EFAULT;
        return 0;
    }

    case SMARTHOME_IOC_LOG_EVENT: {
        struct smarthome_log_req req;
        if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
            return -EFAULT;
        req.action[sizeof(req.action) - 1] = '\0';
        req.detail[sizeof(req.detail) - 1] = '\0';
        blackbox_append(req.action, "-", req.detail);
        return 0;
    }

    case SMARTHOME_IOC_CLEAR_LOG:
        mutex_lock(&g_log_lock);
        g_log_head = 0;
        g_log_count = 0;
        mutex_unlock(&g_log_lock);
        blackbox_append("SYSTEM", "-", "BlackBox Log Cleared");
        return 0;

    default:
        return -ENOTTY;
    }
}

/* 實作 read()：將黑盒子 Kernel Buffer 完整輸出給 User Space */
static ssize_t sh_read(struct file *filp, char __user *buf, size_t count, loff_t *ppos)
{
    char *kbuf;
    size_t total = 0;
    unsigned int i;
    ssize_t ret;

    kbuf = kmalloc(LOG_CAP * LOG_LINE_SZ + 1, GFP_KERNEL);
    if (!kbuf)
        return -ENOMEM;

    mutex_lock(&g_log_lock);
    for (i = 0; i < g_log_count; ++i) {
        unsigned int idx = (g_log_head + i) % LOG_CAP;
        size_t len = strnlen(g_log_buf[idx], LOG_LINE_SZ);
        if (total + len < LOG_CAP * LOG_LINE_SZ) {
            memcpy(kbuf + total, g_log_buf[idx], len);
            total += len;
        }
    }
    mutex_unlock(&g_log_lock);
    kbuf[total] = '\0';

    ret = simple_read_from_buffer(buf, count, ppos, kbuf, total);
    kfree(kbuf);
    return ret;
}

static int sh_open(struct inode *inode, struct file *filp)
{
    return 0;
}

static int sh_release(struct inode *inode, struct file *filp)
{
    return 0;
}

static const struct file_operations sh_fops = {
    .owner          = THIS_MODULE,
    .open           = sh_open,
    .release        = sh_release,
    .read           = sh_read,
    .unlocked_ioctl = sh_ioctl,
};

static int __init smarthome_init(void)
{
    int i, ret;
    char label[24];

    /* 申請 4 顆 LED GPIO */
    for (i = 0; i < 4; ++i) {
        scnprintf(label, sizeof(label), "smarthome_led%d", i + 1);
        ret = gpio_request(led_gpios[i], label);
        if (ret == 0) {
            gpio_direction_output(led_gpios[i], (i == 0) ? 1 : 0);
            led_ok[i] = true;
        } else {
            pr_warn("LED%d gpio_request(%d) failed (%d), continuing\n",
                    i + 1, led_gpios[i], ret);
        }
    }

    /* 申請 MCP3008 軟體 SPI GPIO */
    if (gpio_request(spi_clk,  "sh_spi_clk")  == 0 &&
        gpio_request(spi_miso, "sh_spi_miso") == 0 &&
        gpio_request(spi_mosi, "sh_spi_mosi") == 0 &&
        gpio_request(spi_cs,   "sh_spi_cs")   == 0) {
        gpio_direction_output(spi_clk, 0);
        gpio_direction_input(spi_miso);
        gpio_direction_output(spi_mosi, 0);
        gpio_direction_output(spi_cs, 1);
        spi_ok = true;
    } else {
        pr_warn("MCP3008 SPI GPIO request failed; ADC will return 0\n");
    }

    major_num = register_chrdev(0, DEVICE_NAME, &sh_fops);
    if (major_num < 0) {
        ret = major_num;
        goto err_gpio;
    }

    sh_class = class_create(THIS_MODULE, CLASS_NAME);
    if (IS_ERR(sh_class)) {
        ret = PTR_ERR(sh_class);
        goto err_chrdev;
    }

    sh_device = device_create(sh_class, NULL, MKDEV(major_num, 0), NULL, DEVICE_NAME);
    if (IS_ERR(sh_device)) {
        ret = PTR_ERR(sh_device);
        goto err_class;
    }

    INIT_WORK(&g_blink_work, blink_work_fn);
    setup_timer(&g_blink_timer, blink_timer_cb, 0);
    mod_timer(&g_blink_timer, jiffies + msecs_to_jiffies(400));

    blackbox_append("BOOT", "-", "Alpha SmartHome Driver Ready");

    pr_info("loaded: /dev/%s major=%d leds=[%d,%d,%d,%d] spi_ok=%d\n",
            DEVICE_NAME, major_num,
            led_gpios[0], led_gpios[1], led_gpios[2], led_gpios[3], spi_ok);
    return 0;

err_class:
    class_destroy(sh_class);
err_chrdev:
    unregister_chrdev(major_num, DEVICE_NAME);
err_gpio:
    for (i = 0; i < 4; ++i) {
        if (led_ok[i]) gpio_free(led_gpios[i]);
    }
    if (spi_ok) {
        gpio_free(spi_clk);
        gpio_free(spi_miso);
        gpio_free(spi_mosi);
        gpio_free(spi_cs);
    }
    return ret;
}

static void __exit smarthome_exit(void)
{
    int i;
    del_timer_sync(&g_blink_timer);
    cancel_work_sync(&g_blink_work);

    device_destroy(sh_class, MKDEV(major_num, 0));
    class_destroy(sh_class);
    unregister_chrdev(major_num, DEVICE_NAME);

    for (i = 0; i < 4; ++i) {
        if (led_ok[i]) {
            gpio_set_value_cansleep(led_gpios[i], 0);
            gpio_free(led_gpios[i]);
        }
    }
    if (spi_ok) {
        gpio_free(spi_clk);
        gpio_free(spi_miso);
        gpio_free(spi_mosi);
        gpio_free(spi_cs);
    }
    pr_info("unloaded\n");
}

module_init(smarthome_init);
module_exit(smarthome_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("NTUT CSIE Microprocessor Lab Final Project");
MODULE_DESCRIPTION("Alpha SmartHome LED + MCP3008 + BlackBox Kernel Driver");
