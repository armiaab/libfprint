# Wake and unlock with an ELAN match-on-chip fingerprint reader

Helpers that make an ELAN Match-on-Chip reader (`04f3:0c00`, `0c4c`, `0c5e`,
`0c7c`, `0c90`) behave the way people expect a laptop fingerprint reader to
behave: **press <kbd>Super</kbd>+<kbd>L</kbd>, walk away, come back and touch the
reader once — the machine wakes and the session unlocks on that single touch.**

| Helper | What it does |
| --- | --- |
| `fp-unlock` | A small C daemon (sd-bus, single-threaded, ~300 kB). While a graphical session is locked it keeps a verification running through `fprintd`, and unlocks the session when an enrolled finger matches. Keeping that verification alive *across* the suspend is what makes one touch do both jobs. |
| `fp-lock-suspend` | Bound to <kbd>Super</kbd>+<kbd>L</kbd> in place of GNOME's plain lock. Locks, waits for the reader to be armed, then suspends. |
| `fp-wake-arm` | A fallback, run from a `system-sleep` hook. Arms the sensor for suspends that begin with the session still unlocked, such as closing the lid. |
| `fp-wake-test` | A one-shot diagnostic. Mutes every other wakeup source and reports which interrupt actually woke the machine. |

Measured on a `04f3:0c00`: locked at `19:11:11`, suspended, one touch, and then

```
19:11:14.715849  fp-unlock: resumed
19:11:14.720721  fp-unlock: match; unlocking session
```

5 ms between resume and match — the match was already waiting, produced by the
same touch that woke the machine.

## Why they are needed

**GNOME only arms the reader when its unlock *prompt* is on screen.** Straight
after <kbd>Super</kbd>+<kbd>L</kbd>, or after the screen blanks, the lock shield
is up and nothing is listening on the reader. Touching it does nothing. You have
to press a key or move the mouse first, which rather defeats the point.
`fp-unlock` closes that gap.

**The sensor is not a passive wakeup source.** Unlike a touchpad, which is always
sensing, an ELAN match-on-chip sensor only looks for a finger while a
`0x40 0xff 0x03` (identify) command is outstanding. libfprint issues one only
while an application is verifying, and before a suspend there usually is no such
application.

**GNOME's plain lock leaves the machine awake.** In that state the reader is
neither a wakeup source (nothing is suspended) nor armed by GNOME (no prompt is
showing) — the worst of both. `fp-lock-suspend` suspends instead.

## How one touch does both

The trick is to *not* let go of the reader at suspend time.

```
Super+L  ──▶  fp-lock-suspend
                 │ loginctl lock-session   ──▶ fp-unlock claims the reader,
                 │                             arms a scan, touches /run/fp-unlock/armed
                 │ (waits for that flag)
                 │ systemctl suspend
                 ▼
              logind: PrepareForSleep(true)
                 │ fprintd holds a delay inhibitor and calls fp_device_suspend()
                 │   → elanmoc2_suspend() parks the driver, sensor still in match mode
                 │   → fpi_device_suspend_completed() writes power/wakeup=enabled
                 │ 90-fp-wake-arm sees wakeup already enabled and does nothing
                 ▼
              ── asleep, sensor scanning ──
                 │
                 │  ONE TOUCH
                 │   → sensor matches on-chip, asserts USB remote wakeup
                 ▼
              machine resumes
                 │ fprintd calls fp_device_resume()
                 │   → elanmoc2_resume() finds the reply already in hand and
                 │     jumps straight to IDENTIFY_GET_FINGER_INFO
                 │ VerifyStatus("verify-match")
                 ▼
              fp-unlock calls logind Session.Unlock()  ──▶  desktop is back
```

Two details make or break this:

- **`fp-unlock` must not release the reader on `PrepareForSleep`.** Releasing it
  means re-claiming it after the resume, and `elanmoc2_open()` calls
  `g_usb_device_reset()`, which throws the pending match away. You can see this
  directly in the kernel log: with the reader held, there is no
  `usb 3-4: reset ...` line after the resume; with it released, there is one, and
  the unlock costs a second touch.
- **`fp-lock-suspend` must wait for the scan to be armed before suspending.**
  The arming has to be in place before logind announces the suspend, because that
  is the moment fprintd parks the device and libfprint decides whether to enable
  wakeup. `fp-unlock` publishes `/run/fp-unlock/armed` when a scan is live, and
  `fp-lock-suspend` waits up to 5 seconds for it.

## Requirements

- A libfprint build whose `elanmoc2` driver implements `suspend`/`resume`.
  Stock libfprint 1.94 does not carry the `elanmoc2` driver at all. See
  *Building libfprint* below. **Without those vfuncs none of this works**:
  libfprint only writes `enabled` into `power/wakeup` from
  `fpi_device_suspend_completed()`, which is reached only when the driver's
  `suspend` succeeds. A driver without them gets `FP_DEVICE_ERROR_NOT_SUPPORTED`
  and its verification is cancelled at suspend instead of surviving it.
- `fprintd` 1.94.5 or newer — it is what takes the sleep inhibitor and calls
  `fp_device_suspend()`.
- A C compiler and systemd headers, for `fp-unlock`. On Fedora:
  `sudo dnf install gcc systemd-devel`. On Debian/Ubuntu:
  `sudo apt install gcc libsystemd-dev`.
- `python3-gobject` and `libgusb`, for the `fp-wake-arm` fallback only.
- systemd-logind and a session that sets `LockedHint` — GNOME and KDE both do.
- At least one finger enrolled: `fprintd-enroll`, or GNOME Settings → Users.

## Install

```sh
sudo ./install.sh          # builds fp-unlock, installs everything, enables the service
./setup-keybinding.sh      # as your normal user: rebind Super+L
```

To remove:

```sh
sudo ./uninstall.sh
./setup-keybinding.sh --revert
```

What `install.sh` puts where:

```
/usr/local/libexec/fp-unlock
/usr/local/libexec/fp-wake-arm
/usr/local/bin/fp-lock-suspend
/usr/local/bin/fp-wake-test
/usr/lib/systemd/system-sleep/90-fp-wake-arm
/etc/systemd/system/fp-unlock.service
/usr/local/share/doc/fp-wake-unlock/README.md
```

`setup-keybinding.sh` clears GNOME's built-in `screensaver` binding — the two
grabs fight over <kbd>Super</kbd>+<kbd>L</kbd> otherwise — and adds a custom
keybinding pointing at `fp-lock-suspend`. It reuses its own slot if run twice,
and leaves your other custom shortcuts alone.

## Resource use

`fp-unlock` is resident for the whole uptime of the machine, so it is written in
C against **sd-bus** rather than GDBus or Python. libsystemd is already mapped by
pid 1, journald and logind, so its pages are genuinely shared; GIO would drag in
GObject, GLib and — via its mount monitor — `libblkid`, and would run a GDBus
worker thread plus two GLib worker threads that this daemon has no use for.

The same logic, measured idle on the same machine:

| | Python + PyGObject | C + GDBus | **C + sd-bus** |
| --- | --- | --- | --- |
| **PSS** (its real share of RAM) | ~19 MB | 553 kB | **305 kB** |
| Private (unshared) | ~16 MB | 504 kB | **212 kB** |
| RSS (incl. shared libraries) | 31.5 MB | 5.8 MB | **3.4 MB** |
| VmSize (address space) | 431 MB | 164 MB | **5.4 MB** |
| Threads | 4 | 4 | **1** |

**Read PSS, not VmSize or RSS.** VmSize is reserved address space, not memory:
most of the 164 MB in the GDBus column was four thread stacks reserving 8 MB of
*untouched* address space each, plus the mapped-but-unread parts of GLib. RSS
counts shared library pages that every other process on the system is already
paying for. PSS is the only figure that answers "how much RAM does this cost me",
and for `fp-unlock` that is 305 kB — about a third of a megabyte.

For comparison on the same machine, `fprintd` itself is 2.4 MB PSS with 6 threads
and 737 MB of address space. It is not resident, though: it is D-Bus activated,
so it starts when `fp-unlock` claims the reader at lock time and exits by itself
a couple of minutes after the session unlocks. Steady state with the session
unlocked is `fp-unlock` alone.

### CPU and power

Measured over 30 seconds with the sensor armed and waiting for a finger:

```
fprintd   CPU ticks: 0
fp-unlock CPU ticks: 0
```

Nothing polls. The elanmoc2 driver submits the finger-waiting bulk transfer with
a timeout of 0, so the URB simply blocks in the kernel until the sensor answers —
there is no wakeup, no timer and no userspace loop for as long as you like.
`fp-unlock` is asleep in an sd-event loop woken only by the three D-Bus signals
it subscribes to, and its retry timers are given deliberately loose accuracy
(a tenth of the delay, 50 ms to 5 s) so the kernel can coalesce them with other
timers rather than waking the CPU on their own.

The reader itself is left to the kernel's USB runtime PM (`power/control` is
`auto`, `autosuspend_delay_ms` 2000). It sits in `runtime_status=suspended`
whenever nothing has it claimed, and only goes `active` while a scan is actually
armed — which is exactly the window where it has to be sensing. Over a typical
session it measured 91% suspended.

The one unavoidable cost is that window: while the session is locked the sensor
is scanning, and a scanning device cannot runtime-suspend. That is what lets it
wake the machine. In practice it is bounded, because a machine left locked
normally suspends soon after, and from there the reader is doing the job you
wanted it to do. Its descriptor declares `MaxPower 100mA`, but that is the
enumeration ceiling the device is allowed to draw, not what an idle-scanning
Cortex-M4 actually pulls.

## Known limitations

**Suspends that begin unlocked cost two touches.** Closing the lid, or an idle
suspend, may reach `PrepareForSleep` before the session is locked and before
`fp-unlock` has a scan armed. `fp-wake-arm` then arms the sensor from the sleep
hook so the touch still *wakes* the machine, but the match is lost to the device
reset on the next claim, so unlocking takes a second touch. Ordering this
reliably is not possible: fprintd and any other helper receive `PrepareForSleep`
at the same moment, so there is no way to guarantee a scan is armed before
fprintd parks the device. <kbd>Super</kbd>+<kbd>L</kbd> avoids the race by
locking and arming *before* asking for the suspend.

**`fp-unlock` unlocks the session directly.** It calls logind's
`Session.Unlock()` on a match rather than going through the session's PAM stack.
This is the same trust model as GNOME's own fingerprint unlock — an enrolled
finger is enough — but the retry policy lives in `fp-unlock`, not in PAM. It
allows 10 consecutive failed scans, then pauses for 60 seconds (`MAX_FAILURES` /
`COOLDOWN_MS` in `fp-unlock.c`). If you would rather fingerprints never bypass
PAM, do not install this one.

**GNOME's own fingerprint prompt goes quiet while the shield is up.** `fp-unlock`
holds the `fprintd` claim, so when you dismiss the shield GNOME may offer only
the password field. The finger still works — `fp-unlock` is the thing answering
it. `fp-unlock` releases the reader the moment the session unlocks, so `sudo` and
GNOME Settings authentication are unaffected.

**A brief claim fight at lock time is normal.** GNOME grabs the reader for its
own unlock prompt at the same moment the session locks, so the first `Claim`
usually fails with `AlreadyInUse`. `fp-unlock` retries with a 500 ms backoff and
wins on the second try; that is the ~0.8 s `fp-lock-suspend` spends waiting for
the armed flag.

## Testing wake

Anything else that can wake the machine will mask the result. A touchpad in
particular wakes on the slightest contact and ends the suspend within a couple of
seconds — long before you can reach the reader. On this laptop it woke the
machine through IRQ 7 (`pinctrl_amd`, the AMD GPIO controller behind the
touchpad, lid and power button) every single time, so the reader never got a
chance to answer.

`fp-wake-test` settles it. It silences every other wakeup source except the power
button, suspends, and then reports which interrupt actually woke the machine:

```sh
sudo fp-wake-test
```

Touch **only** the fingerprint reader when it suspends. Everything it muted is
restored when it exits, including on Ctrl-C, and these sysfs nodes reset at every
boot regardless.

The manual equivalent:

```sh
# what is allowed to wake the machine
grep -l enabled /sys/bus/*/devices/*/power/wakeup 2>/dev/null | sed 's|/power/wakeup||'

# mute the touchpad, suspend, touch the reader, then check the cause
echo disabled | sudo tee /sys/bus/i2c/devices/i2c-SYNA32C2:00/power/wakeup
systemctl suspend
cat /sys/power/pm_wakeup_irq                  # the IRQ that woke it
grep -E "^ *$(cat /sys/power/pm_wakeup_irq):" /proc/interrupts
echo enabled | sudo tee /sys/bus/i2c/devices/i2c-SYNA32C2:00/power/wakeup
```

Note that `power/wakeup` and `power/persist` on the reader revert to their
defaults after every resume — libfprint sets them again at each suspend. On AMD
platforms in s2idle, a USB remote wakeup is often reported against the SoC's GPIO
controller rather than the xHCI's own MSI-X vector, so `pm_wakeup_irq` naming
`pinctrl_amd` does not by itself rule the reader out. The decisive evidence is
the gap between `fp-unlock: resumed` and `fp-unlock: match` in the journal: a few
milliseconds means the match was already pending, which can only happen if a
finger was presented while the machine was asleep.

Check what the helpers did:

```sh
journalctl -b -u fp-unlock.service
journalctl -b | grep fp-wake-arm
journalctl -b -k | grep "usb 3-4"     # a reset after resume means a lost match
```

## Building libfprint with a working elanmoc2 driver

The stock Fedora/Debian `libfprint` has no `elanmoc2` driver
(`strings /usr/lib64/libfprint-2.so.2 | grep elanmoc2` finds nothing). Build the
branch that carries it:

```sh
sudo dnf install -y meson ninja-build gcc glib2-devel libgusb-devel libusb1-devel \
     nss-devel pixman-devel openssl-devel gobject-introspection-devel systemd-devel \
     python3-gobject umockdev python3-dbusmock

git clone -b elanmoc2 <this repository> libfprint && cd libfprint
meson setup builddir --prefix=/usr --libdir=lib64 -Ddoc=false -Dgtk-examples=false
meson compile -C builddir
meson test -C builddir            # optional
sudo meson install -C builddir
sudo systemctl restart fprintd
```

Revert with `sudo dnf reinstall libfprint` (or
`apt install --reinstall libfprint-2-2`).

## Troubleshooting

**Super+L does nothing.** GNOME's built-in binding may have come back:
`gsettings get org.gnome.settings-daemon.plugins.media-keys screensaver` should
print `@as []`. Re-run `setup-keybinding.sh`.

**The finger does not unlock the lock screen.** `journalctl -fu fp-unlock`.
`reader busy` repeating past a few seconds means something else is holding it —
usually a stale `fprintd` claim; `sudo systemctl restart fprintd`.
`no enrolled prints` means the prints belong to a different user than the
session's.

**It wakes but does not unlock.** Check the journal for a `usb 3-4: reset` line
*after* the resume. If there is one, the device was re-opened and the pending
match was discarded — most likely `fp-unlock` was not verifying when the machine
suspended. `journalctl -u fp-unlock` should show
`suspending with the sensor armed`, not `suspending, but no scan is armed`.

**The machine wakes immediately after suspending.** Something else is a wakeup
source; see *Testing wake*.

**The reader stops responding after a resume.** Check `power/persist` is `0` for
the reader. libfprint sets it, but a udev rule or a `usbcore.autosuspend` setting
can put it back.

## If you want Super+L back the way it was

```sh
./setup-keybinding.sh --revert
```

That is independent of everything else — `fp-unlock` keeps unlocking by finger
whether the machine locked via <kbd>Super</kbd>+<kbd>L</kbd>, an idle timeout, or
a resume.
