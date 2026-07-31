# Hardware notes — Tanix W2 / S905W2 / AW3155-50R

Everything here was measured on the board, not read off a datasheet. Where a
number came from a scope it says so.

## Pin map

| Signal | SoC pin | GPIO chip | hwnum | Notes |
|---|---|---|---|---|
| `SUSCLK` (module pin 31) | GPIOX_16 | `periphs-banks` | — | 32.768 kHz reference; PWM_E of `pwm_ef` @ `fe05c000` |
| `WL_REG_ON` | GPIOX_6 | `periphs-banks` | 54 | chip enable, active high |
| `WL_WAKE_HOST` | — | — | — | idles at 1.8 V |
| `SDIO_CMD/CLK/D0..D3` | — | — | — | `mmc2`, `broken-cd` (polls once a second) |
| System UART (`ttyS0`) | GPIOD_0 / GPIOD_1 | — | — | `uart_B`, `fe07a000.serial` |

`SUSCLK` was identified empirically rather than from the schematic: drive
GPIOX_16 as a plain output at 1 kHz and watch the SUSCLK pad follow.

## Measurements

### Before the chip was powered

```
WL_REG_ON      0 V           <- never enabled
WL_WAKE_HOST   1.8 V
SDIO_CMD       1.8 V, idle, no traffic
SDIO_CLK       0 V
```

### After WL_REG_ON was driven, before SUSCLK ran

```
WL_REG_ON      high
WL_WAKE_HOST   high
SDIO_CMD       packets, intermittently
SDIO_CLK       clocking
SDIO_D1        high
SUSCLK         0 V           <- the remaining blocker
```

## The PWM cliff

Scope-verified. The mainline `meson-s4` PWM driver raises its own input clock as
the requested period shortens, to keep duty resolution. It selects a parent the
PWM block cannot run at, and the output dies — while the registers still read
back as perfectly sane.

| Requested period | Frequency | Input clock selected | Output |
|---|---|---|---|
| 1 000 000 ns | 1 kHz | — | OK |
| 61 035 ns | 16.4 kHz | — | OK |
| 45 035 ns | 22.20 kHz | 738 MHz | **OK** |
| 44 035 ns | 22.71 kHz | 1476 MHz | **dead, flat 0 V** |
| 30 518 ns | 32.768 kHz | 1476 MHz | dead |

1.476 GHz is the video PLL.

**Fix:** `clk_set_max_rate(pwm_e, 24000000)`. At 24 MHz, 32.768 kHz needs 732
counts — ample resolution — and the output is clean.

**Blast radius:** none. PWM_E's clock chain is private (its own mux and divider
bits, no `CLK_SET_RATE_PARENT`), so the constraint does not propagate to other
subsystems. As a side effect the WiFi reference clock stops depending on the
video PLL entirely. The ceiling is a per-handle constraint held only while
`pwme_rate.ko` is loaded.

## Device tree facts that matter

- `sdio-32k` is a `pwm-clock` **provider** — it has no `clocks` property of its
  own, so a handle must be taken from the consumer side:
  `of_clk_get_by_name(of_find_node_by_path("/sdio-pwrseq"), "ext_clock")`
- its only consumer is `mmc-pwrseq-simple`, which enables it around an SDIO
  probe and drops it again when nothing answers
- the SDIO host is marked `broken-cd`, so the mmc core polls once a second —
  this is why the chip is found on its own once clock and power are steady
- **never** unbind `sdio-32k` from the `pwm-clock` driver: it unregisters a
  clock `mmc-pwrseq` still holds a pointer to, and the next `mmc_rescan()`
  oopses in `mmc_pwrseq_reset()`, killing SDIO scanning for the rest of the boot

Stock device trees pulled from the vendor firmware image are in `../dtb/`;
`stock_s905w2_2g.dts` is the decompiled reference the pin numbers came from.

## Power sequencing

A warm reboot never drops the WiFi rail, so the chip can still be running with
firmware from the previous boot. The vendor driver assumes a cold chip and
crashes otherwise. `pwme_rate.ko` forces a real power cycle using the vendor's
own timings:

```
WL_REG_ON low   -> 100 ms
WL_REG_ON high  -> 200 ms settle
```

This tears down any card already on the bus, so the bring-up script must wait
for the SDIO device count to *stay* non-zero rather than for its first non-zero
reading — otherwise it races the removal of the stale instance.

## Known-good boot log

```
[    6.360557] pwme_rate: loading out-of-tree module taints kernel.
[    6.361366] pwme: rate before = 1476000000 Hz
[    6.361620] pwme: clk_set_max_rate(24000000) = 0
[    6.361647] pwme: rate now = 24000000 Hz (ceiling held while loaded)
[    6.361688] pwme: SUSCLK enable = 0, rate = 32768 Hz
[    6.668312] pwme: WL_REG_ON (line 54) power cycled, now high
[    6.788978] mmc2: card 0000 removed
[    6.847798] mmc2: new UHS-I speed SDR104 SDIO card at address 0000
```

## Outstanding

```
meson-gx-mmc: unaligned sg offset 1396, disabling descriptor DMA
```

The SDIO host drops off descriptor DMA because the vendor driver hands it
unaligned scatter-gather buffers. Small packets survive (ping is clean, ~28 ms,
0% loss); a 10 MB download stalls at 0 bytes/s. Not yet investigated.

```
netdevice: wlan0: Incorrect netdev->dev_addr
```

The vendor driver writes `netdev->dev_addr` directly after `register_netdev()`.
The correct call on modern kernels is `eth_hw_addr_set()`.
