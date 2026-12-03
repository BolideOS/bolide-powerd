# bolide-powerd

Power management daemon for [AsteroidOS](https://asteroidos.org/). Gives you profile-based control over sensors, radios, and system settings on your watch.

<p align="center">
  <img src="docs/screenshots/01-settings-menu.png" width="200" alt="Settings menu showing Power Manager entry"/>
  <img src="docs/screenshots/02-power-manager-page.png" width="200" alt="Power Manager main page"/>
  <img src="docs/screenshots/03-profiles-list.png" width="200" alt="Profile list with all available profiles"/>
  <img src="docs/screenshots/04-profile-editor.png" width="200" alt="Profile editor with fill-bar controls"/>
</p>

## What is this?

`bolide-powerd` is a system daemon that manages power on AsteroidOS watches. Instead of just having one "battery saver" toggle, you get multiple profiles that are each tuned for a specific situation (indoor, outdoor, health tracking, workouts, etc). Each profile has its own config for every sensor, radio, and system setting on the watch. The daemon can also switch profiles automatically based on battery level or time of day.

Everything is exposed over D-Bus (`org.bolideos.powerd`) so any UI can talk to it. The settings UI lives in [asteroid-settings](https://github.com/AsteroidOS/asteroid-settings).

## Features

- 10 built-in profiles for common use cases (see [Profiles](#built-in-profiles))
- Custom profiles with per-sensor, per-radio control
- Automation: auto-switch on battery thresholds or time-of-day
- Workout mode: quick profile switching for treadmill, running, cycling, hiking
- Battery telemetry: revision-aware design capacity, history ring buffer, drain rate, time-remaining prediction
- Readiness-gated SensorFW discovery and canonical `hrmsensor` / `stepcountersensor` use
- Expiring, caller-owned sensor leases for real minimum-interval enforcement
- Daily hardware step-counter baselines that survive daemon and device restarts
- Quality-checked ten-minute HR bursts with stale-sample rejection and explicit misses
- SensorFW-only active routing with explicit `backend_not_ready` diagnostics
- Demand-gated sensor/radio/audio/GNSS dependency bundles and bounded sync
  scheduling
- System settings: always-on display, tilt-to-wake and bounded background sync
- D-Bus API with profile, health, battery and lease methods (see [D-Bus Interface](#d-bus-interface))
- Systemd service with D-Bus activation
- 60 language translation templates
- Focused unit and integration-capable tests for controllers, profiles, health,
  sensor leases and battery telemetry

## Sensor Control

The daemon manages 9 sensors. Each one has multiple operating modes that control sampling rate and power draw.

### Accelerometer & Gyroscope

These share the same set of modes:

| Mode | Sampling Interval | Frequency | Typical use |
|------|-------------------|-----------|-------------|
| Off | n/a | n/a | Disabled |
| Low | 200 ms | 5 Hz | Step counting, basic motion |
| Medium | 40 ms | 25 Hz | Gesture recognition, tilt-to-wake |
| High | 20 ms | 50 Hz | Activity tracking, navigation |
| Workout | 10 ms | 100 Hz | Full speed for exercise tracking |

So for example, the "Health Indoor" profile runs accelerometer at medium (25 Hz for gesture detection) and gyroscope at low (5 Hz, just for basic orientation). Daily step counting does not depend on either setting: it acquires the dedicated `stepcountersensor` independently.

### Heart Rate

| Mode | Sampling Interval | Typical use |
|------|-------------------|-------------|
| Off | n/a | Disabled |
| Low | Every 30 min | Resting HR spot checks |
| Medium | Every 5 min | All-day monitoring |
| High | Every 1 min | Active health tracking |
| Workout | Every 1 sec | Continuous during exercise |

In background health settings, **High (1 minute)** with HRV disabled uses a
suspend-aware burst instead of keeping PPG running between readings. Powerd
arms a wake alarm for each minute, listens for the first fresh, quality-qualified
SensorFW signal, and releases its lease immediately on success or after a
30-second window. There is no within-window retry or polling; a failed window
is stored as a miss. A timed suspend hold covers only that capture and can
expire even if powerd exits. If the alarm or suspend hold is unavailable, the
mode reports a diagnostic fault rather than silently streaming or polling.
Dedicated steps stay enabled when selected, and workout HR is unchanged.

Profile updates, including Nightstand's display-only changes on dock/undock,
do not apply base sensor settings over active leases. Powerd reconciles the
leased intervals against the new profile without stopping an unchanged
sensor session; releasing the last lease still restores the base policy.

Background health HR can additionally use `sampling_mode: "ten_minute_burst"`.
That mode is not a ten-minute poll of a cached value: once every ten minutes it
uses an absolute `CLOCK_BOOTTIME_ALARM` wake and a bounded suspend hold,
acquires `hrmsensor`, accepts a quality-qualified BPM, stops after a confirmed
five-second no-contact/off-wrist result, or times out after 45 seconds, then
releases the sensor. The captured source observation timestamp, quality,
backend, sequence, attempts and retries are persisted. A failed window is
stored as `hr_miss` instead of being reported as a sample.

No-contact, off-wrist, timeout and stale-sample misses are not retried in the
same ten-minute window. The next absolute ten-minute alarm remains scheduled,
so the watch attempts one bounded HR capture every ten minutes and spends the
remainder in suspend. Transient backend failures retain one retry, and workout
HR is unchanged.

### Adaptive activity-gated health sampling

The optional `activity` policy uses the dedicated hardware step counter as the
only continuous idle motion source. Strong, fresh step evidence may request
one-minute bounded HR captures only after a quality-qualified SensorFW contact
sample. Motion-gate capability must explicitly be hardware-resident,
low-power qualified and retained while APSS is suspended. AP-delivered raw
accelerometer capability fails closed to the ordinary ten-minute policy, and
no raw accelerometer lease is acquired for idle adaptation.

```json
{
  "enabled": true,
  "heart_rate": {
    "enabled": true,
    "sampling_mode": "ten_minute_burst"
  },
  "steps": {
    "enabled": true
  }
}
```

For an already supported sensor, changing its logging policy does not need a
service restart. Settings writes are applied through `SetHealthSettings`;
local scripts can atomically replace `health_settings.json` in powerd's
`$HOME/.config/bolide-powerd/` directory with the same JSON format. Powerd
watches the file without polling and applies the same validation either
way. Start with `GetHealthSettings` to preserve other settings. For
one-minute HR, use `"sampling_mode": "profile"` and `"minimum_mode": "high"`
in `heart_rate` with HRV disabled. Leave `steps.enabled` true to keep the
hardware step counter active.

An invalid update keeps the current settings and reports
`health.settings_reload_fault` in `GetSensorDiagnostics`. An omitted
`retention_days` preserves the active retention policy on reload. A new sensor
type still needs a backend that knows how to read it; the settings file cannot
load arbitrary drivers or commands.

The SensorFW D-Bus `heartRate` property exposes cached status+BPM but not the
internal monotonic timestamp. Powerd subscribes to `HeartRateChanged`; only
values received from that signal become fresh, with timestamp origin
`sensorfw_signal_observation`. Property-only polling is retained for
diagnostics with `sensorfw_property_observation`, but is never promoted to a
sample. The Bolide SensorFW package relays the first timestamped HAL event
after a start, then relays changes. The value sequence and sensor-session
marker deduplicate each real signal within a session. A later PPG session with
a real identical signal is fresh once; a repeated cached property read is not.
Powerd never labels the signal-observation timestamp as a hardware timestamp.

Profiles separately declare the policy for health-owned background sampling,
because `sensors.heart_rate: "off"` describes only the profile's raw sensor
ownership. `sampling.heart_rate` supports `mode: "profile"` or
`"ten_minute_burst"` plus optional `interval_minutes`/`interval_ms`;
`sampling.step_counter` carries the step drain interval, and
`features.dedicated_step_counter` declares the independent hardware counter.
PowerProfile defaults to `profile` with zero intervals and the feature false
for older/custom JSON, while the Week profile is explicit:

```json
{
  "sampling": {
    "heart_rate": {
      "mode": "ten_minute_burst",
      "interval_minutes": 10
    },
    "step_counter": {
      "mode": "profile",
      "interval_minutes": 10
    }
  },
  "features": {
    "dedicated_step_counter": true
  }
}
```

These typed fields are included by `toJson()`, so `GetProfiles`, profile edits,
and save/reload preserve them rather than discarding unmodeled JSON.

### Daily steps

Health step tracking acquires `stepcountersensor` directly and never enables the
raw accelerometer or gyroscope. SensorFW's lease-scoped standby override keeps
this channel active when the display blanks. It does not keep the CPU awake.
A deferred read after a normal screen wake drains the cumulative counter
without adding a wake just to read it. It commits new step deltas and their
counter baseline immediately rather than waiting for the background flush.
SensorFW relays real `StepCounterChanged` events, and the Week policy
coalesces its recovery read with the ten-minute HR wake. The existing step
lease remains continuously active with a 30-minute bounded TTL.
The initial zero-count, zero-timestamp
cache is not a hardware observation. The cumulative counter, raw hardware
counter, boot identity, observation time and local day are persisted in the
existing health database. A reboot or backwards hardware movement is retained
as a reset while positive post-reset steps are carried into the cumulative
counter. Step deltas and both counter states commit atomically.

### SensorFW readiness and unsupported capability

At startup, powerd first derives the active profile and health requirements and
starts the complete `sensors` bundle when either owner needs it. It constructs
the SensorFW router only after those transactions have completed; the router
uses the exact `com.nokia.SensorService`/`local.SensorManager` endpoint and
waits up to two seconds for one asynchronous `availableSensorPlugins` reply.
Discovery uses messages directly instead of a `QDBusInterface` that can
synchronously introspect a nonresponsive owner first.

Before starting any SensorFW sensor session, powerd attaches the stock
`/run/sensord.sock` data connection, verifies that its peer is the D-Bus owner,
writes the exact session ID, validates the one-byte tag and keeps that socket
alive. The tag acknowledges the connection, not sensor activation. Powerd
reports an applied interval only after D-Bus start and setup complete. Socket
data is drained with a bounded read buffer without changing the existing
property/signal sampling path.

A lost socket allows one immediate reattach per sensor and owner, only after
stop and release are confirmed. Explicit stop cancels a queued reattach.
A failed handshake, unconfirmed release or repeated socket loss blocks new
sessions for that sensor until the SensorFW owner changes.

Discovery and session calls target the observed unique SensorFW owner without
activating the service. Owner loss or replacement cancels pending discovery,
invalidates cached sessions and readings, and discovers the replacement
without reusing stale plugin state or session IDs. A failed owner gets
12 bounded attempts with five seconds between failures, after which recovery
waits for another owner change. When discovery recovers, the existing router
and lease manager replay their validated demand. While the bundle is inactive
or SensorFW is not ready, the router reports `backend_not_ready` and sensor
leases are rejected. The active daemon never silently falls back to the sysfs
backend.

This reattachment boundary recovers discovery and sessions after D-Bus owner
replacement; it does not claim to repair SensorFW's own initial event delivery
or change its socket/protocol.

The canonical SensorFW channels are `hrmsensor` and `stepcountersensor` (with
D-Bus interfaces `local.HrmSensor` and `local.StepCounterSensor`). Beluga
HR/steps remain explicitly unsupported if either channel is absent; powerd does
not simulate data or read an unrelated sysfs node.

### HRV (Heart Rate Variability)

| Mode | What it does |
|------|--------------|
| Off | Disabled |
| Sleep Only | Only active during detected sleep |
| Always | Continuous tracking |

### SpO2 (Blood Oxygen)

| Mode | What it does |
|------|--------------|
| Off | Disabled |
| Periodic | Spot checks at intervals |
| Continuous | Always reading |

### Barometer

| Mode | What it does |
|------|--------------|
| Off | Disabled |
| Low | Infrequent readings, good for weather trends |
| High | Frequent readings for altitude/floor counting |

### Compass (Magnetometer)

| Mode | What it does |
|------|--------------|
| Off | Disabled |
| On-Demand | Only active when an app asks for heading |
| Continuous | Always on, for navigation and maps |

### Ambient Light Sensor

| Mode | What it does |
|------|--------------|
| Off | Disabled |
| Low | Infrequent, for auto-brightness |
| High | Frequent, for outdoor sunlight adaptation |

### GPS

| Mode | What it does |
|------|--------------|
| Off | Disabled |
| Periodic | 60-second duty cycle: get a fix, sleep, repeat |
| Continuous | Always on for runs, hikes, cycling |

## The Fill-Bar UI

In the settings app, each sensor and radio shows up as a row with a vertical green bar on the right. It's a multi-state toggle: tap the row to cycle through modes.

```
 ┌─────────────────────────────┬───┐
 │ Accelerometer          Low  │▐  │  <- 25% filled (green from bottom)
 ├─────────────────────────────┼───┤
 │ Gyroscope              Off  │▐  │  <- 0% filled (all grey)
 ├─────────────────────────────┼───┤
 │ Heart Rate             High │▐  │  <- 75% filled
 ├─────────────────────────────┼───┤
 │ GPS              Continuous │▐  │  <- 100% filled (all green)
 └─────────────────────────────┴───┘
```

The fill height maps to where the mode sits in the list:
- 0% (grey) = Off
- 25% = Low
- 50% = Medium
- 75% = High
- 100% (green) = Workout / Continuous / Always

For simple on/off toggles like BLE or NFC, the bar is just fully grey or fully green. You can glance at the whole profile and immediately see which sensors are cranked up and which are off.

## Radio Control

Four radios, each with independent power state and sync scheduling:

### BLE (Bluetooth Low Energy)
- State: Off / On
- Sync mode: Manual, Interval (1h to 24h), or Time Window
- Can optionally turn off during sleep

### Wi-Fi
- State: Off / On
- Sync mode: Manual, Interval, or Time Window
- Optional sleep disable

Interval and time-window modes do not keep a radio subsystem active between
windows. Each sync requirement starts the selected Bluetooth or Wi-Fi bundle,
emits `SyncTriggered`, and releases the bundle when `syncCompleted()` is called
or the per-profile window expires (capped at 30 minutes). A failed transition
remains visible in diagnostics and is retryable, but does not report a running
sync window.

### LTE (Cellular)
- State: Off / Calls Only / Always
- "Calls Only" keeps the radio in low-power standby, only waking for incoming calls

### NFC
- State: Off / On

## System Settings

| Setting | Options | What it does |
|---------|---------|--------------|
| Background Sync | Auto / When Radios On / Off | Whether apps can sync data in the background |
| Always-On Display | On / Off | Keep screen dimly lit (MCE `display/use_low_power_mode`) |
| Tilt to Wake | On / Off | Wake screen on wrist raise (MCE `display/wrist_sensor_enabled`) |

Display settings are applied by `DisplayController` through its MCE adapter.
The adapter is the only production MCE client in powerd: it reads and verifies
AOD, wrist tilt, tap action and blank inhibition, serializes touch policy writes
while the display is verified ON, and invalidates late callbacks on MCE service
restart. Radio, audio, sensor and GNSS services are owned by the corresponding
dependency bundle transaction.
An explicit wake or touch lease request holds UI demand while it is queued,
so Week cannot undo its display-on before the touch hardware has settled.
The pending demand ends with the request; an applied lease retains demand
only until release or expiry.
Lifecycle lease renewal runs only while a demand is active or a lease-file
write needs retrying. Inactive leases are written when their state changes,
not every 30 seconds; active leases still expire if the daemon stops.

### Opt-in kernel charger observation

`BOLIDE_POWERD_CHARGER_OBSERVER=1` adds a **read-only** observer to the existing
daemon. It is off by default. It uses BatteryMonitor's discovered charger
supplies and listens for Linux `power_supply` change/removal uevents for those
exact device paths. On Beluga, the [pinned SMB2 driver][beluga-smb2] calls
`power_supply_changed(usb_psy)` from the USB plug IRQ path; the kernel emits
`KOBJ_CHANGE` with the same `ONLINE`/`PRESENT` properties that the sysfs
interface exposes. The observer does not depend on udev or call MCE.

`GetCurrentState().battery.charger_observer` reports per-supply evidence:
`listening` does not prove event delivery; each supply starts `awaiting_event`.
An `observed` supply has a per-supply `charger_connected` flag (online **or**
present), an event count, and `observed_boottime_ms` (daemon receipt, not IRQ
time). An invalid or incomplete event is `invalid_event`, without a boolean.
Missing capabilities are `unsupported` or listed in `unobservable_supplies`.
A socket/filter error, receive error, or removal of a watched supply faults
the observer instead of keeping stale evidence; there is no polling or
automatic socket rediscovery. This is the last event, not a current snapshot or
a log of every plug edge. BatteryMonitor's existing aggregate telemetry,
history, charging limit and USB policy remain authoritative and unchanged.
No display signal, timer, sysfs read on receipt, optional service action or
wake lock comes from the observer. A kernel socket filter drops unrelated
uevents before delivery, and each notifier callback handles a bounded batch.

### Experimental renderer handoff (source only)

`DisplayController` accepts one `DisplayBackend`. The installed daemon still
selects only MCE; there is no runtime switch or default boot change. The
experimental `RendererDisplayBackend` can be injected by a separate boot
integration or a host test. It resolves the compositor to a unique D-Bus
owner without activation and requires `AcquireDisplayControl() -> b` on
`org.bolideos.Compositor.Power1`, at `/`, on that same owner. Only after a
positive grant does it send the existing Lipstick `setUpdatesEnabled(b)`
method. No framebuffer ioctl, wake lock, suspend setting or alarm is changed
by powerd. Lipstick remains the only writer to hwcomposer.

Wake or blank is verified by reading the single matching Qualcomm MDSS
framebuffer's `show_blank_event`: driver values `1` and `0` mean fully on
and off; LPM, unreadable and ambiguous nodes do not verify either. The
driver state is not optical first-frame proof. The panel reader is separate
from the D-Bus transport so other displays can supply their own readback.
Only on/off is supported; enabling AOD, gesture policy, inhibition or touch
leases is rejected. There is no polling or automatic replay after a fault.

Stock Lipstick does not provide the grant API. Before selecting this backend
on a device, the compositor must grant to one authorized powerd D-Bus sender
only when its renderer and panel state agree, reject legacy/other writers
while granted (including alternate panel and ambient paths), and revoke on
disconnect or loss of the compositor name without starting a second writer.
The experimental boot graph must exclude MCE's display/input module and the
legacy suspend helper from taking ownership, including after a restart.
Absence of the MCE bus name alone is not that guarantee. Missing capability
or an already-present legacy owner permits preflight fallback. Denial,
ambiguous acknowledgement, owner loss or conflict after grant fails closed:
no runtime MCE fallback. Physical-key routing to the granted renderer, first
visible frame, alarms, charger safety, input/touch, and suspend policy still
need separate integration and qualification before using this path on Beluga.

### What still blocks an MCE-free boot

| Path | Current owners and cutover blockers |
| --- | --- |
| Button to visible face | Beluga's `qpnp_pon` and `gpio_keys` feed both MCE and powerd's existing read-only evdev worker. Powerd latches physical demand before queuing its Week-to-compat callback; it does not turn the panel on. MCE coordinates MDSS framebuffer or Hybris panel resume and enables updates on Lipstick via `org.nemomobile.compositor.setUpdatesEnabled`. Lipstick and Qt's hwcomposer present the shell frame. An MCE display status/reply is not a presented frame; a compositor `frameSwapped` alone is not visible-panel proof. |
| Blank, AOD, touch and suspend | Powerd serializes profile/display requests and verified touch-bundle changes through `DisplayController` and `DBusMceDisplayAdapter`. MCE stops renderer updates, controls blank/LPM and holds/releases its wake locks; the compositor-ready suspend helper enables kernel autosleep. The touch helper still directly queries MCE before writing its Beluga easy-wake control. Neither Beluga's framebuffer nor a renderer D-Bus reply alone supplies a native present-and-suspend contract. |
| Boot, charger, USB and safety | The image keeps the Android `pm-service`, USB/recovery stack, MCE `battery-udev`, and DSME state/shutdown policy. Lipstick's `BatteryNotifier` is a direct `libmce-qt` client for charging, low battery and display/UI state. Neither the observer nor powerd's public telemetry replaces those safety and notification paths. |
| Alarms | `timed` owns the alarm queue and reports `alarm_present` to powerd's fail-safe Week policy. DSME tracks alarm state and participates in boot/power modes. Lipstick uses timed for ambient wakeup events that MCE consumes. Preserve scheduled alarms, RTC wake from deep sleep, time/deadline handling, and delivery with the UI asleep before changing this ownership. |

The production shell and Fitness app use powerd, but shell source is not the
entire client inventory. The packaged Lipstick compositor directly calls
MCE `set_lpm_supported`, the suspend and touch helpers still query
`get_display_status`, and the separately packaged launcher/settings and old
watchfaces use `Nemo.Mce`. Migrate or provide compatible interfaces for the
clients included in each image before switching off their existing owner.

This observer deliberately does not turn the existing MCE display API into
a hardware abstraction. Keep policy and the powerd service contract separate
from device wake inputs, compositor/panel readiness and suspend/RTC ownership.
The host test covers both the Beluga-style USB `present` case and an
online-only `Mains` supply under a different device path.

- **TicWatch Pro 2018 (WF12096, `catfish`):** [AsteroidOS supports this exact
  model][catfish], but its layer uses 3.18 `linux-catfish`, the Pie32 Hybris
  stack, HAL SensorFW plugins, FocalTech wake handling, and `lcd-tools` for
  the secondary LCD. Its MCE configuration even blacklists the `battery`
  supply. Verify actual charger events and fuel-gauge identity, key/gesture
  codes, both display paths, and QPNP RTC/deep-suspend behavior independently;
  do not carry over Beluga's touch or sensor policy.
- **Microsoft Lumia 950 (`talkman`, MSM8992, not 950 XL):** the [Linux
  Talkman device tree][talkman] includes a PM8994 power key and uses
  bootloader-provided EFI display output in the common [Octagon
  tree][octagon]. Neither proves working DRM panel blank/resume or a first
  visible frame from deep suspend. USB-C uses the Lattice UC120 path rather
  than Beluga's Android USB stack. The Linux port must prove charger/fuel-gauge
  uevents and low-battery protection, power-key and RTC wake, and deep
  suspend with working peripherals. Any background step/HR capabilities are
  separate probes, not assumptions about Beluga's SensorFW backend.

### Next evidence gate

After a coordinator-approved image build, compare the same Beluga, image and
workload with the observer off and on. First match repeated attach/detach
events to physical charger state (including connected but not charging) on
and off screen, and check that existing low-battery and USB behavior still
works. Trace repeated unplugged button wakes from settled Week/off: correlate
the physical press and evdev edge with kernel resume, panel unblank,
renderer enable/ack, first frame and the first **visible watch face** captured
externally. Record median, tail and worst time. Aim lower than 770 ms and
reject any wake over that ceiling or any regression against the matched
baseline; a D-Bus request/ack or a frame queued to the display cannot be the
endpoint.

For endurance, use paired unplugged Week windows with comparable state of
charge, temperature, display time, alarm schedule and sensor workload. Compare
elapsed time and battery percentage at the boundaries, deep-suspend residency
(at least 97%, preferably 99% during idle), and wake-source count/time and
prevent-suspend deltas. Use the boundary collector, no ADB/Wi-Fi polling and
no new daemon timer. Verify step continuity across suspend and two reboot
segments; compare steps-only and the same occasional HR cadence as separate
workloads and account for missed/duplicate samples. Compare the same workout
route and leases separately, including
recording with the Fitness UI closed. The screen-off Week engineering target
is 0.2 percentage points/hour, with 0.1 or less aspirational, not an
observer saving. Native ownership or retirement requires multi-day
equivalence for cold boot, repeated physical wake/blank, compositor recovery,
AOD/gestures where supported, alarms, charger and low-battery safety, USB
recovery, and suspend/resume. This change is host-verified only.

[beluga-smb2]: https://android.googlesource.com/kernel/msm/+/c9e8c2ecb9a8b9453504c12469b73a3947060a4e/drivers/power/supply/qcom/smb-lib.c#3680
[catfish]: https://asteroidos.org/watches/catfish/
[talkman]: https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/qcom/msm8992-msft-lumia-octagon-talkman.dts
[octagon]: https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/qcom/msm8994-msft-lumia-octagon.dtsi

## Built-in Profiles

| Profile | Accel | Gyro | HR | HRV | SpO2 | Baro | Compass | ALS | GPS | BLE | Wi-Fi | AOD | What it's for |
|---------|-------|------|----|-----|------|------|---------|-----|-----|-----|-------|-----|---------------|
| Week | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Fresh install default: daily steps and 10-minute health HR use explicit leases |
| Hike Balanced | Off* | Off | Lease* | Off | Off | Lease* | Off | Off | Lease* | Off | Off | Off | Sparse HR/GNSS/barometer leases with hardware step counter |
| Maximum Battery | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Minimum optional hardware demand with health ownership left independent |
| Ultra Saver Indoor | Low | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Max battery life at home |
| Ultra Saver Outdoor | Low | Off | Low | Off | Off | Low | On-Demand | Low | Periodic | On (10h) | Off | Off | Light outdoor use, low battery |
| Health Indoor | Med | Low | High | Sleep | Off | Off | Off | Low | Off | On (2h) | Off | Off | Gym, indoor health tracking |
| Health Outdoor | Med | Med | High | Sleep | Off | Low | On-Demand | Low | Continuous | On (1h) | Off | Off | Running, walking outdoors |
| Smartwatch Indoor | Med | Med | Med | Off | Off | Off | Off | Low | Off | On | On (2h) | On | Daily wear at home/office |
| Smartwatch Outdoor | Med | Med | Med | Off | Off | Low | On-Demand | High | Periodic | On | Off | On | Daily wear outside |
| Performance Outdoor | Max | Max | Max | Always | Continuous | High | Continuous | High | Continuous | On | Off | On | Full workout tracking |

`Lease*` rows are controlled by the daemon-owned workout sampler, not continuous
profile polling. Hike Balanced starts HR at 60 seconds while still and 15
seconds when step-counter motion is detected, uses 60-second moving / five-minute
still GNSS windows, and samples the barometer every ten minutes. Every lease has
a 60-second TTL renewed by powerd's five-second heartbeat.

## Dependency bundle ownership

Profile, health, workout and bounded-sync demand are combined by
`SubsystemController`; a bundle stops only after its last owner releases it.
The controller uses only:

```text
/bin/systemctl start bolide-subsystem@<bundle>.service
/bin/systemctl stop bolide-subsystem@<bundle>.service
/usr/libexec/bolide-subsystemctl status <bundle>
```

Only a verified `active` status commits a start. A `degraded`, `faulted` or
`unknown` result rolls back any earlier starts/stops in that transaction and is
exposed with the intended and applied owner requirements in `GetCurrentState`
and `GetSensorDiagnostics`. Radio, audio, sensor and system controllers do not
toggle lower-level services independently. The production radio controller
does not probe BlueZ or ConnMan before its bundle is active, and the companion
GATT server is constructed only for an active Bluetooth window.

## Automation

### Battery Rules

Switch profiles automatically when battery drops below a level:

```json
{
  "threshold": 20,
  "switch_to_profile": "ultra_saver_indoor"
}
```

When battery hits 20%, it switches to Ultra Saver to stretch the remaining charge.

### Time Rules

Schedule profile switches by time of day:

```json
{
  "start": "23:00",
  "end": "07:00",
  "switch_to_profile": "ultra_saver_indoor"
}
```

Go into Ultra Saver overnight, switch back in the morning.

### Workout Mapping

Map workout types to profiles so you can switch with one tap:

```json
{
  "treadmill": "health_indoor",
  "outdoor_run": "health_outdoor",
  "cycling": "performance_outdoor",
  "hike": "hike_balanced"
}
```

Workout identifiers are exact. `hike` is mapped to `hike_balanced`; powerd does
not normalize `hike` to `hiking` or accept `hiking` as an alias.

## Daemon-owned workout contract

`bolide-powerd` owns workout timers, leases and authoritative persistence. The
fitness UI and its process lifetime are not consulted for liveness.

```json
{
  "active": true,
  "paused": false,
  "status": "active",
  "session_id": "workout-uuid",
  "workout_type": "hike",
  "profile_id": "hike_balanced",
  "previous_profile_id": "week",
  "start_timestamp_ms": 1770000000000,
  "pause_timestamp_ms": 0,
  "elapsed_ms": 60000,
  "elapsed_seconds": 60,
  "last_heartbeat": 1770000060000,
  "updated_at_ms": 1770000060000,
  "recoverable": true,
  "source": "powerd",
  "sensor_backend": "sensorfw",
  "persistence_authoritative": true,
  "step_counter_baseline": 12340,
  "step_source_ts_ms": 1770000059000,
  "lease_ids": {
    "step_count": "lease-step",
    "heart_rate": "lease-hr",
    "gps": "lease-gps",
    "barometer": "lease-baro"
  },
  "sampling_policy": {
    "step_interval_ms": 5000,
    "heart_rate_required": true,
    "heart_rate_moving_ms": 15000,
    "heart_rate_stationary_ms": 60000,
    "gps_required": true,
    "gps_moving_ms": 60000,
    "gps_stationary_ms": 300000,
    "barometer_required": true,
    "barometer_ms": 600000,
    "lease_ttl_ms": 60000,
    "motion_source": "step_counter"
  },
  "metrics": {
    "heart_rate": 120,
    "distance_m": 0,
    "elevation_gain_m": 0,
    "altitude_m": 0,
    "calories": 0,
    "steps": 120,
    "current_pace": 0,
    "speed_mps": 0,
    "latitude": 48.8566,
    "longitude": 2.3522,
    "accuracy_m": 7.5,
    "pressure_pa": 101325
  },
  "faults": {},
  "hr_history": [
    {
      "timestamp": 1770000060000,
      "bpm": 120,
      "quality": 0,
      "source": "sensorfw",
      "source_ts": 1770000060000
    }
  ],
  "samples": {
    "heart_rate": [
      {
        "timestamp": 1770000060000,
        "bpm": 120,
        "quality": 0,
        "source": "sensorfw",
        "source_ts": 1770000060000
      }
    ],
    "steps": [],
    "gps": [],
    "barometer": []
  },
  "applied": {
    "profile_id": "hike_balanced",
    "backend": "sensorfw",
    "backend_ready": true,
    "leases": [
      {
        "sensor": "heart_rate",
        "lease_id": "lease-hr",
        "effective_interval_ms": 15000
      }
    ],
    "subsystems": {},
    "provenance": {
      "heart_rate": "sensor_controller_quality_sample",
      "steps": "hardware_step_counter",
      "gps": "geoclue2",
      "gps_position_exposed": true,
      "gps_verified": true,
      "barometer": "sensorfw",
      "barometer_verified": true
    }
  },
  "recent_workouts": []
}
```

The state is checkpointed in `health.db` before a profile, sensor or lease is
activated. The same database stores session-tagged HR, `workout_steps`, `gps` and
`barometer` samples in `health_samples`; `workout_state` holds the authoritative
session checkpoint and recent summaries. GPS samples include the real
latitude/longitude/altitude/accuracy, and barometer samples preserve the
SensorFW pressure plus timestamp origin. Source generation, sensor session and
bounded sequence are persisted to reject duplicates after restart. Recent active
sessions are recovered after a daemon restart; a heartbeat older than 30 minutes
is finalized as stale.
Workout start and resume remain `starting` or `resuming` until asynchronous
profile requirements and every required sensor lease are verified. Required
leases are renewed during the bounded 150-second verification window; timeout
or failed verification rolls the start back, while a failed resume restores the
previous paused state and high-power config.
Transitions emit immediately, and active metrics are signaled no faster than
once every five seconds. A clean daemon shutdown persists the latest heartbeat,
baseline and batched samples, switches high-power sensors to the pause config,
and releases workout leases without marking the still-authoritative session
completed.

`ImportWorkout` accepts this exact companion envelope:

```json
{
  "schema_version": 1,
  "idempotency_key": "companion-sha256",
  "workout": {
    "type": "hike",
    "startTime": 1770000000,
    "duration": 600,
    "profile_id": "hike_balanced"
  },
  "samples": []
}
```

Success, including an idempotent replay, returns
`{"accepted":true,"persistence_authoritative":true,"session_id":"…",
"idempotency_key":"…","duplicate":false|true}`. A schema/key collision is a
non-retryable failure. A store/open/transaction failure returns
`accepted=false`, `persistence_authoritative=false`, `retryable=true`. The
import is committed atomically to the same `health.db` state/sample tables and
does not pause, replace, or complete an active daemon-owned session.
`workout_imports` stores the original key and SHA-256 key hash, payload hash,
session ID, source, accepted status and created/completed/updated timestamps;
duplicate and collision checks use that ledger. It is pruned with the configured
health retention window, so it remains durable across daemon reboot without
becoming an unbounded queue.

Microcore data replies now include `category`, `range_id`, `from_ms`, `to_ms`,
`item_count` and a SHA-256 `checksum`. Phone ACKs must echo
`category`, `range_id`, `to_ms` and `checksum`; powerd advances a category
watermark only after all four fields exactly match a still-pending response.
The phone can still use its own local cursor, but an arbitrary ISO `before`
timestamp no longer advances the watch watermark. A transport failure, bad
checksum, unknown range or DB write failure leaves the prior watermark intact.
Workout history is exported from the same `workout_state` table as recent
authoritative daemon-owned and imported sessions.

## User-manager lifecycle handoff

Powerd never stops `user@1000` directly. It owns root-written lifecycle state
under `/run/bolide/user-lifecycle` and publishes requests by atomically
renaming the complete file to `transaction.request`.

Week-idle uses exactly:

```ini
version=1
operation=week-idle
profile=week
issued_unix=<epoch-seconds>
expires_unix=<issued+60>
display=off
ui=idle
workout=idle
sync=idle
audio=idle
alarm=idle
communication=idle
settings=idle
pairing=idle
```

Compatibility recovery uses `operation=compat` and `profile=compat`, plus
the same bounded timestamps. Powerd writes one valid
`bolide-powerd-<kind>.lease` file for `ui`, `workout`, `sync`, `audio`,
`alarm`, `communication`, `settings` and `pairing`. Each contains `version`,
`owner=bolide-powerd`, `kind`, `active` and `expires_unix`; active files are
renewed every 30 seconds with a 90-second bound. Unknown or malformed lease
files and unexpired `active=1` files locally veto Week requests in addition to
the meta-bolide consumer's own fail-safe check.

Powerd refuses Week-idle until the profile is `week`, display/UI, workout,
sync, audio, communication/pairing and timed-alarm state are all known idle.
Missing timed `alarm_present` remains fail-safe active. A rejected/failed
Week transition is followed by a compat request; applied/reason/mode/desired
state is mirrored in `GetCurrentState().user_lifecycle`. Powerd never writes
`applied` or `mode` files and never runs `systemctl stop user@1000`.

Physical wake input is discovered from `/dev/input/event*`, not hard-coded to
one node. Powerd monitors only pure key devices whose kernel capability set
contains `EV_KEY` and excludes `EV_ABS`/`EV_REL`, so Beluga's `qpnp_pon` PMIC
key and `gpio_keys` side-button device are both observed without polling the
high-rate touch stream. A key-down creates UI demand and a bounded compat
request before an MCE display-on event can be reasserted off by committed Week
policy. MCE display rebounds remain policy events; they do not synthesize a
physical wake.

The stop-generation exchange is:

```ini
# consumer-owned stop.lock
version=1
generation=1700000000-1700000060-123
mode=week
phase=checking
updated_unix=1700000000

# producer-owned stop.cancel
version=1
generation=1700000000-1700000060-123
reason=ui-demand
issued_unix=1700000000
```

While the consumer owns a valid `/run/bolide/user-lifecycle/stop.lock`,
powerd polls the exact generation/phase and blocks further Week requests.
If `ui`, `workout`, `sync`, `audio`, `alarm`, communication, settings or
pairing demand is or becomes active, powerd first renews that lease and then
atomically writes `/run/bolide/user-lifecycle/stop.cancel` with the same
lock generation and an `active-demand` reason. Stale, malformed and
cross-generation markers do not produce a cancel. The persistent
`/var/lib/bolide/user-lifecycle/stop-in-progress` file also blocks Week until
the consumer resolves it.

Before stopping the user manager, the consumer publishes this exact marker:

```ini
# /run/bolide/user-lifecycle/timed-loss.expected
version=1
generation=1700000000-1700000060-123
mode=week
phase=stopping
applied=stopping
alarm_generation=alarm-1700000000-123
```

The marker generation must exactly match a live `stop.lock`, whose phase may
be `checking` or `stopping`. Its alarm generation must match both powerd's
last verified no-alarm snapshot and the durable producer file. Only then is a
timed NameOwner loss during the lock considered expected: alarm demand stays
inactive and powerd does not add an alarm cancellation. Missing, stale,
phase-, generation-, or alarm-mismatched evidence makes alarm demand active,
renews its lease and writes the matching stop cancellation.

At commit the same marker advances to `phase=committed` and `applied=off`;
at boot it uses a `boot-<epoch>` generation, `phase=boot` and `applied=off`.
The marker remains six exact key/value lines. These committed forms do not
expire with a copied `issued-expires-pid` deadline, but powerd still checks
their generation syntax, runtime Week/off state and durable alarm generation.

Live `stop.lock` generations expire at their generation deadline (and are
also bounded to a five-minute issue interval). The committed
`timed-loss.expected` marker deliberately does not expire. A normal numeric
generation remains durable after its reboot, while `boot-<epoch>` identifies
the boot initializer's Week marker. A present `stop.lock` makes committed
evidence invalid; the live lock is reserved for the pre-stop path.

`alarm.generation` is a single 1..128-byte producer token containing only
ASCII letters, digits, `.`, `_`, `:` or `-`. Whenever timed absence is
verified, powerd atomically writes the stable token to
`/var/lib/bolide/user-lifecycle/alarm.generation` first and recreates the
`/run/bolide/user-lifecycle/alarm.generation` copy. Neither file is deleted
by powerd, and the consumer must not delete the durable file. Committed boot
reconstruction requires this durable file even when `/run` has been cleared.

At startup, the powerd unit is ordered after
`mce.service` and `bolide-user-lifecycle-init.service` and pulls MCE with
`Wants=mce.service`. Every startup asynchronously queries MCE through the
display adapter's `get_display_status`; a missing MCE owner is watched and
polled asynchronously. No active lifecycle lease, compat request,
or Week evaluation is written while the result is pending. Only a confirmed
display-off reply plus still-valid committed and durable alarm evidence
reconstructs the verified no-alarm snapshot. Display-on, invalid reply,
non-owner error, retry exhaustion, missing/mismatched marker, or missing
durable alarm evidence activates UI/alarm demand and follows the fail-safe
timed/compat path. Retry count, terminal state and whether a retry is pending
are included in lifecycle diagnostics.

## D-Bus Interface

Service: `org.bolideos.powerd`
Object: `/org/bolideos/powerd`
Interface: `org.bolideos.powerd.ProfileManager`

### Methods

| Method | Args | Returns | Description |
|--------|------|---------|-------------|
| `GetProfiles` | none | JSON string | List all profiles |
| `GetActiveProfile` | none | Profile ID | Currently active profile |
| `SetActiveProfile` | `id: string` | `bool` | Switch to a profile |
| `GetProfile` | `id: string` | JSON string | Get one profile's full config |
| `UpdateProfile` | `json: string` | `bool` | Update an existing profile |
| `AddProfile` | `json: string` | Profile ID | Create a new profile, returns its ID |
| `DeleteProfile` | `id: string` | `bool` | Remove a profile (built-ins are protected) |
| `StartWorkout` | `type: string` | `bool` | Start workout, switches to mapped profile |
| `PauseWorkout` | none | `bool` | Persist pause, then release HR/GPS/barometer after the grace interval |
| `ResumeWorkout` | none | `bool` | Reacquire and verify workout leases before resuming |
| `StopWorkout` | none | `bool` | End workout, go back to previous profile |
| `GetWorkoutState` | none | JSON string | Authoritative state, metrics, samples, faults and history |
| `GetRecentWorkouts` | `limit: int` | JSON array string | Completed workouts, with the limit clamped to 1..500 |
| `GetWorkout` | `sessionId: string` | JSON string | One persisted workout plus bounded grouped samples |
| `ImportWorkout` | `envelopeJson: string` | JSON string | Idempotently persist a completed companion workout, including schema-v2 manifest/append chunks |
| `GetWorkoutSamples` | `sessionId, offset, limit` | JSON string | Page exact imported samples in source order, at most 500 per reply |
| `GetWorkoutProfiles` | none | JSON string | Get workout-to-profile mapping |
| `SetWorkoutProfile` | `type, id: string` | `bool` | Map a workout type to a profile |
| `GetBatteryHistory` | `hours: int` | JSON string | Atomic history with `timestamp`, `level`, `charging`, `charger_connected`, `screen_on`, `workout_active` and profile |
| `GetBatteryPrediction` | none | JSON string | Drain rate and time remaining estimate |
| `GetCurrentState` | none | JSON string | Full daemon state snapshot |
| `AcquireSensorLease` | `sensor, intervalMs, purpose, ttlMs` | lease ID | Acquire a caller-owned, expiring sensor lease |
| `RenewSensorLease` | `leaseId, ttlMs` | `bool` | Extend an owned lease |
| `ReleaseSensorLease` | `leaseId` | `bool` | Release an owned lease and restore profile state |
| `GetSensorDiagnostics` | none | JSON string | Backend readiness, leases, applied intervals and bounded audit events |
| `GetDisplayState` | none | JSON string | Truthful MCE, policy, touch, lease and battery state |
| `SetDisplayPolicy` | `policyJson: string` | JSON result string | Atomically request readback-verified AOD/tilt/tap/blank policy |
| `RequestDisplayState` | `on: bool` | JSON result string | Serialize an MCE wake or pre-touch-stop blank request |
| `AcquireDisplayInputLease` | `purpose, ttlMs` | JSON result string | Acquire a caller-owned 1..300 second display-input/touch lease |
| `RenewDisplayInputLease` | `leaseId, ttlMs` | JSON result string | Renew an owned display-input lease |
| `ReleaseDisplayInputLease` | `leaseId` | JSON result string | Release an owned lease; the final release stops touch while ON |
| `ImportLegacyHealthBatch` | `batchJson: string` | JSON result string | Atomically import a read-only fitness migration batch |
| `GetImportedHealthRecord` | `destinationId: string` | JSON string | Exact authoritative payload readback |
| `GetImportedHealthRecords` | `kind, offset, limit` | JSON string | Bounded ordered imported-record cursor, at most 500 |

Legacy `RequestSensorAccess(sensor, intervalMs)` remains compatible. Its D-Bus
sender is the lease owner and the grant has a 30-minute watchdog TTL.
`GetActiveSensorGrants` returns the live lease records, including caller,
purpose, interval and expiry. `ReleaseSensorAccess` may release only the
sender's own most-recent legacy lease. Explicit leases are bounded to 24 hours
so an absent renewer cannot keep a sensor active indefinitely.
If a start/stop/restore call fails, the sensor remains in
`pending_sensor_states` with `state_verified=false` and powerd retries until a
later controller call confirms the requested state.

Display operation replies use `outcome: applied|rejected|unknown`, retain the
current `state`, and return `error` plus `retryable` on unverified outcomes.
Acquisition also returns `lease_id` and `expires_at_ms`; an unknown/timed-out
result never inserts a lease. Public acknowledgements are bounded to four
seconds, or twelve seconds for input lease acquisition and final teardown.
After initialization an isolated touch change rechecks only the touch bundle;
changes to other requirements still use the full reconciliation. The longer
lease budget does not change the physical-button path. An underlying job may
continue and later be reconciled off if its lease no longer exists.
While MCE is changing the panel state, the daemon waits for the state signal
and uses bounded read-only retries instead of resending the display request.
If MCE blanks during final lease release, powerd waits for verified display-on
before finishing touch teardown. The release deadline still applies; powerd
does not change MCE's lockscreen policy.
`DisplayStateChanged` carries
the same JSON state envelope and is emitted for display, policy, lease and
battery-only generation changes. `charging` and `charger_connected` are
independent: the latter comes only from charger-like power-supply
`online`/`present` nodes, not from the battery status or `input_suspend`.
Battery history is persisted immediately at charger/charging transitions and
on a coalesced screen-on interaction poll, even when percentage does not change.
The existing level-change threshold and screen-off heartbeat cadence remain;
atomic v2 history loading keeps v1 records readable.

`ImportLegacyHealthBatch` is the authority for
`sleep_session`, `daily_metric`, `user_profile` and `sync_import`. Workouts
remain on `ImportWorkout`. A batch is compact JSON of at most 1 MiB and 100
rows with canonical `QJson` payload hashes. `source_sha256` must remain equal
to `source_sha256_after`, and `batch_sha256` is SHA-256 over the compact
object with only that field removed. Powerd commits all rows in one
`legacy_health_imports` transaction, verifies exact destination readback, and
then acknowledges stable destination IDs. Exact duplicates are skipped;
hash/payload conflicts fail the whole batch without advancing the cursor.
The source `fitness.db` is never opened or modified.

`GetWorkout` is a read-only authority over persisted native and imported
sessions; it does not pause, stop or replace the active controller state.
Successful responses use this compact JSON shape:

```json
{
  "found": true,
  "workout": {
    "session_id": "workout-...",
    "workout_type": "hike",
    "status": "completed",
    "metrics": {}
  },
  "samples": {
    "heart_rate": [],
    "steps": [],
    "raw": []
  },
  "truncated": false,
  "max_results": 1000
}
```

The three sample groups share a global bound of 1,000 newest rows. Heart rate
and workout-step rows retain `ts`, `value`, `quality`, `source`, `source_ts`
and `metadata`; `raw` contains imported source samples with the original
companion sample object in `metadata`. Rows are returned oldest-to-newest
within each group, while `truncated: true` means older rows were omitted.
The persisted `workout` object is returned unchanged. Missing sessions return
`{"found":false,"error":"not_found","retryable":false,"truncated":false,"max_results":1000}`.
An unavailable/corrupt store returns the same envelope with `retryable:true`
and a distinct `error`; it never returns a success-shaped empty workout.

Workout migration may use the same `ImportWorkout` method with
`schema_version: 2`. A manifest identifies the operation, stable migration and
source IDs/hashes, canonical workout and `workout_metrics`, total source sample
count, chunk count/hashes and the SHA-256 of the complete compact
`{workout,workout_metrics,samples}` object. Each append carries one hash-verified
sample array and stays below the legacy 256 KiB one-call bound. Powerd accepts
duplicate manifests/chunks without changing counters, rejects changed chunks
as definitive conflicts, and emits `persistence_authoritative:true` plus the
`session_id` only after all chunks, counts, source identity, workout state and
sample data have been verified in a complete persisted readback.

Committed state retains `legacy_source_id`, `source_id`, `source_hash`,
`migration_id`, manifest/total hashes, exact `workout_metrics`, original workout
metadata and the canonical `workout_payload`. `GetWorkoutSamples` returns the
original sample objects in source order as bounded pages with
`next_offset`/`truncated`; fitness uses it to verify the complete hash before
advancing a migration cursor. `GetWorkout` keeps its legacy grouped sample
shape and exposes a first bounded raw page, but a truncated result is never a
complete readback. Recent authoritative history is deduplicated by
`legacy_source_id`, and a different migration key cannot duplicate the same
legacy workout identity.

## Battery capacity provenance

Beluga's nominal cell comes from the booted device tree's first `oppo,hw-id`
word, with `getprop oppo.hw_id` as a bounded fallback: revisions 3/4/5 use
435 mAh and revisions A/B (decimal 10/11) use 300 mAh. The fuel gauge's
`charge_full` remains the preferred learned full capacity, while
`design_capacity_mah` and `capacity_source` report the revision-aware nominal
cell. A legacy saved 430 mAh value without capacity provenance is ignored. If
neither the revision nor a usable fuel-gauge design value exists, health
percent remains unavailable instead of assuming 430 mAh. If revision detection
is unavailable and `charge_full_design` merely equals learned `charge_full`,
the learned mAh value is reported with low confidence and the nominal design
capacity remains unavailable.

### Signals

| Signal | Args | When |
|--------|------|------|
| `ActiveProfileChanged` | `id, name` | Profile switch happens |
| `ProfilesChanged` | none | A profile is added, updated, or deleted |
| `WorkoutStarted` | `type, profileId` | Workout begins |
| `WorkoutStopped` | none | Workout ends |
| `WorkoutStateChanged` | `stateJson: string` | Confirmed transition or five-second metric update |
| `BatteryLevelChanged` | `level, charging` | Battery level changes |

## Building

### Dependencies

- Qt 5.12+ (Core, DBus, Test)
- CMake 3.10+
- Systemd (for service install)

The phone-sync GATT peripheral also requires Qt 5 Bluetooth. Qt 5 does not
expose negotiated MTU changes, so outgoing sync frames use at most 20 bytes
(one framing byte and 19 JSON bytes), which fits the minimum ATT MTU.

### Compile

```bash
mkdir build && cd build
cmake ..
make
```

### Run tests

```bash
cd build
ctest --output-on-failure
```

### Install (on device)

```bash
make install
systemctl enable bolide-powerd
systemctl start bolide-powerd
```

Or through the AsteroidOS Yocto build system:

```bash
source oe-core/oe-init-build-env build
bitbake bolide-powerd
```

## Architecture

```
┌──────────────────────────────────────────────┐
│              D-Bus Interface                 │
│    org.bolideos.powerd.ProfileManager      │
└────────────────────┬─────────────────────────┘
                     │
         ┌───────────┴───────────┐
         │    Profile Manager    │
         │  (JSON load/save)     │
         └───────────┬───────────┘
                     │
    ┌────────────────┼────────────────┐
    │                │                │
┌───┴───┐    ┌──────┴──────┐   ┌─────┴─────┐
│Sensor │    │   Radio     │   │  System   │
│Control│    │  Controller │   │ Controller│
└───┬───┘    └──────┬──────┘   └─────┬─────┘
    │               │                │
┌───┴───┐    ┌──────┴──────┐   ┌─────┴─────┐
│SensorFW│   │ Sync window │   │    MCE     │
│  only │   │   bundles   │   │   D-Bus    │
└───┬───┘    └──────┬──────┘   └───────────┘
    │               │
    └───────┬───────┘
            │
   ┌────────┴─────────┐
   │ Subsystem owner  │
   │   transactions   │
   └──────────────────┘
                     │
         ┌───────────┴───────────┐
         │  Automation Engine    │
         │ (battery/time rules)  │
         └───────────┬───────────┘
                     │
         ┌───────────┴───────────┐
         │   Battery Monitor     │
         │ (ring buffer, predict)│
         └───────────────────────┘
```

## Known Issues

This is a first version. It works but there are things to fix:

- **Screen-on detection**: `screenOn` state isn't wired up yet.
- **TimeWindow sync mode**: Only fires once instead of repeating.
- **Beluga qualification**: SensorFW, step-counter continuity, HR contact quality
  and 300/435 mAh fuel-gauge agreement require on-device runs. They are exposed
  as diagnostics/fault states rather than simulated success.
- **Beluga antenna/accuracy/contact gate**: powerd now reads GeoClue2
  `LocationUpdated` positions and SensorFW pressure, persists only validated
  samples, and reports explicit readback faults/verification state. The physical
  Beluga GNSS antenna/provider/fix accuracy and wearable HR contact gates still
  require on-device qualification.

## License

GPLv3. See [LICENSE](LICENSE).

## Contributing

This is early days. Issues and PRs welcome.

If you're from the AsteroidOS project and want to bring this repo into the org, let us know. We'd be happy to transfer it.
