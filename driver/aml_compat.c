/* Replacement for the Amlogic BSP platform glue (drivers/amlogic/wifi/wifi_dt.c)
 * which mainline does not have.
 *
 * The vendor kernel exports set_usb_wifi_power() from a platform driver that
 * owns the WLAN power-enable line. The W1 driver calls it to power-cycle the
 * chip when the SDIO card was not found at boot, then expects the MMC core to
 * re-scan the bus.
 *
 * Per the vendor device tree for this board (CoreELEC/common_drivers,
 * s4_s905w2_ap201_1g.dts):
 *
 *     &aml_wifi {
 *         power_on-gpios  = <&gpio GPIOX_6 GPIO_ACTIVE_HIGH>;
 *         interrupt-gpios = <&gpio GPIOX_7 GPIO_ACTIVE_HIGH>;
 *     };
 *
 * GPIOX_6 is hwnum 54 of the meson-s4 "periphs-banks" controller and is active
 * high. Global GPIO numbers are dynamically allocated on modern kernels, so the
 * chip is looked up by label and the line taken by its hardware offset instead.
 *
 * The device tree must not hand the same line to mmc-pwrseq or the request
 * below fails; the pwrseq node is kept only for the 32kHz clock.
 *
 * Re-scanning is left to the MMC core: the SDIO host is marked "broken-cd", so
 * the core polls for a card once a second and picks the chip up on its own
 * (mmc_detect_change() is not exported to modules).
 */
#include <linux/module.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>

#define AML_GPIO_CHIP_LABEL "periphs-banks"
#define AML_WIFI_POWER_HWNUM 54          /* GPIOX_6 */

static struct gpio_desc *wifi_power_gpio;

static int aml_compat_claim_gpio(void)
{
    struct gpio_device *gdev;

    if (wifi_power_gpio)
        return 0;

    gdev = gpio_device_find_by_label(AML_GPIO_CHIP_LABEL);
    if (!gdev) {
        pr_err("aml_compat: gpio controller '%s' not found\n",
               AML_GPIO_CHIP_LABEL);
        return -ENODEV;
    }
    wifi_power_gpio = gpio_device_get_desc(gdev, AML_WIFI_POWER_HWNUM);
    gpio_device_put(gdev);
    if (IS_ERR(wifi_power_gpio)) {
        pr_err("aml_compat: cannot get line %d: %ld\n",
               AML_WIFI_POWER_HWNUM, PTR_ERR(wifi_power_gpio));
        wifi_power_gpio = NULL;
        return -ENODEV;
    }
    gpiod_direction_output_raw(wifi_power_gpio, 0);
    pr_info("aml_compat: claimed %s line %d for wifi power\n",
            AML_GPIO_CHIP_LABEL, AML_WIFI_POWER_HWNUM);
    return 0;
}

void set_usb_wifi_power(int is_on)
{
    if (aml_compat_claim_gpio())
        return;
    /* raw value: the line is active high and carries no DT polarity flags */
    gpiod_set_raw_value(wifi_power_gpio, is_on ? 1 : 0);
    pr_info("aml_compat: wifi power %s\n", is_on ? "on" : "off");
}
