// Cap the PWM_E input clock so the meson PWM driver stays in a range the
// hardware can actually run at.
//
// The mainline meson-s4 PWM driver raises its own input clock as the requested
// period shortens, to keep duty resolution. Measured on this board:
//     45035ns -> 738MHz  : output OK
//     44035ns -> 1476MHz : output dead
//     30518ns -> 1476MHz : output dead
// The registers look sane in all three cases, so the PWM block simply cannot
// clock at 1.476GHz. Putting a ceiling on the clock makes the driver pick a
// modest rate: at 24MHz, 32.768kHz needs just 732 counts.
//
// The ceiling is a per-handle constraint, so the clk reference is held for as
// long as the module is loaded. Unload it, or cut power, and everything is back
// to stock - nothing here is persistent.
#include <linux/module.h>
#include <linux/clk.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/delay.h>

static unsigned long max_rate = 24000000;
module_param(max_rate, ulong, 0444);
MODULE_PARM_DESC(max_rate, "ceiling for the PWM_E input clock, Hz");

static struct clk *pwm_e;
static struct clk *susclk;
static struct gpio_desc *wl_reg_on;

/* WL_REG_ON (chip enable) is GPIOX_6 = hwnum 54 of "periphs-banks", active
 * high per the vendor device tree. The vendor driver only raises it from
 * inside aml_sdio_init(), which refuses to run until a card is already on the
 * bus -- so the chip has to be powered from here first, and held powered for
 * as long as this module is loaded. */
#define WL_REG_ON_HWNUM 54

static void wifi_power_on(void)
{
    struct gpio_device *gdev = gpio_device_find_by_label("periphs-banks");

    if (!gdev) {
        pr_err("pwme: gpio controller not found\n");
        return;
    }
    wl_reg_on = gpio_device_get_desc(gdev, WL_REG_ON_HWNUM);
    gpio_device_put(gdev);
    if (IS_ERR(wl_reg_on)) {
        pr_err("pwme: WL_REG_ON desc: %ld\n", PTR_ERR(wl_reg_on));
        wl_reg_on = NULL;
        return;
    }
    /* A warm reboot never drops the rail, so the chip may still be running
     * with firmware loaded from the previous boot. The vendor driver assumes a
     * cold chip and crashes otherwise, so force a real power cycle here. The
     * timings are the ones the vendor code uses around set_usb_wifi_power(). */
    gpiod_direction_output_raw(wl_reg_on, 0);
    msleep(100);
    gpiod_set_raw_value(wl_reg_on, 1);
    msleep(200);
    pr_info("pwme: WL_REG_ON (line %d) power cycled, now high\n",
            WL_REG_ON_HWNUM);
}


static int __init pwme_init(void)
{
    struct device_node *np;
    int ret;

    np = of_find_node_by_path("/soc/bus@fe000000/pwm@5c000");
    if (!np) {
        pr_err("pwme: pwm@5c000 not found\n");
        return -ENODEV;
    }
    pwm_e = of_clk_get(np, 0);
    of_node_put(np);
    if (IS_ERR(pwm_e)) {
        pr_err("pwme: of_clk_get = %ld\n", PTR_ERR(pwm_e));
        return PTR_ERR(pwm_e);
    }

    pr_info("pwme: rate before = %lu Hz\n", clk_get_rate(pwm_e));
    ret = clk_set_max_rate(pwm_e, max_rate);
    pr_info("pwme: clk_set_max_rate(%lu) = %d\n", max_rate, ret);
    if (ret) {
        clk_put(pwm_e);
        pwm_e = NULL;
        return ret;
    }
    clk_set_rate(pwm_e, max_rate);
    pr_info("pwme: rate now = %lu Hz (ceiling held while loaded)\n",
            clk_get_rate(pwm_e));

    /* Hold the sdio-32k pwm-clock enabled for as long as this module is
     * loaded. mmc-pwrseq-simple only enables it around an SDIO probe and drops
     * it again, which never gives the chip long enough to boot; taking a second
     * reference here keeps the PWM running without disturbing the pwrseq.
     *
     * Do NOT unbind sdio-32k from the pwm-clock driver to get at the PWM
     * directly: that unregisters a clock mmc-pwrseq still points at, and the
     * next mmc_rescan() dereferences freed memory
     * (Oops in mmc_pwrseq_reset).  */
    /* Take the clock from the consumer side: sdio-32k is a clock *provider*
     * (a pwm-clock), so it has no "clocks" property of its own to look up.
     * The sdio-pwrseq node references it as "ext_clock". */
    np = of_find_node_by_path("/sdio-pwrseq");
    susclk = np ? of_clk_get_by_name(np, "ext_clock") : ERR_PTR(-ENODEV);
    of_node_put(np);
    if (IS_ERR(susclk)) {
        pr_err("pwme: sdio-32k clock: %ld\n", PTR_ERR(susclk));
        susclk = NULL;
    } else {
        ret = clk_prepare_enable(susclk);
        pr_info("pwme: SUSCLK enable = %d, rate = %lu Hz\n",
                ret, clk_get_rate(susclk));
    }

    wifi_power_on();
    return 0;
}

static void __exit pwme_exit(void)
{
    if (susclk) {
        clk_disable_unprepare(susclk);
        clk_put(susclk);
    }
    if (pwm_e)
        clk_put(pwm_e);
}

module_init(pwme_init);
module_exit(pwme_exit);
MODULE_LICENSE("GPL");
