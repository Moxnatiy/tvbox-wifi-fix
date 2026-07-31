# Development journal — bringing up the on-board WiFi on a Tanix W2

*Ukrainian version: [JOURNAL.uk.md](JOURNAL.uk.md)*

This is a working log, not a tidy write-up. It keeps the dead ends in, because
the dead ends are where the information is. Dates and measured numbers are the
real ones from the session.

**Hardware:** Tanix W2 TV box, Amlogic S905W2 (`meson-s4`), Armbian/Ubuntu 26.04,
kernel 6.18.40-meson64. WiFi module: **iTON AW3155-50R**, silicon **Amlogic W155S1**.

**Result:** the chip works. It associates, gets a DHCP lease, survives reboots
with a stable MAC, and comes up automatically. One caveat is still open — see
[Open problems](#open-problems).

---

## Day 1 — the module has no mainline driver

The starting point was blunt: the box had no wireless at all. `lsmod` was empty
of anything relevant, `/sys/class/net` had only `eth0` and `lo`.

The obvious suggestion — plug in a USB dongle — was rejected outright:

> *"Ні, нам потрібно все-таки поставити драйвер і завести вбудований чіп."*
> (No, we do put a driver in and bring the built-in chip up.)

That framed everything that followed. The W155S1 has no mainline support at all.
It is an Amlogic in-house part, and the only code that exists is the vendor
`project_w1` BSP tree, written against kernel 5.4.

### Porting the vendor driver to 6.18

The port is `driver/w1-kernel618-port.patch` (22 KB). It spans fourteen years of
kernel API drift compressed into one tree. The recurring themes:

- `proc_ops` replacing `file_operations` for procfs entries
- timer API: `init_timer`/`setup_timer` → `timer_setup`
- `ioremap_nocache` → `ioremap`
- the cfg80211 signature churn (extra `wiphy`/`link_id` parameters)
- `netif_rx_ni` → `netif_rx`
- `strlcpy` → `strscpy`
- `del_timer_sync` → `timer_delete_sync`

Two problems in the vendor tree were self-inflicted rather than API drift:

**`static __INLINE` in headers.** The BSP defines `__INLINE` as plain `inline`
and then writes `static __INLINE` in shared headers. Under 6.18's build flags
this produced multiple-definition errors at link time. The fix was to redefine
the macro itself:

```c
#define __INLINE static inline
```

rather than to touch several hundred call sites.

**`set_usb_wifi_power()`** is a vendor BSP hook that does not exist in mainline.
It is the function that drives the chip's enable line. The port stubs it out in
`driver/aml_compat.c`, which matters later — the power sequencing had to move
somewhere, and it ended up in a separate module.

Note about builds on the box itself: the first attempt ran single-threaded and
took forever. `make -j4` on the four Cortex-A35 cores is what you want. Also, a
stale `.mod.c` produced a bogus *duplicate symbol `aml_w1_sdio_init`* — a
`make clean` was the whole fix.

### The driver loads and nothing happens

The modules loaded cleanly. No card ever appeared on the SDIO bus.

---

## Day 2 — measuring instead of guessing

This is where the session turned productive, and the reason is simple: the
hardware was put on a scope instead of being reasoned about.

The measurements came back:

```
WL_REG_ON      0 V         <- chip enable, should be high
WL_WAKE_HOST   1.8 V
SDIO_CMD       1.8 V idle, no traffic
SDIO_CLK       0 V
```

> *"Ти ж зробив драйвер, чому нічого не відбувається на цих пінах?"*
> (You made the driver — why is nothing happening on these pins?)

A fair question. `WL_REG_ON` at zero means the chip was never switched on. And
it was never switched on because the only code that raises it — the vendor's
`set_usb_wifi_power()` — had been stubbed out during the port.

Worse, there is a deadlock in the ordering. `aml_sdio_init()` refuses to run
(`-ENODEV`) unless a card is already enumerated on the bus. But the card cannot
enumerate until it is powered. The driver could never power the thing it needed
to already be powered.

So the power-up moved into a small separate module, and the picture changed:

```
WL_REG_ON      high
WL_WAKE_HOST   high
SDIO_CMD       packets, periodically
SDIO_CLK       clocking
SDIO_D1        high
SUSCLK         0 V          <- nothing at all
```

Progress, but **SUSCLK was dead**. That pin is the 32.768 kHz sleep clock the
module needs as a timing reference. Without it the chip powers up and never
completes its own boot.

### Finding which pin SUSCLK actually is

Rather than trusting the schematic, the pin was identified empirically: drive a
candidate GPIO as a plain output, toggle it, watch the scope.

> *"Кинь ПВМ-сигнал частотою 1 кГц тільки на GPO 16."*
> (Put a 1 kHz PWM on GPIO 16 only.)
> *"Так, супер, я бачу 1 кГц ПВМ на виході SUSCLK."*
> (Yes — I see the 1 kHz PWM on the SUSCLK pin.)

Confirmed: **SUSCLK = GPIOX_16**, fed by **PWM_E** of the `pwm_ef` block at
`fe05c000`.

---

## The PWM cliff — the most interesting bug in the project

1 kHz worked. 32.768 kHz produced a flat line at 0 V.

Sweeping the period by hand located a precise edge:

| requested period | frequency | result |
|---|---|---|
| 1 000 000 ns | 1 kHz | works |
| 61 035 ns | 16.4 kHz | works |
| 45 035 ns | 22.20 kHz | **works** |
| 44 035 ns | 22.71 kHz | **dead — flat 0 V** |
| 30 518 ns | 32.768 kHz | dead |

> *"Я можу виставити абсолютно все приблизно до 22 з копійками кілогерць, але
> наприклад, вже 22,7 я виставити не можу, сигнал обвалюється в ноль."*
> (I can set anything up to about 22-and-change kHz, but 22.7 already collapses
> the signal to zero.)

A cliff that sharp is never a duty-cycle or a pinmux problem. Something changes
discontinuously at that exact threshold.

It is the clock. The mainline `meson-s4` PWM driver **raises its own input
clock** as the requested period shortens, to preserve duty resolution. Reading
the rate on each side of the cliff:

```
45035 ns  ->  input clock  738 MHz  ->  output OK
44035 ns  ->  input clock 1476 MHz  ->  output dead
```

1.476 GHz is the **video PLL**. The PWM block cannot run at that rate — the
registers still look perfectly sane, which is exactly why this is hard to see
from software alone. The driver picks a parent the hardware cannot honour, and
the output silently dies.

The fix is one line of intent: put a ceiling on that clock.

```c
clk_set_max_rate(pwm_e, 24000000);
```

At 24 MHz, 32.768 kHz needs 732 counts — plenty of resolution — and the output
is clean. That is `driver/pwme_rate.c`.

A question worth recording, because it was the right one to ask:

> *"Ми ж поміняли батька клока, тож тепер теорії, це може задіти і інші системи."*
> (We changed the clock's parent — in theory that could affect other subsystems.)

It does not. PWM_E's clock chain is private: its own mux and divider bits, and
no `CLK_SET_RATE_PARENT` flag, so the constraint stops there. As a side benefit
the WiFi reference clock no longer depends on the video PLL at all. The ceiling
is also a per-handle constraint held only while the module is loaded — unload
it, or cut power, and the SoC is back to stock.

---

## The clock keeps being taken away

SUSCLK now ran at 32.768 kHz. The card still did not enumerate reliably.

In the device tree the clock is a `pwm-clock` node (`sdio-32k`) whose only
consumer is `mmc-pwrseq-simple`. The pwrseq enables it for the moment it probes
the SDIO bus and switches it off again when nothing answers.

The chip cannot answer until it has had the clock for a while. Deadlock again,
one layer up.

### The wrong fix, and the kernel Oops it caused

The first attempt simply unbound `sdio-32k` from the `pwm-clock` driver to take
the PWM channel directly. It appeared to work, then:

```
clk_unregister: unregistering prepared clock: sdio-32k
Unable to handle kernel read from unreadable memory at virtual address 0000000000000018
  ...
  Oops in mmc_pwrseq_reset
```

Unbinding **unregisters a clock that `mmc-pwrseq` still holds a pointer to**.
The next `mmc_rescan()` dereferences freed memory, and SDIO scanning is dead for
the rest of the boot.

> *"Після пару перезагрузок не працює... Зараз взагалі вайфай пропав."*
> (After a couple of reboots it stops working... now WiFi is gone entirely.)

The correct fix is to *share* rather than *seize*: take a second reference on
the clock and hold it.

```c
clk_prepare_enable(susclk);   /* held for as long as the module is loaded */
```

The pwrseq keeps its own reference and its own view of the world; the refcount
simply never drops to zero, so the PWM keeps running. No unbinding, no
unregistering, no dangling pointer.

One subtlety cost an extra iteration. `sdio-32k` is a clock **provider**, so it
has no `clocks` property of its own to look up. The handle has to be taken from
the consumer side:

```c
np = of_find_node_by_path("/sdio-pwrseq");
susclk = of_clk_get_by_name(np, "ext_clock");
```

---

## Warm reboots crash the driver

With clock and power both sorted, cold boots worked and warm reboots did not.

A warm reboot never drops the WiFi rail. The chip is still running, still has
firmware loaded from the previous boot — and the vendor driver assumes it is
talking to a cold chip.

So the module forces a real power cycle, using the timings the vendor code uses
around its own `set_usb_wifi_power()`:

```c
gpiod_direction_output_raw(wl_reg_on, 0);
msleep(100);
gpiod_set_raw_value(wl_reg_on, 1);
msleep(200);
```

### A race this introduced

Power-cycling tears down any card already on the bus, so the log reads
`mmc2: card 0000 removed` and then `new UHS-I SDR104 SDIO card`.

The bring-up script waited for the first non-zero card count — and won that race
against the *removal*: it saw the stale instance, exited the loop, and a moment
later the count was zero, reporting "no card" on a system that was about to work
perfectly.

The fix is to require the count to **stay** non-zero:

```sh
stable=0
for i in $(seq 25); do
    n=$(ls /sys/bus/sdio/devices/ 2>/dev/null | wc -l)
    if [ "$n" -gt 0 ]; then
        stable=$((stable + 1)); [ "$stable" -ge 3 ] && break
    else
        stable=0
    fi
    sleep 1
done
```

A second, similar race: `aml_sdio` probes asynchronously, and `vlsicomm`'s init
checks a flag that probe sets, bailing out with `-ENODEV` if it loads too early.
Retrying the `insmod` a few times is enough.

---

## The MAC address

The chip has no MAC in OTP. The vendor code builds one from `get_jiffies_64()`,
so every boot produced a different address and a different DHCP lease.

The first attempt used a systemd `.link` file to rewrite it at udev level. It
worked, but it is a patch over the symptom, and it was called out as such:

> *"Ми також можемо модифікувати наш модуль, щоб він приймав MAC-адрес, а не
> робити якісь костелі."*
> (We can also modify our module to accept a MAC instead of doing workarounds.)

Correct. The MAC is now a module parameter:

```sh
insmod vlsicomm.ko wifi_mac="$MAC"
```

and the `.link` file was removed.

---

## Persistence, and a lesson about it

Mid-project the instruction was explicit:

> *"не роби таких сервісів, щоб на крайній випадок я зміг просто видіргнути
> шнур і перезагрузиться хардвейерно."*
> (Don't make services like that — as a last resort I want to just pull the cord
> and hard-reboot.)

That is a sound rule while a driver is still crashing the kernel: nothing in
this project writes to the device tree, patches the bootloader, or persists
across a power cut. Pulling the plug always returns a stock system.

Only once the bring-up was reliable was the systemd unit restored, and it is
written defensively:

```ini
TimeoutStartSec=120
SuccessExitStatus=0 1
```

so a WiFi failure can never hold the boot hostage or cost the box its ethernet.

There is one more caution worth recording: **the vendor driver cannot be
unloaded.** `rmmod aml_sdio` segfaults. Once it is in, redoing anything needs a
reboot — which is why `wifi-up` checks and refuses rather than trying.

---

## Result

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

Boot time 32 s, `wlan0` associated with an address, stable across reboots.

---

## Open problems

**Throughput.** `ping` is clean — 0% loss, ~28 ms — but a 10 MB download
returned 0 bytes/s over 134 s. The prime suspect is in the log:

```
meson-gx-mmc: unaligned sg offset 1396, disabling descriptor DMA
```

The SDIO host falls back off descriptor DMA because the vendor driver hands it
unaligned scatter-gather buffers. Small packets survive; bulk transfer does not.
Not yet investigated.

**A kernel warning worth fixing.** The vendor driver writes `netdev->dev_addr`
directly after `register_netdev()`, which modern kernels object to:

```
netdevice: wlan0: Incorrect netdev->dev_addr
```

The correct call is `eth_hw_addr_set()`. Cosmetic today, but it is the kind of
thing that becomes fatal in a later kernel.

---

## What generalises

**Measure the pin.** The single most valuable step in this project was putting a
scope on SUSCLK. Every software theory before that was wrong, and the flat 0 V
was worth more than any amount of driver reading.

**A sharp cliff means a discontinuity, not a gradient.** 22.20 kHz working and
22.71 kHz dead was never going to be a duty-cycle rounding problem. Something
switched. Finding *what* switched — the parent clock — took one `clk_get_rate()`
on each side of the edge.

**Registers that look fine can still be lying.** The PWM registers were sane at
1.476 GHz. The block simply could not run there. Software-only debugging cannot
see that.

**Share, don't seize.** The `mmc_pwrseq_reset` Oops came from taking a resource
away from a driver that still held a pointer to it. Refcounting existed for
exactly this reason.
