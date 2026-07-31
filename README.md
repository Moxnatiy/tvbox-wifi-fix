# tvbox-wifi-fix

**On-board WiFi on a Tanix W2 (Amlogic S905W2) under a mainline kernel.**

*Українською: [README.uk.md](README.uk.md) · Full development log: [JOURNAL.md](JOURNAL.md) / [JOURNAL.uk.md](JOURNAL.uk.md)*

| | |
|---|---|
| Box | Tanix W2, Amlogic S905W2 (`meson-s4`) |
| OS | Armbian / Ubuntu 26.04, kernel 6.18.40-meson64 |
| WiFi module | iTON **AW3155-50R** — silicon **Amlogic W155S1** |
| Status | Works: associates, DHCP, stable MAC, automatic at boot |
| Known issue | Bulk throughput — see [Open problems](JOURNAL.md#open-problems) |

The W155S1 has **no mainline driver**. This repo carries a port of the vendor
`project_w1` BSP tree (written for kernel 5.4) to 6.18, plus a small helper
module that fixes two things the mainline platform drivers get wrong on this
board.

---

## The three problems, in one paragraph each

**The 32.768 kHz reference was dead.** The module needs a sleep clock on SUSCLK
(pin 31) = **GPIOX_16**, driven by **PWM_E** of `pwm_ef` @ `fe05c000`. The
mainline `meson-s4` PWM driver raises its own input clock as the period
shortens, and for 32.768 kHz it picks **1.476 GHz — the video PLL** — which the
PWM block cannot run at, so the output silently dies. Measured cliff:
`45035 ns → 738 MHz` works, `44035 ns → 1476 MHz` is dead. `pwme_rate.ko` caps
that clock at 24 MHz, leaving 732 counts for a clean 32.768 kHz.

**The clock kept being switched off.** In the device tree it is a `pwm-clock`
(`sdio-32k`) whose only consumer is `mmc-pwrseq-simple`, which enables it only
around an SDIO probe and drops it when nothing answers — but the chip cannot
answer until it has had the clock for a while. `pwme_rate.ko` takes a **second
reference** and holds it. Do **not** unbind `sdio-32k` from `pwm-clock` instead:
that unregisters a clock `mmc-pwrseq` still points at, and the next
`mmc_rescan()` oopses in `mmc_pwrseq_reset()`.

**The chip was never powered.** `WL_REG_ON` (chip enable) is **GPIOX_6**,
hwnum 54 of `periphs-banks`. The only vendor code that raises it lives behind
`set_usb_wifi_power()`, a BSP hook that does not exist in mainline and is stubbed
out by the port. `pwme_rate.ko` drives it, and **power cycles** it (100 ms low,
200 ms settle) because a warm reboot never drops the rail and the vendor driver
crashes on a chip that is still running.

---

## Layout

```
driver/
  pwme_rate.c              helper module: clock ceiling + SUSCLK hold + WL_REG_ON
  Makefile                 out-of-tree build
  w1-kernel618-port.patch  vendor project_w1 BSP  5.4 -> 6.18  (22 KB)
  aml_compat.c/.h          replacements for BSP hooks (set_usb_wifi_power etc.)
  aml_gpio_consumer.h
scripts/
  wifi-up                  bring-up + `wifi-up status`
systemd/
  aml-wifi.service         optional automatic bring-up at boot
dtb/
  stock_*.dtb              device trees pulled from the stock firmware image
  stock_s905w2_2g.dts      decompiled reference — where the pin numbers came from
docs/
  HARDWARE.md              pins, measurements, the PWM cliff table
```

## Build and run

```bash
make -C driver KDIR=/lib/modules/$(uname -r)/build
```

Build the vendor tree separately (apply `w1-kernel618-port.patch` to
`project_w1`, then `make -j4` — single-threaded takes forever on four A35s), and
point `wifi-up` at the resulting `aml_sdio.ko` / `vlsicomm.ko`.

```bash
sudo ./scripts/wifi-up          # bring the chip up
sudo ./scripts/wifi-up status   # what state is it in
```

### Stable MAC

The chip has no MAC in OTP; the vendor code derives one from `get_jiffies_64()`,
so every boot gets a new DHCP lease. Set one via the module parameter — edit
`MAC=` in `scripts/wifi-up`, or export `WIFI_MAC`:

```bash
sudo WIFI_MAC=02:11:22:33:44:55 ./scripts/wifi-up
```

Use a locally-administered address (second hex digit `2`, `6`, `A` or `E`).

### Automatic at boot

```bash
sudo install -m755 scripts/wifi-up /usr/local/bin/
sudo install -m644 systemd/aml-wifi.service /etc/systemd/system/
sudo systemctl enable --now aml-wifi.service
```

The unit is deliberately defensive — `TimeoutStartSec=120` and
`SuccessExitStatus=0 1` — so a WiFi failure can never hold the boot hostage or
cost the box its ethernet.

---

## Two things that will bite you

**The vendor driver cannot be unloaded.** `rmmod aml_sdio` segfaults. Once it is
loaded, redoing anything needs a reboot. `wifi-up` detects this and refuses
rather than trying.

**Nothing here is persistent.** No device-tree overlay, no bootloader change,
nothing that survives a power cut. Pull the plug and you have a stock system
again — which is exactly what you want while an out-of-tree driver is still
capable of oopsing the kernel.

---

## Credits

The port builds on Amlogic's `project_w1` BSP. The debugging that made it work
was done with a scope on the actual pins — see the [journal](JOURNAL.md) for how
each conclusion was reached, including the wrong turns.
