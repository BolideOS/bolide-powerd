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

The [native functional battery baseline](docs/NATIVE_FUNCTIONAL_BASELINE.md)
records the accepted detached wake/off checkpoint and its reproducible source.
Slow visible wake and worse scrolling remain known limitations, not qualified
performance.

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
- Read-only `GetHealthSummary` aggregation for current steps, latest HR,
  recent movement and the latest accepted sleep-phase record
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

Accepted step signals still commit their samples and cumulative counter
atomically before returning, without adding a timer. The health store retains
its idle SQLite connection after a flush to avoid repeating schema checks and
WAL checkpoints for every step report. WAL uses `synchronous=FULL` so each
commit is synced without relying on connection shutdown; an idle connection
holds neither a transaction nor a suspend lock.

If storage keeps failing, health buffering is capped at 1,024 samples.
Already accepted samples are retained; further readings are refused with
`persistence_fault` and `rejected_samples` diagnostics before advancing their
baselines. The cumulative hardware step delta can be recovered after storage
returns. Shutdown tries SQLite first, then an atomic pending journal in the
same config directory, and reports a nonzero exit for degraded or failed
persistence. Journal replay commits samples, step state and a replay receipt
in one transaction, so an interrupted unlink cannot duplicate data. Unreadable
journals remain untouched and block ingestion. No new recovery timer is added.

Profile updates, including Nightstand's display-only changes on dock/undock,
do not apply base sensor settings over active leases. Powerd reconciles the
leased intervals against the new profile without stopping an unchanged
sensor session; releasing the last lease still restores the base policy.

Background health HR can additionally use `sampling_mode: "ten_minute_burst"`.
That mode is not a ten-minute poll of a cached value: once every ten minutes it
uses an absolute `CLOCK_BOOTTIME_ALARM` wake and a bounded 90-second suspend
hold, acquires `hrmsensor`, accepts a medium/high-quality BPM, stops after a
confirmed five-second no-contact/off-wrist result, or times out after 30
seconds. A wearer who has hardly moved is measured less often: once a burst
has succeeded, ticks are skipped (`hr_burst_skipped_still`, counted in
`hr_still_skips`) while the same-wake step read shows under 30 steps since
that success and it is under 28 minutes old. Misses, the first burst after
boot, step faults, fast cadence and workouts always measure. A watch that
reports confirmed `no_contact`/`off_wrist` twice in a row (on a table or
charger) is probed less often: ticks are skipped
(`hr_burst_skipped_off_wrist`, counted in `hr_off_wrist_skips`) until 20, then
40, then 60 minutes after the latest miss, while the same-wake step read shows
under 30 steps since it. A step counter that has reported nothing since boot
(`step_counter_not_reported`) counts as zero steps for both back-offs; any
other step fault keeps the ten-minute cadence. A screen wake, a success, any
other kind of miss, 30
steps or a workout ends the back-off. The RTC alarm still fires every ten
minutes; only the sensor burst is skipped. The
alarm and lease are demand-gated; unavailable wake or wake-lock
support produces an explicit diagnostic. The captured source observation,
quality, backend, sequence, attempts and retries are persisted. Existing
health rows remain readable without those metadata fields, and a failed window
is stored as `hr_miss` instead of being reported as a sample.
Early no-contact shutoff requires a current-session SensorFW signal observation;
cached properties and pre-attempt signals cannot confirm it. Without that
observation, the existing bounded deadline records `contact_unconfirmed` without
retrying or changing the ten-minute cadence. Misses retain their boot identifier,
attempt start and last observation provenance; the same observation and last
attempt fault are available in health diagnostics.
Alarm delivery uses an `EPOLLWAKEUP` event queue to keep suspend inhibited
between kernel expiry and the Qt callback. The callback transfers protection
to the existing bounded capture hold and drains the queue; no guard remains
while waiting for the next alarm. Production wake clocks require
`CAP_BLOCK_SUSPEND`, with an explicit fault if unavailable. Diagnostics expose
the delivery guard and armed boottime deadlines; bounded audit entries record
delivery phase and lateness.

Lifecycle requests for background work keep a needed warm user session without
requesting a panel wake. A compatibility transaction carries `display=preserve`
only when display state is known off and there is no UI or physical-wake demand.
Interactive or unknown-state requests carry `display=on`. The lifecycle consumer
must be updated in the same image; older requests retain their display-on behavior.
When a ready native renderer already handles the physical wake, its compatibility
recovery carries `display=preserve` too. Restoring user readiness must not issue a
second panel wake that can overtake a subsequent physical off. Legacy and
unavailable-renderer wake recovery still request display-on.
Timed alarm-queue updates protect suspend only when either next-event field
is the imminent-alarm sentinel `1`. Empty or future queues do not acquire a
hold. The bounded sixty-second alarm-UI guard is released when the last
imminent sender clears its queue or disconnects; one sender cannot release
another sender's guard.
CPU keepalive sessions likewise belong to the requesting D-Bus sender and
context. Each has its own sixty-second kernel timeout; stop and disconnect
release only that session's hold. Completed work no longer waits for a shared
keepalive timeout, and a release failure is reported rather than acknowledged
as success.
DSME's `req_cpu_keepalive_wakeup` is only a five-second RTC-to-client handoff,
matching the [pinned MCE contract](https://github.com/sailfishos/mce/blob/51135ea73ae162ec7708415801505e10a6f3fe5f/modules/cpu-keepalive.c).
It does not grant a full minute merely because an RTC wake occurred. Clients
needing longer work retain their separate CPU keepalive sessions; imminent
alarm guards, alarm UI leases and health capture holds are unchanged.
Legacy input-policy leases wait for verified touch activation before succeeding.
Native panel wake remains independent of pending touch activation.
Display diagnostics expose whether native inactivity is armed, whether its
timer is active and its remaining milliseconds, alongside operation and lease
state. These are query-time diagnostics, not continuous tracing or polling.

An explicit no-contact/off-wrist, timeout or stale-sample miss is not retried
in the same ten-minute window. The next absolute ten-minute alarm stays
scheduled, so the watch attempts one bounded HR capture every ten minutes and
spends the remainder in suspend. Transient backend failures that end an
attempt early (restart, lease loss) retain the single retry. An attempt that
used its whole 30-second capture window, such as a sensor stuck below the
accepted quality, is a final miss: a retry would only add a 15-second idle
hold with the sensor off plus another window of wake time. Active workout HR is
unchanged. `hr_burst_complete`, `hr_burst_missed` and `hr_burst_retry` audit
entries carry `attempt_elapsed_ms` so wake time per burst can be read back.

### Adaptive activity-gated health sampling

The optional `activity` health setting uses the dedicated hardware step
counter as the sole continuous motion source and keeps idle HR at ten minutes.
It never emulates a step counter and never starts a continuous raw accelerometer
stream in idle or sleep.

#### Verified platform facts

- Android non-wake sensors do not wake the SoC. Wake-up sensors can wake it
  when a batch/FIFO expires, and FIFO overflow while suspended drops the oldest
  entries ([suspend-mode semantics](https://source.android.com/docs/core/interaction/sensors/suspend-mode)).
- A positive maximum report latency can let a qualified sensor HAL retain
  samples in hardware while the AP sleeps; zero requests immediate delivery,
  and wake/non-wake requests cannot share a FIFO. The retained last on-change
  step event is distinct from continuous emulated activity
  ([batching](https://source.android.com/docs/core/interaction/sensors/batching)).
- The step counter is cumulative, low-power, on-change and non-wake;
  significant motion, stationary/motion and off-body are separate HAL
  primitives
  ([sensor types](https://source.android.com/docs/core/interaction/sensors/sensor-types)).
  A stock accelerometer capability does not prove that Beluga exposes those
  low-power primitives.
- Sensor stacks merge requests to the highest rate and shortest latency, which
  requires one arbiter
  ([sensor stack](https://source.android.com/docs/core/interaction/sensors/sensor-stack)).
- Beluga's 4.9/vendor SensorFW path has not qualified modern IIO watermark/FIFO
  support or a non-wake accelerometer capability. Android's BMA400, Wear OS
  passive-monitoring and Zephyr examples are architecture evidence, not proof
  of a Beluga feature or current.

These facts do not establish a Beluga FIFO, a Beluga wake-current budget or any
sleep-stage accuracy. Activity classification only grants a bounded lease; it
is not ground truth.

Backends expose an explicit motion-gate capability and a cached reading rather
than letting policy infer suspend behavior from the presence of an
accelerometer. A gate is usable only when it is hardware resident, explicitly
low-power qualified, retained while APSS is suspended, identifies a hub event,
hub batch or hardware-resident source, and supplies a fresh bounded-age
reading. Unknown, stale, source-mismatched and AP-delivered raw capabilities
fail closed to the ordinary ten-minute HR path. SensorFW and the sysfs
fallback identify their current accelerometer as `ap_raw` and do not qualify
it for this gate.

#### Calibrated implementation proposals

The following are initial policy choices for the Beluga candidate, serialized
for measurement rather than claims about universal physiology:

| Proposal | First candidate |
| --- | --- |
| Idle HR | Remain at the existing 600-second `ten_minute_burst` wake. |
| Continuous evidence | Use dedicated SensorFW step deltas only. One-minute bins exist only when real step events arrive; otherwise a coarse delta is evaluated at the existing 600-second recovery wake. |
| Entry | Require fresh evidence no older than 90 seconds and either 8/10 completed one-minute bins at 60+ steps/min, one 900-step ten-minute window, or two consecutive 600-step windows. |
| Contact gate | Promote only after a fresh real SensorFW HR signal has the expected source/session and contact-quality fields. Property-only reads and fabricated samples never qualify. |
| Active HR | Re-arm at 60 seconds with a bounded per-capture lease. Renew the five-minute active state only with at least 2/3 recent bins at 40+ steps/min; three bins below 20 steps/min or an expired hold returns to 600 seconds. |
| Ambiguous motion | With at least 150 fresh step deltas on an already-held 600-second HR wake, accept a fresh qualified hub/hardware-resident gate snapshot at most four times/hour. AP-raw, unavailable, stale or source-mismatched evidence cannot acquire an accelerometer lease and falls through to the ordinary HR capture. |
| Fail closed | A restart, step-counter decrease/reset, accelerometer/backend or lease failure, low battery, charging, or HR miss expires fast mode. No-contact does not cancel the next ordinary ten-minute capture. |

No configuration adds a standing timer in idle. The continuous step lease is
already part of the health policy, and the legacy `accelerometer_interval_ms`
and `burst_duration_ms` keys remain parse-compatible but are ignored for
adaptive gating. No adaptive accelerometer lease exists. A 60-second alarm is
armed only after sustained evidence plus confirmed contact. The live run must
separately measure AP-awake and PPG-on time, extra wakes, APSS/XO-off
residency, false activity, off-wrist behavior and lease cleanup.

Samsung documents “Every 10 minutes while still” and sustained-activity product
behavior ([HR precedent](https://www.samsung.com/au/support/apps-services/monitor-heart-rate-samsung-health/),
[auto-workout precedent](https://www.samsung.com/us/support/answer/ANS10003306/)),
but this is product precedent rather than a standard or Beluga optimum.

Raw motion alone is never called sleep, workout or off-wrist success. Wrist
actigraphy has limited sleep specificity
([Marino et al., 2013](https://pmc.ncbi.nlm.nih.gov/articles/PMC3792393/)),
and Apple's sleep-stage evidence depends on continuous high-frequency
accelerometry
([Apple Watch sleep model](https://www.apple.com/health/pdf/Estimating_Sleep_Stages_from_Apple_Watch_Oct_2025.pdf)).
The candidate supports only coarse future trends or prompts and does not claim
sleep stages.

The sensor hub of a watch with `McuHistorySync` is a better witness: it scores
each minute from motion and pulse by itself, also while Linux is off in BAND
mode. `SleepNights` turns those minutes into one `sleep_session` record per
night: sleep with less than 90 minutes awake in between is one night, and less
than three hours asleep is not a night. The hub tells light from deep sleep and
has no REM state, so `rem_minutes` stays `0`. The records are kept as long as
the samples and are read like imported ones.

`GetHealthSummary`'s `sleep` block reflects that honesty constraint. When a
`sleep_session` record exists for the day it is used verbatim
(`source: "sensor_hub"` or `"legacy_import"`). Otherwise powerd looks at the last ~20 hours of
its own `movement` samples (the same still/active classification from the
HR-wake movement burst above) inside a generous 21:00-11:00 local "night
window", and reports the best-scoring run of mostly-still slots
(`source: "local_estimate"`): `start`/`end`/`duration_minutes`,
`still_minutes`, `awake_minutes` (restless slots inside the run) and a
`quality_score` (0-100, percent of the run spent still). It never invents
`deep_minutes`/`light_minutes`/`rem_minutes` — those stay `0` since no signal
backs them — and never gates on HR trend or screen-off (no screen-state
metric is available to this estimator). With fewer than 6 movement samples in
the lookback, or no run reaching 60 minutes at a 60%+ still ratio, it reports
`available: false, source: "none"` rather than a fabricated session.

```json
{
  "enabled": true,
  "heart_rate": {
    "enabled": true,
    "sampling_mode": "ten_minute_burst",
    "cadence_seconds": 600,
    "skip_when_charging": false
  },
  "steps": {
    "enabled": true
  },
  "activity": {
    "enabled": true,
    "diagnostics": false,
    "accelerometer_interval_ms": 40,
    "burst_duration_ms": 10000,
    "active_hr_cadence_seconds": 60,
    "fallback_window_steps": 900,
    "fallback_consecutive_window_steps": 600,
    "fresh_step_evidence_seconds": 90,
    "probe_minimum_steps": 150,
    "renewal_steps_per_minute": 40,
    "renewal_window_minutes": 3,
    "renewal_minutes_required": 2,
    "low_steps_per_minute": 20,
    "max_probes_per_hour": 4,
    "sleep_movement_enabled": true,
    "movement_burst_duration_ms": 3000
  }
}
```

In `ten_minute_burst` mode, `heart_rate.cadence_seconds` must be one of
`300, 600, 900, 1800, 3600` (5/10/15/30/60 minutes); any other value is
rejected and the default stays `600`. `heart_rate.skip_when_charging`
(default `false`) skips that wake's HR capture entirely while charging — no
sensor lease is taken and an `hr_burst_skipped_charging` audit event is
recorded — since HR while plugged in and stationary is rarely useful and the
UI can surface the unchanged "off wrist"/"still" skip reasons the same way.

`activity.sleep_movement_enabled` (default `true`) piggybacks a short
accelerometer burst (`activity.movement_burst_duration_ms`, default 3000 ms,
clamped 1000..10000) onto every existing periodic HR wake — it adds no new
wakeup, timer or lease outside that window. The accelerometer is held only
for the burst duration, classified with the same `ActivityClassifier` used
for adaptive-HR motion detection, and reduced on-device to one `movement`
sample (`still`/`active`, never raw accelerometer data) written through the
normal flush path. `GetHealthData("movement", from, to)` and
`GetHealthLatest("movement", count)` read these samples back; a
`GetHealthData("consumption", from, to)` series records `charge_counter_uah`
deltas and wake counts/sources at the same wake windows (also with no new
wakeups) for after-the-fact per-feature consumption analysis. Each
`consumption` sample also carries `hr_outcome` (`attempted`,
`still_backoff`, `off_wrist_backoff` or `charging_skip`) plus running
`hr_still_skips`/`hr_off_wrist_skips` counters, so a 10-minute HR tick that
the still/off-wrist back-off silently skips — which otherwise leaves no
`hr`/`hr_miss` row at all — stays diagnosable from `health.db` alone.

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
ownership. `sampling.heart_rate` supports `mode: "profile"`, `"ten_minute_burst"` or
`"off"` plus optional `interval_minutes`/`interval_ms`;
`sampling.step_counter` takes `"profile"` or `"off"` and carries the step drain
interval, and
`features.dedicated_step_counter` declares the independent hardware counter.
PowerProfile defaults to `profile` with zero intervals and the feature false
for older/custom JSON, while the Normal (`week`) profile is explicit:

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

`mode: "off"` is a profile *policy*, not a rewrite of the user's health
settings. While the active profile has heart rate `off`, background HR (with
HRV/SpO2) is not sampled; with step counter `off`, steps are not logged.
`health_settings.json`, `GetHealthSettings`, `SetHealthSettings` and
`HealthSettingsChanged` keep reporting what the user saved, so switching back
to a profile that allows the sensor restores it with no re-configuration.
`GetCurrentState().health` reports `profile_heart_rate_allowed` and
`profile_steps_allowed`. A workout derives its own sampling from the mapped
profile's sensors and is unaffected by this overlay. A workout whose profile
records heart rate as `high` samples every second; `medium` and `low` keep
their intervals, and hikes use 15 s moving / 60 s stationary.

Profiles may carry an optional display-only `description` string, returned by
`GetProfiles` for the power-mode pickers. Built-in profiles saved without one
get the canonical text on the next start.

### Daily steps

Health step tracking acquires `stepcountersensor` directly and never enables the
raw accelerometer or gyroscope. SensorFW's lease-scoped standby override keeps
this channel active when the display blanks. It does not keep the CPU awake.
A deferred read after a normal screen wake drains the cumulative counter
without adding a wake just to read it. It commits new step deltas and their
counter baseline immediately rather than waiting for the background flush.
SensorFW relays each timestamped `StepCounterChanged` event over D-Bus; powerd
subscribes to the active session and commits a changed counter/delta atomically
on that real event. In the default Week policy, the ten-minute recovery read
commits before HR acquisition on the same wake as the ten-minute HR burst;
the HR sample or terminal miss stays in RAM while the screen is off. It is
written when the screen wakes, or on the existing health wake once an hour,
whichever comes first; with the screen on it commits at once so the UI sees it.
That hourly check does not add a suspend wake. A crash can lose at most about
one hour of screen-off readings; step-counter changes still commit immediately.
There is no
separate step timer or deferred five-minute health wake. Other health modes
retain a ten-minute recovery fallback. The periodic/read-on-wake path is not
the only delivery mechanism. The dedicated step lease renews only on the
existing ten-minute health wake and uses a 30-minute TTL, so one delayed or
missed coalesced read cannot create a sensor-off gap or add a new idle wake.
The initial zero-count, zero-timestamp
cache is not a hardware observation. The cumulative counter, raw hardware counter, observation time and local day
are persisted in the existing health database. On restart, the next counter
reading is diffed from that raw baseline without treating a reboot reset as
lost history. A backwards hardware movement is retained as a `steps_reset`
event while its positive post-reset count is carried into the cumulative
counter and stored as a normal step delta. Older rows migrate with an
unknown raw baseline and preserve their cumulative value. Step deltas and both
counter states commit together, so a failed baseline write cannot acknowledge
the delta.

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
and lease manager replay their validated demand. The canonical HR and step
plugins are lazy-loadable once the manager endpoint is ready, so a clean owner
restart does not depend on another client loading them first. A real
`loadPlugin`/session/socket failure remains explicit and never fabricates
availability. While the bundle is inactive or SensorFW is not ready, the
router reports `backend_not_ready` and sensor leases are rejected. The active
daemon never silently falls back to the sysfs backend.

This reattachment boundary recovers discovery and sessions after D-Bus owner
replacement; it does not claim to repair SensorFW's own initial event delivery
or change its socket/protocol.

The canonical SensorFW channels are `hrmsensor` and `stepcountersensor` (with
D-Bus interfaces `local.HrmSensor` and `local.StepCounterSensor`). Beluga
HR/steps remain explicitly unverified if the actual plugin/session/socket
transaction fails; powerd does not simulate data or read an unrelated sysfs
node.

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

Display settings are applied by `DisplayController`. Stock-capable boots can
still use the MCE adapter; Beluga native boots use the compositor/panel backend
and the same verified state machine for display and touch leases. Radio,
audio, sensor and GNSS services are owned by the corresponding
dependency bundle transaction.
An explicit wake or touch lease request holds UI demand while it is queued,
so Week cannot undo its display-on before the touch hardware has settled.
The pending demand ends with the request; an applied lease retains demand
only until release or expiry.
Lifecycle lease renewal runs only while a demand is active or a lease-file
write needs retrying. Inactive leases are written when their state changes,
not every 30 seconds; active leases still expire if the daemon stops.

CPU policy changes verify required core_ctl and CPU-online writes by readback.
A partial failure reports an unknown applied core count (`-1`) and an error,
rather than claiming success. Interaction boost is refused while the prior
core policy is unverified, so its restore cannot silently substitute auto mode.

### Kernel charger observation

The daemon starts a kernel-filtered power-supply observer by default. Set
`BOLIDE_POWERD_CHARGER_OBSERVER=0` to disable it. It uses BatteryMonitor's
discovered battery and charger supplies and listens for Linux `power_supply`
change/removal uevents for those exact device paths. On Beluga, the
[pinned SMB2 driver][beluga-smb2] calls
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
On valid charger or capacity/status events, the monitor coalesces into one
authoritative sysfs read after 250 ms so charging and UI state update without
MCE heartbeat polling; no read is made for malformed or unrelated events. The
observer is not a charger-safety replacement and creates no poll timer,
periodic wake, display action or wake lock. A kernel socket filter drops
unrelated uevents before delivery, and each notifier callback handles a
bounded batch.

### Native renderer handoff and MCE compatibility

On Beluga, `BOLIDE_NATIVE_DISPLAY=1` selects the authoritative
`RendererDisplayBackend`; it never falls back to MCE after selection. The
backend uses powerd's shared system-bus connection and defers startup until
powerd owns `org.bolideos.powerd`. It requests
`AcquireDisplayControl(bool traceWake) -> bool` on
`org.bolideos.Compositor.Power1`, then uses Lipstick's existing `setUpdatesEnabled(b)` method. On Beluga, the
matching MDSS framebuffer is required at native startup. Wake performs
`FBIOBLANK(UNBLANK)` before enabling compositor updates; blank disables
compositor updates and waits for acknowledgement before
`FBIOBLANK(POWERDOWN)`. If acknowledgement is lost after MDSS entered LP1 or
LP2, powerd force-completes and verifies framebuffer state zero instead of
leaving a visually lit panel in a permanent renderer fault. Lipstick remains
the only hwcomposer writer.

Wake or blank is verified by reading the single matching Qualcomm MDSS
framebuffer's `show_blank_event`: driver values `1` and `0` mean fully on
and off; LPM, unreadable and ambiguous nodes do not verify either. The
driver state is not optical first-frame proof. The panel reader and board
control callback are separate from the D-Bus transport so other displays can
supply their own readback and power primitive.
Only on/off is supported; enabling AOD, gesture policy, inhibition or touch
leases is rejected. There is no polling or automatic replay after a fault.

The same unique connection may own `com.nokia.mce` after the grant as a
compatibility service. A foreign MCE owner revokes native control. Missing
capability, denial, ambiguous acknowledgement, owner loss or conflict fail
closed, while an initially missing renderer remains a bounded startup retry.
After a daemon exit, a replacement must explicitly acquire a fresh grant as
the current powerd name owner, after the former unique connection has gone.
Legacy writes remain denied during that gap. Foreign-MCE conflicts still
latch closed; name transfer while the former connection is alive is denied.
`MceCompatibilityBridge` serves the libmce-qt/Lipstick display, battery,
charger, config, radio and touch-lock methods and signals. Synthetic
battery/charger writes are denied. Generic display-on requests use the
native seven-second inactivity policy; Voland display demand and explicit
blanking-inhibit/notification requests retain bounded visual leases.

Native display transitions never wait for a touch job or for systemd, so the
screen can be switched off and on again in quick succession. A seven-second
inactivity timer starts after a physical wake or explicit display demand, not
from the initial boot readback. Notification/alarm compatibility, charger
and explicit display leases prevent blank until bounded expiry or release.
Compositor process replacement is re-granted on the same exclusive powerd
connection after a bounded owner preflight. Timed wake events
acquire a 60-second wake lock, and physical button wake emits the existing
alarm `powerkey` feedback signal. A physical button press while the display
is already on requests a verified native blank at once, even while an app holds
a display lease, instead of another wake. The other buttons of a watch can
open something instead; see [Buttons](#buttons).
Touchscreen/pointer edges extend an already armed inactivity window while the
display is on, but never wake a powered-off display.

A blank that fails or times out is owed, not forgotten: a blank watchdog
re-issues it with a growing delay (3 s up to 30 s, 10 s while the backend is
down) until the panel reads off, and an inactivity timer that fires while a
foreign operation is queued restarts after 1 s instead of being dropped. The
watchdog never blanks a display whose inactivity was not armed, so a boot-on
panel is untouched. Internal Display operations time out after 30 s. Display
diagnostics report `blank_owed`, `blank_watchdog_active`, `blank_reissues`,
`blank_failures` and `last_blank_failure`.

A workout start whose required subsystem reports a permanent degraded state
(`gnss-provider-not-installed`) fails at the next subsystem poll with
`faults.start = subsystem_unavailable` and rolls the profile back, instead of
waiting out the 120 s transaction deadline. Other degraded reasons keep the
normal retry behavior. Selecting a power profile that merely needs such a
subsystem (any GPS profile, including Workout) does not fail the profile
transaction: the unavailable subsystem stays `degraded`, the rest of the
profile (sensors, audio) applies, and later profile switches are not
rejected as transitioning. A stop that waits for an async profile restore reports
`profile: restore_failed` only while the restore is pending; the fault is
cleared when the stop completes. A modem that audio holds live (the Q6 and
rmt_storage are shared with the ADSP stack) is not stopped while audio is
running, so a profile switch no longer fails with
`startup:modem:stop-submission-failed`. The 30 s sensor-lease renewal while a
workout start waits in `lease_verification_pending` is guarded against
re-entry: `renewLease` emits `leasesChanged`, which re-enters
`advanceStartTransition`, and that used to recurse until powerd overflowed its
stack.
The native evdev reader acquires a two-second kernel suspend hold before
posting a physical press to Qt. The renderer acquires a fifteen-second hold
before panel control and renews it every five seconds only while the panel
is powered. Verified blank readback releases it; framebuffer recovery retains
it through the bounded post-blank check. Fault or owner loss stops renewal,
and kernel expiry prevents a daemon failure from leaving an indefinite hold.
Display inactivity and visual-lease expiry still determine when blanking occurs.
Native display, HR and compatibility holds share the kernel's nanosecond
timeout encoding; timed compatibility wake requests now actually last sixty
seconds rather than sixty microseconds.
The native backend runs no touch job. The kernel reads the touch controller's
easy-wake flag only when the controller goes to sleep, so powerd sets or clears
it, as tap to wake asks, in process right before each panel-off request; a
failed write is logged and the panel still goes dark. Touch jobs, with their
250 ms retry, exist only for the legacy MCE backend.

On this backend tap and tilt to wake are two choices for the whole watch, not
part of a profile. `SetDisplayPolicy` stores them in `wake-gestures.conf` in
the configuration directory, both default to off, and `GetDisplayState` reports
`wake_gestures_supported`. A gesture only ever lights a dark panel. A tap
arrives as `KEY_WAKEUP` from the touch driver, which also leaves a made-up
finger down; powerd writes the missing lift into the input node. A lift of the
wrist arrives from SensorFW's `wristgesturesensor` (a wake-up sensor), which
runs, with the sensor services it needs, only while tilt to wake is on.

`BOLIDE_NATIVE_WAKE_TRACE=1` requests the opt-in frame callback during the
native grant. Beluga key devices are clocked with `EVIOCSCLOCKID(CLOCK_MONOTONIC)`;
an unsupported ioctl falls back to monotonic receipt time. One in-memory
trace carries physical input, queued lifecycle demand, renderer dispatch,
renderer acknowledgement, MDSS readback and compositor `frameSwapped`
timestamps. `GetCurrentState().display.native_wake_timing` exposes bounded
microsecond deltas with no synchronous logging or idle polling. The trace
retains up to four previous wakes, so reconnecting USB cannot erase the
preceding physical wake measurement.
The frame signal is internal queue/present instrumentation only; optical capture of
the first visible watch face remains the acceptance endpoint.

### Native cutover ownership

| Path | Current owners and cutover blockers |
| --- | --- |
| Button to visible face | Powerd's evdev worker latches demand, requests the granted renderer and verifies the panel. Optional monotonic/frame diagnostics are bounded instrumentation, not optical proof. |
| Blank, touch and suspend | `DisplayController` sets the easy-wake flag to match tap to wake before blank, and the suspend helper waits for native powerd/compositor readiness without restarting MCE. |
| Charger, battery, USB and safety | Kernel power-supply uevents refresh canonical battery state and the compatibility bridge publishes libmce-qt notifications. DSME, Android USB/pm-service and timed remain active. |
| Alarms | Timed remains the RTC/alarm owner. Timed wake events acquire a bounded wake lock and the alarm presenter's display request acquires a visual lease. |

Qualification still has to prove no MCE daemon on cold boot, same-owner MCE
compatibility, physical wake/blank, touch, charger, low-battery, alarm,
compositor recovery, suspend and the 770 ms external visibility ceiling.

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
externally. Record median, tail and worst time. The native candidate must meet
150 ms from physical press to visible face; battery-only work separately
preserves the 770 ms ceiling. A D-Bus request/ack or a frame queued to the
display cannot be the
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
| Normal (`week`) | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Fresh install default: daily steps and 10-minute health HR use explicit leases |
| Steps only | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Counts steps through the hardware counter; background HR is off |
| Time only | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Off | Just the clock: background HR and step logging are both off |
| Workout | Med | Med | High | Off | Off | High | On-Demand | Low | Continuous | On (manual) | Off | Off | Training with GPS, altimeter, HR and motion sensors; map workout types to it |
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
Settled empty owners are removed from both requirement maps and their reason
cache, without removing newer in-flight demand. Empty-demand refreshes during
startup do not prevent initialization; failed reconciliation still receives
bounded retries even without an owner entry. Shutdown stops sync producers
while their lifecycle dependencies are still alive, and cross-component
callbacks use receiver-bound lifetimes.
Cancelling an in-flight start remains pending until that worker finishes and
the latest demand is reconciled, so display blanking cannot overtake touch work.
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

Each settled transaction used to re-observe every known bundle (a `status`
call plus `systemctl is-active` per bundle, and `bolide-subsystemctl` itself
forks many helpers), so every sensor lease acquire or release cost about 14
process spawns. A bundle that is not touched by the transaction now reuses its
last verified observation: an unwanted, unapplied bundle whose cached state is
a verified stop for up to 30 minutes, and a wanted, applied bundle whose cached
state is a verified start for up to 2 minutes. The cache never covers the first
(unsettled) transaction, a sensor reset, the touch-only fast path, or any
bundle that is degraded, faulted, unknown or being started or stopped. A bundle
changed outside powerd is therefore noticed at the next transaction after those
windows. `bolide-subsystemctl` also skips rewriting `<bundle>.state` and its
journal entry when the state and reason are unchanged.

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
  "indoor_run": "health_indoor",
  "outdoor_run": "health_outdoor",
  "outdoor_walk": "health_indoor",
  "cycling": "health_outdoor",
  "hike": "hike_balanced",
  "ultra_hike": "ultra_saver_outdoor",
  "swimming": "health_indoor",
  "strength": "health_indoor",
  "yoga": "health_indoor",
  "other": "health_indoor"
}
```

Runs, rides and hikes use GPS. A walk counts steps and heart rate without it,
like the indoor sports.

Settings and the fitness app let the user pick a profile per workout type
(`SetWorkoutProfile`) from `GetWorkoutProfileChoices`: a short list, named by
whether GPS is on, with the heart-rate and GPS interval each one runs, followed
by any other profile already in use and any the user made. A saved choice is
never replaced; the canonical mapping only fills types that have none.

A workout whose profile has heart rate off (Normal) keeps the everyday
measurements running. Any other workout replaces them with its own.

Workout identifiers are exact. `hike` is mapped to `hike_balanced`; powerd does
not normalize `hike` to `hiking` or accept `hiking` as an alias.

## Battery protection (charge limit)

`BatteryMonitor` can hold the charger input off to keep the cell below 100 %.
`SetChargeLimitPercent(50..100)` and `SetChargeLimitEnabled(bool)` on
`org.bolideos.powerd.ProfileManager` configure it; the UI maps 100 % to
disabled. While the charger is connected and the level is at or above the
limit, powerd writes `1` to `/sys/class/power_supply/battery/input_suspend`.
It writes `0` again once the level is at or below limit − 2 (hysteresis),
when the limit is disabled, and at shutdown. A `1` left behind by a crashed
powerd is cleared at start when the limit is off, or adopted by the limit
logic when it is on. The setting persists in the powerd settings file.
`GetCurrentState().battery` reports `charge_limit_enabled`,
`charge_limit_percent` and `charging_paused`, and `ChargeLimitChanged` fires
on changes.

## Bedtime Power Saver (BAND) schedule

Inside a bedtime window the watch can power the application processor off
(BAND) and let the RTC wake it. powerd owns the schedule, the decision and the
request; a separate root helper (`/usr/libexec/bolide-band-enter`, started as
`bolide-band-enter.service`) does the power-off, and
`/usr/libexec/bolide-band-exit` runs on the way back up. This is rung D0 of
the plan in `POWER_SAVER_MCU_PLAN.md` §2.13.23.D plus the window entry.

**Policy** (persisted in `band-schedule.json` next to the other powerd
settings; a missing or unreadable file means the defaults, which make this a
default night mode: switched on, 22:00 to 08:00, and the user can turn it off
in Settings): `enabled` (default true),
`bedtime_minute` (default 1320 = 22:00) and `wake_minute` (default 480 =
08:00), local minutes since midnight 0..1439, and `min_battery_percent`
(default 10, accepted range 5..90). `heart_rate` (default false) keeps
recording heart rate while the AP is off; it only matters on a watch whose MCU
has the BAND heart rate patch (`heart_rate_supported`, below).
`tilt_to_wake` (default false) lets a wrist lift light the BAND face; off, only
the side button does. A window whose
wake time is before its bedtime runs past midnight; the two may not be equal.
`idle_before_enter_s`
(default 600) lives only in the state file. Boundaries follow the local wall
clock, so a window is 7 h long on a spring-forward night and 9 h on a
fall-back night, and a clock change recomputes them.

**Timers.** With `enabled=false` powerd arms nothing for BAND. Enabled, there
is one one-shot `CLOCK_REALTIME_ALARM` timerfd (`TFD_TIMER_ABSTIME |
TFD_TIMER_CANCEL_ON_SET`, no fd while disarmed) at the next bedtime, re-armed
after a clock change, and inside the window one more at the end of the idle
wait. Nothing polls. The controller only listens to signals powerd already
has (display state, leases, charger, battery level, alarm list), queued so the
display wake and off paths do no extra work.

**Entry.** Inside the window, the idle wait starts once the display is off,
no lease is held and no charger is present, and runs `idle_before_enter_s`
(measured on the boot clock, so a clock change cannot stretch it). Display
on, a lease or the charger cancels it; it starts again when the watch is quiet
again. If powerd starts, or the policy changes, inside the window, the window
is treated as having just started. After the RTC woke the watch inside the
window (a user alarm, or the longest BAND ran out), the wait is at most 120 s
instead, so a handled alarm does not leave the watch up for ten minutes. At
the end of the wait every veto is
checked again; a veto that is present then waits for the next event instead of
retrying. An entry is not started when less than 45 minutes of the window
would remain at the end of the wait.

Vetoes, reported as ids in `GetBandSchedule().vetoes`: `charger` (online *or*
present on any charger supply, so a docked watch held by the 95 % charge limit
counts), `display_on`, `lease` (any ui, workout, sync, audio, settings,
communication or pairing lease, or an unreadable lease file), `alarm_soon` (a
user alarm within 360 s, or an alarm whose time cannot be read), `rtc_invalid`
(clock earlier than the build date), `battery_low` (below
`min_battery_percent`, or unknown), `helper_missing` (the helper, or its unit
file, is absent or not executable), `window_too_short` (under 45 min to the
wake epoch; window entries only), `exit_hook_missing` and `suppressed` (window
entries only). The `alarm` lease kind is not a veto: the next alarm is
handled by the wake epoch instead.

**Wake epoch** `E = min(window end, next user alarm − 120 s, now + 25200 s)`,
never nearer than `now + 240 s`. The next alarm time comes from
`com.nokia.time` `get_alarm_triggers` on the system bus, refreshed on
`alarm_triggers_changed` and `alarm_present_changed`; when an alarm exists but
its time cannot be read, the entry is vetoed as `alarm_soon` rather than
guessed.

**Request file.** To commit, powerd writes `/run/bolide/band/request`
atomically (temp file and rename), exactly:

```
issued_unix=<epoch>
expires_unix=<issued + 60>
wake_epoch=<E>
reason=<window|manual>
hr=<0|1>
tilt=<0|1>
```

`tilt` is `tilt_to_wake`, always written: the helper sends the MCU's lift-wrist
switch (frame 372) in both cases, and the exit hook turns it back on after a
window entered with `tilt=0`, because normal mode uses the same switch. `hr` is
written only when `heart_rate_supported` is true (see below): the helper
then sends the MCU's heart rate switch (frame 372 `SET_SWITCH_CMD`) between the
battery 372 and the BAND 375, and the exit hook turns it back on after a window
entered with `hr=0`, because the MCU has one persisted switch for NORMAL and
BAND (`POWER_SAVER_MCU_PLAN.md` §2.13.33). Without `hr` the MCU's switch is
left alone. Then powerd runs the equivalent of `systemctl start --no-block
bolide-band-enter.service`. The last entry (entry epoch, `E`, reason) is saved
before the helper starts, so it survives the power-off. The helper writes a
single reason line to `/run/bolide/band/abort` when it refuses; the file is
absent when it succeeded or never ran. powerd removes a stale `abort` before
launching. A line there, a failed unit, or a unit that finished without
powering the watch off (checked once, 90 s after the launch) sets
`state=failed`, puts the line in `last.detail`, removes the request and backs
off at least 30 minutes inside the same window (an automatic entry only; a
manual one is not retried). A unit that is still running is `entering`: the
helper powers the AP off, so powerd never sees a success.

**Suppression.** On start powerd reads the tail of
`/var/lib/bolide-power-saver/exit.log` (`<epoch> PASS ...` / `FAIL ...`
lines from the exit hook). The hook does not log why the watch woke, so the
cause is inferred: a boot at or after `wake_epoch − 180 s` is `rtc`; an
earlier one is `charger` if a charger was present, else `key` (an explicit
`cause=rtc|key|charger` token in the line is honoured). A `key` or `charger`
exit suppresses re-entry for the rest of that window (`state=suppressed`); an
`rtc` exit does not. `CancelBand` on an automatic entry also suppresses the
rest of that window. A manual `EnterBand` ignores suppression.

**D-Bus.** `GetBandSchedule()` returns:

```json
{"available":true,"enabled":true,"bedtime_minute":1320,"wake_minute":480,
 "min_battery_percent":10,"heart_rate":false,"heart_rate_supported":true,"tilt_to_wake":false,
 "state":"disabled|armed|waiting_idle|entering|failed|suppressed",
 "next_entry_epoch":0,"next_wake_epoch":0,"vetoes":["lease"],
 "last":{"entry_epoch":0,"wake_epoch":0,"reason":"window|manual|unknown",
         "exit_cause":"rtc|key|charger|unknown","hook":"pass|fail|unknown",
         "detail":""},
 "estimated_percent_per_hour_min":0.06,
 "estimated_percent_per_hour_max":0.31}
```

`available` means the helper, its unit and the exit hook are all installed;
without the BAND controller the answer is `{"available":false}`.
`heart_rate_supported` is true when `/var/lib/bolide-power-saver/band-hr-ok`
exists: the marker for a watch whose MCU firmware was patched and proven to
record heart rate in BAND (`POWER_SAVER_MCU_PLAN.md` §2.13.31, §2.13.32); it
is not part of the image, so it is recreated by hand after a reflash.
`next_entry_epoch` and `next_wake_epoch` are 0 when not applicable.
`SetBandSchedule` takes a JSON object with any of the five policy keys
(`{}` is a no-op that returns true; a change of `heart_rate` alone takes effect
at the next entry and does not reset a cancelled window or the idle wait). `EnterBand("manual")` uses `E = now +
600 s`, `"manual:900"` sets the seconds (clamped to 240..25200); it skips the
idle wait and `window_too_short` but no other veto. The estimates are the
plan's measured range, not a prediction.

`BandScheduleChanged` fires when the policy, the state (waiting for idle and
armed count as one), or the last entry changes. It does not fire for vetoes or
the idle-wait time, which move with every screen wake; call
`GetBandSchedule` when showing them.

**Not done:** syncing inside BAND, the idle trigger (BAND on idleness rather
than on a bedtime window), a worn-state gate, and a veto on a failed previous
exit hook (it is reported in `last.hook` only). An external lease that expires
without an event, or an alarm time that passes, does not wake the controller;
a veto that clears that way is noticed at the next event.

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
    "avg_hr": 118.5,
    "max_hr": 126,
    "hr_seconds": 55,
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
      "gps": "gnss_hal",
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
bounded sequence are persisted to reject duplicates after restart. `avg_hr` and
`max_hr` appear in the metrics after the first heart rate reading; `avg_hr` is
weighted by time over `hr_seconds`, and paused time is left out. Recent active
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

Microcore data replies include `category`, `range_id`, `from_ms`, `to_ms`,
`item_count`, a SHA-256 `checksum` and `has_more`. The phone's `since` decides where a reply
starts, so a new or reset phone gets everything the watch still has. Rows the
phone may not have although its mark is past them (stored late, corrected, or
imported) come along: every write to heart rate, steps or finished workouts
notes its oldest row in `phone_unsent` within the same transaction. An ACK that
echoes `category`, `range_id`, `to_ms` and `checksum` of the last reply settles
that note and becomes the mark
that is used when `since` lies in the future. Without the ACK the
data is sent again.

A reply stays below 64 KB. One that is full ends at its last item and has
`has_more` true: there is more, and the phone asks again from its `to_ms`.
Otherwise `has_more` is false. `data_hr` has one reading for a timestamp (in milliseconds), in order: of several
stored for the same one the last counts, on the watch and on the phone.
Every entry of `data_steps` is the complete total of that local day so far, 0
included, and replaces what the phone had. A day that pruning may have cut is never
sent; after an update from a version that did not note this, that is the oldest
one if it began before the retention period did. If any other version of powerd stored or pruned something in between,
everything that is still there is sent once more. Only if it pruned, the oldest
step day is left out: older versions could cut it in two. This version marks its own rows
(`noted`), so a look at the start finds the others; the first start after an
update marks them all, which takes a few seconds. Going back to an older version
keeps working. After a change of the time zone all
days are sent again. Workouts go out in the order they were stored, oldest first;
where several stored at once do not fit one reply, `to_ms` moves on by a
millisecond. The watch keeps the time and id of the last acknowledged one in the
database, so new workouts and restarts do not send it back. What is written behind
that place is noted separately and goes out next.

## Phone sync

`bolide-syncd` syncs with the phone over Bluetooth LE. It runs only while a
sync may happen: powerd starts it once Bluetooth is up, for the schedule, for
`SyncNow` or `PairPhone`, or when the user turns Bluetooth on and a phone has synced before.
Headphones alone never start it. The schedule works in every profile. While a
sync runs, powerd holds the `sync` lifecycle demand, which brings back or keeps
the user's session with the display as it is; afterwards Week idle returns. The
notifications need that session: if it is not up within 15 s, they stay on the
phone until the next sync, and everything else is synced. The sync has a
Bluetooth requirement of its own
(`phone-sync`), so Bluetooth goes off afterwards unless the user, a workout or a
profile wants it. If something else is connected by then, such as headphones, it
is left to the idle shutdown. That is checked once `bolide-syncd` has ended. The
phones in its `state.json` do not count, and neither do they for the idle
shutdown: one that is still connected goes with Bluetooth, or stays if something
else uses that. A phone that plays sound counts through its audio lease. The
check is made up to 3 times if the answer is unclear; then Bluetooth goes off.
The idle shutdown switches it off after 2 minutes without use, and also after 8
checks (2 minutes) that were unclear with no use seen in between. An audio lease,
a workout or a strap it follows holds it on. Only the main process of
`bolide-syncd.service` may begin a sync, fetch health data or end it; powerd asks the bus and systemd who is
calling.

It offers two GATT services through BlueZ, for two independent phone apps:

- `a001`, Microcore: pulls health data (see above) and pushes its profile,
  workouts and weather. powerd keeps the health data and what is unsent of it
  (`PhoneHealth`); `bolide-syncd` only carries the messages.
- `b001`, SilentPulse: sends complete sets of notifications, calendar events
  and contacts, each with a digest. A set the watch has already is not sent
  again. `hello` also sets the clock and the time zone.

Both need a paired, encrypted connection. For `SyncNow` and `PairPhone` each UUID
has an advertisement of its own, because two do not fit in one, and the kernel
swaps them every 2 s. All other syncs have only the first: a phone that knows the
watch looks for its address.

`bolide-powerd` has the watch advertise every 250 ms during a sync, so that a phone
with its screen off finds it soon, and every 1.28 s otherwise (`PhoneSearch`).
With mgmt 1.14 this goes only through
`/sys/kernel/debug/bluetooth/hci0/adv_{min,max}_interval`; without debugfs it
stays at 1.28 s. In Instant it is 250 ms for 2 minutes after the start or the loss
of the phone. The kernel reads the interval only when it starts to advertise, so
`bolide-syncd` makes BlueZ refresh the advertisement after each change.

Do not give the advertisement a long `Duration`. With a single one the kernel
sends the controller nothing when the 2 s are over. But it refuses to advertise
again after a connection until the duration is over.

A new phone pairs only after `PairPhone`, which only the user's session may call.
powerd then starts one timer of 5 minutes that nothing extends. Pairing ends with
it, 3 s after an app or phone has synced for the first time, with
`CancelPairPhone` (the page was left), in airplane mode, and when `bolide-syncd`
fails or dies. powerd alone opens and closes BlueZ's `Pairable` for it
(`PairingWindow`), one step at a time. BlueZ gets the same 5 minutes as
`PairableTimeout` first, which is lifted only after BlueZ has confirmed that
pairing is closed. It ends pairing if powerd dies or BlueZ refuses 5 times.

Being paired is not enough to be served: a phone must have paired in that time, or
have completed a sync before. All others are refused, such as one that was paired
in some other way; remove that pairing on both sides and pair it again here.

A phone is forgotten only once BlueZ, asked again, has the adapter and no pairing
with it. That is checked when it is loaded or reported unpaired, or removed. One
that is merely missing stays known: BlueZ announces its adapter before the devices,
and removes the devices before the adapter. So a pairing removed while
`bolide-syncd` is not running is not noticed. Should a phone be forgotten by
mistake, `PairPhone` and a sync from the phone bring it back with the pairing it
has (`forgotten` in `state.json`).

Writes need a response: where BlueZ 5.79 may take writes without one, it never
answers the others. The first phone to write is the only one served until
the sync ends.

BlueZ sends a value to every connected device that has subscribed, and restores
subscriptions of paired devices without a word. So no health data is sent, or
announced, while another device is connected. The exception is headphones and heart
rate straps that the watch itself has connected to, which the kernel tells. Ones
that connected by themselves hold health data back until they are gone. Known
limit: an accessory the user paired and that the watch connected to is trusted
with that. A malicious one could subscribe and read the health data that is sent
to the phone meanwhile.

A sync ends 3 s after every app that has synced before is done (for `SyncNow`:
both apps), 20 s after the last one when another may still come, after 2 minutes
of silence, or after 10 minutes; `PairPhone` waits all of its 5 minutes. An app
that is still missing gets its time again when the phone connects or its exchange is
cut off, but the sync ends at most 2 minutes after the first app was done. Once all
are done, a phone that connects again or an app that starts over extends nothing;
what it began may be cut off. Its results are `synced`, `incomplete` (an app that began is not done),
`no_phone` and `failed`.

The first app finds the watch by either service UUID, under the watch's host
name, during `PairPhone`. The kernel stops advertising while a phone is
connected, so the second app must not scan: both are on the same phone and share
its connection, and the app finds the watch among those Android has paired.
For the same reason another phone can pair only while the first is away.

An app may cut a transfer and come back to start over. That is no failure as
long as it finishes then; an incomplete set is dropped, and a notification that
was shown before does not vibrate again. A warning in the log then says `Link: cut off after`
with the last message, whether a set was unfinished (the phone stopped sending) and
whether the watch still owed an answer.

### Instant

With a Bluetooth `interval_minutes` of -1 there is one sync without an end.
`hello_ack` and the state of `a001` say `"live": true`, which asks the phone to
stay connected: SilentPulse sends each set that changes, ended by
`sync_complete` as always, and Microcore syncs when it hears
`{"type":"data_changed"}` on `a002`. powerd reports new health data to
`bolide-syncd` (`PhoneHealthChanged`), which keeps one mark for it. Microcore is
told at once after a workout or `SyncNow`, and otherwise at most every 15
minutes, but only while it is subscribed and not syncing. The mark is gone once it
has finished a sync that began after that, with at least one `ack` powerd
accepted. Without Microcore this holds nothing awake.

powerd decides everything about power. The sync has Bluetooth through its own
requirement (`phone-sync`), not through the user's switch, which does show it as
on. That alone holds no `sync` or `communication` demand, no session and no wake
lock. The sync is paused, and its requirement gone, while:

- airplane mode is on,
- the user or the off schedule has switched Bluetooth off, until it is switched
  on or instant is chosen again,
- the battery is below the activity setting's `low_battery_percent` and not
  charging,
- BAND is being entered,
- it has failed 3 times in a row without a sync. It gets one more try each time
  the screen comes on or Bluetooth comes up for something else, and three after
  `SyncNow`, `PairPhone`, or switching Bluetooth on. No timer waits for that.

After a failure Bluetooth is switched off and on, unless something else uses it.
When instant is switched off or paused, Bluetooth goes off as after any other
sync, so headphones keep it on. If the user switched Bluetooth off, it goes off
at once. When the user chooses another interval or Off while a phone is connected,
both apps first get `{"type":"watch_state","live":false}` (on `a002` and `b003`),
and 1.5 s to hear it, unless they hang up before. A pause is not announced, as
instant comes back. `SyncNow` keeps the
connection and asks Microcore to sync. `PairPhone` interrupts instant; the phone
is told `live` in it as well, so that it comes back.

The watch suspends while it is connected. Waking it is up to the controller and
the kernel; then `bolide-syncd` calls `HoldPhoneSync` once for a batch, which
takes a timed wake lock and the `sync` demand for 30 s (10 s after a connection,
its end or `data_changed`; the kernel takes up to 2 s to advertise again), and
`FinishPhoneSync("synced")` cuts that to 2 s.

What wakes the watch or keeps it up is data from the phone, a connection and its
end. New health data is told while the watch is up for it anyway. The timers:

- `bolide-syncd`: none with nothing going on. While the user's session is not up,
  showing notifications is tried again every second for up to 15 s. Calls to
  other services have a time limit.
- powerd: none with nothing going on. One wakes the watch once, 2 minutes after the
  phone was lost, to advertise less often. One ends each hold. Starting and stopping
  have time limits (under a wake lock), and so has pairing.
- kernel: a timer every 2 s while the watch is awake, for the advertisement; it does
  not wake the watch.

BlueZ has no way for a peripheral to ask for a connection interval or a latency.
The kernel asks once, as the phone connects, if the interval is outside
`conn_min_interval` to `conn_max_interval` (50 to 70 ms). That overrode a phone that
had asked for a fast connection, so powerd sets the minimum to 15 ms while a sync
or Instant runs (`PhoneSearch`, same debugfs directory). Later changes by the phone
are never checked against it, so the phone app has to choose a low-power connection
once it has nothing to send. A strap that connects meanwhile gets that range too.

Notifications go to lipstick, at most one of them vibrates, and those dismissed
on the watch stay away. Events go to a read-only calendar of their own, "Phone".
The rest is in `~/.local/share/bolide-syncd`, readable by the user only:
`contacts.json` (`{v, contacts: [{name, numbers}]}`), `microcore-inbox/`,
`state.json` and `seen.json`. powerd keeps the last result in
`phone-sync.json`.

Without a watch, `tests/phone/test_syncd.sh` runs the program against a fake
BlueZ. `tests/phone/phone_sim.py` plays the phone from a computer with
Bluetooth.

## Bluetooth heart rate strap

One Bluetooth LE strap (any that offers the standard Heart Rate service,
0x180D) can be saved. `HeartRateStrap` then connects it over BlueZ in workouts
whose profile reads heart rate every second, and its readings replace the
watch's own. Workouts that sample less often (hikes) and everyday heart rate
never use it, because the connection would keep Bluetooth on all day. Straps
need no pairing.

```json
{
  "address": "AA:BB:CC:DD:EE:FF",
  "name": "HRM 600",
  "state": "connected",
  "bpm": 72,
  "last_check": "ok"
}
```

- `state`: `none` (no strap saved), `idle`, `starting` (waiting for
  Bluetooth), `searching`, `connecting`, `connected` or `unavailable`.
- `bpm`: the reading of the last 10 seconds, else 0.
- `last_check`: `""` during a check or when there was none since powerd
  started, `ok` once a reading came, `failed` when the check ended without one.

Bluetooth is requested (requirement owner `heart-rate-strap`) only during such
a workout or a check. A paused workout keeps the connection for two minutes.
A strap that is out of range is looked for again after 5 s, then less often,
up to every two minutes. In airplane mode it is unavailable.

The watch's own sensor keeps running and takes over as soon as the strap has
been silent for 10 seconds. The live workout state says which one is in use:
`heart_rate_source` is `strap` or `watch`, and stored samples from the strap
have the source `strap`. The choice is kept in `heart-rate-strap.json` in the
configuration directory.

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

Lifecycle policy evaluation is event-driven after startup. Powerd watches
both `/run/bolide/user-lifecycle` and its `leases` directory, so consumer
state, stop markers and external lease creation/removal immediately re-evaluate
policy without a settled-idle polling timer. Throttled compat and Week retries
remain one-shot delays of five and 30 seconds respectively; active powerd
leases or lease-storage recovery are the only reasons for the 30-second
renewal timer.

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

### Buttons

The power key always works the screen. What another button does is the wearer's
choice, kept per key code in `buttons.json` in powerd's configuration
directory. Powerd carries out `screen` (the same as the power key) and `none`
(the press does not even wake the screen). With any other action it lights the
screen, silences a ringing alarm like every physical press, and sends
`ButtonPressed`; the shell opens the page or app. An action is up to 64
characters of `a-z`, `0-9`, `.`, `_`, `:` and `-`. An empty one means the wearer
has not chosen yet, and the shell then uses its default.

`ButtonActions::assignable()` lists the key codes that can be assigned, now the
stem keys 750 to 759. The bottom button of the OPPO Watch is 750. Other watches
report volume or function keys for their extra buttons; those codes need adding
there, but headsets and keyboards send the volume keys too, so they must be
limited to the watch's own input device.

Permanent input errors and hangups retire the affected descriptor instead of
spinning. An inotify device event triggers rediscovery; no periodic scan or
idle wake is added, and the shutdown pipe remains active while inputs are absent.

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
powerd rechecks the exact generation/phase on lifecycle state events and
blocks further Week requests.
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
| `StopWorkout` | none | `bool` | End workout, go back to previous profile. True once the end is saved; the state reads `stopping` until the sensors are off |
| `GetWorkoutState` | none | JSON string | Authoritative state, metrics, samples, faults and history |
| `GetWorkoutLiveState` | none | JSON string | `GetWorkoutState` without `samples` and `recent_workouts`, for a screen that reads it every few seconds |
| `GetRecentWorkouts` | `limit: int` | JSON array string | Completed workouts, with the limit clamped to 1..500 |
| `GetWorkout` | `sessionId: string` | JSON string | One persisted workout plus bounded grouped samples |
| `GetWorkoutSummary` | `sessionId: string` | JSON string | Figures and short series of one workout for a watch screen, a few kilobytes; see below |
| `ImportWorkout` | `envelopeJson: string` | JSON string | Idempotently persist a completed companion workout, including schema-v2 manifest/append chunks |
| `GetWorkoutSamples` | `sessionId, offset, limit` | JSON string | Page exact imported samples in source order, at most 500 per reply |
| `GetWorkoutProfiles` | none | JSON string | Get workout-to-profile mapping |
| `GetWorkoutProfileChoices` | none | JSON string | Profiles to offer for a workout, with `id`, `name`, `description`, `heart_rate_ms` and `gps_ms` (0 = off) |
| `SetWorkoutProfile` | `type, id: string` | `bool` | Map a workout type to a profile |
| `GetBatteryHistory` | `hours: int` | JSON string | Atomic history with `timestamp`, `level`, `charging`, `charger_connected`, `screen_on`, `workout_active` and profile |
| `GetBatteryPrediction` | none | JSON string | Drain rate and time remaining estimate |
| `GetCurrentState` | none | JSON string | Full daemon state snapshot |
| `AcquireSensorLease` | `sensor, intervalMs, purpose, ttlMs` | lease ID | Acquire a caller-owned, expiring sensor lease |
| `RenewSensorLease` | `leaseId, ttlMs` | `bool` | Extend an owned lease |
| `ReleaseSensorLease` | `leaseId` | `bool` | Release an owned lease and restore profile state |
| `GetSensorDiagnostics` | none | JSON string | Backend readiness, leases, applied intervals and bounded audit events |
| `GetHealthSummary` | none | JSON string | Read-only, bounded glance snapshot: today's persisted step deltas, latest genuine HR, recent step movement and a `sleep` block (imported sleep phases, or else a local still/active-movement estimate; honestly `available:false` when neither has enough data) |
| `GetHealthLatest` | `metric, count` | JSON string | Bounded latest health sample read, at most 100 rows |
| `GetHealthData` | `metric, fromTs, toTs` | JSON string | Read-only persisted health range |
| `GetDisplayState` | none | JSON string | Truthful MCE, policy, touch, lease and battery state; `input_policy_supported` covers AOD, tilt, tap and blank, `wake_gestures_supported` tilt and tap alone |
| `SetDisplayPolicy` | `policyJson: string` | JSON result string | Atomically request readback-verified AOD/tilt/tap/blank policy; the native backend takes only `tilt_enabled` and `tap_enabled` |
| `RequestDisplayState` | `on: bool` | JSON result string | Serialize a wake or blank request |
| `AcquireDisplayInputLease` | `purpose, ttlMs` | JSON result string | Acquire a caller-owned 1..300 second display-input/touch lease |
| `RenewDisplayInputLease` | `leaseId, ttlMs` | JSON result string | Renew an owned display-input lease |
| `ReleaseDisplayInputLease` | `leaseId` | JSON result string | Release an owned lease; the final release stops touch while ON |
| `AcquireAudioLease` | `purpose: string, ttlMs: int` | JSON result string | Acquire a connection-bound audio lease (dropped if the caller leaves the bus); powerd starts the audio subsystem while any lease exists |
| `AcquireDetachedAudioLease` | `purpose: string, ttlMs: int` | JSON result string | Acquire an audio lease not tied to the caller's bus name (for `busctl` scripts); TTL clamp 1 s..5 min |
| `RenewAudioLease` | `leaseId, ttlMs` | JSON result string | Extend an audio lease (either kind, from any connection) to `now + ttlMs` |
| `ReleaseAudioLease` | `leaseId` | JSON result string | Release an audio lease (either kind, from any connection); the last release lets audio stop |
| `GetAudioLeaseState` | none | JSON string | Whether leases exist, the audio subsystem state, and each lease's expiry |
| `AcquireWakeLease` | `purpose: string, ttlMs: int` | JSON result string | Acquire a connection-bound lease that only keeps the CPU out of suspend (see "Wake lease"); TTL clamp 1 s..10 min |
| `RenewWakeLease` | `leaseId, ttlMs` | JSON result string | Extend a wake lease to `now + ttlMs` |
| `ReleaseWakeLease` | `leaseId` | JSON result string | Release a wake lease |
| `GetWakeLeaseState` | none | JSON string | Whether wake leases exist and each lease's expiry |
| `GetRadioSyncSchedule` | none | JSON string | Scheduled radio sync per radio (`bluetooth`, `wifi`): `interval_minutes` (0 = off, -1 = [instant](#instant)), `start_minute` of the day, and the `next_fire` epoch second (-1 when off) |
| `SetRadioSyncSchedule` | `radio: string, intervalMinutes: int, startMinute: int` | bool | Turn the radio on at the start time and every 30 min, 1, 2, 4, 6, 8, 12 or 24 h after it. Bluetooth goes off when the [phone sync](#phone-sync) is done, Wi-Fi through the 2 minute idle shutdown; 0 switches the schedule off, -1 (Bluetooth only) is [instant](#instant) |
| `GetRadioOffSchedule` | none | JSON string | Scheduled radio *off* nudge per radio (`bluetooth`, `wifi`): same `interval_minutes`/`start_minute`/`next_fire` shape as the sync schedule, reusing the identical `RadioSyncScheduler` mechanism (one-shot `CLOCK_REALTIME_ALARM` timers, no polling) for the opposite direction |
| `SetRadioOffSchedule` | `radio: string, intervalMinutes: int, startMinute: int` | bool | Switch the radio off at the start time and every interval after it (e.g. "Bluetooth off from 23:00, every 8 h"); this is a nudge, not a lock — the user, a profile, or the sync schedule can still switch the radio back on inside the window; 0 switches the schedule off |
| `GetBandSchedule` | none | JSON string | Bedtime Power Saver (BAND) policy, state, vetoes and the last entry; see [Bedtime Power Saver](#bedtime-power-saver-band-schedule) |
| `SetBandSchedule` | `json: string` | bool | Partial update of `enabled`, `bedtime_minute`, `wake_minute`, `min_battery_percent`, `heart_rate`, `tilt_to_wake`; anything unknown or out of range returns false and changes nothing |
| `EnterBand` | `reason: string` | JSON string | Manual entry (`"manual"` or `"manual:<seconds>"`); runs the same vetoes, works while the schedule is disabled, never bypasses a veto. `"idle[:<seconds>]"` is for a button on a lit screen (Settings' **Start now**): when `display_on` is the only veto, it turns the panel off and enters once it reports off, dropping the request after 10 s; the reply detail is then `waiting_display_off`. Returns `{"ok":bool,"detail":"..."}` |
| `CancelBand` | none | bool | Remove a pending request file and stop an entry that is not committed yet; false when there was nothing to cancel |
| `SyncNow` | none | string | Turn Bluetooth on for a [phone sync](#phone-sync): `started`, `already_on`, `running`, `airplane` or `failed` |
| `PairPhone` | none | string | The same, and a new phone can pair for 5 minutes; ends any other sync first. Same answers. Only for the user `ceres` |
| `CancelPairPhone` | none | | Ends that at once. Only for the user `ceres` |
| `GetPhoneSyncState` | none | JSON string | `{active, live, paused, airplane, pairing, starting, name, phone_known, apps, last_result, last_ms, last_synced_ms}`; `apps` are those that have completed a sync (`link` is SilentPulse, `microcore`); `live` is whether the user chose instant; `paused` is why [instant](#instant) waits: `airplane`, `bluetooth_off`, `low_battery`, `band` or `failed`, else empty; `starting` while Bluetooth comes up; `PhoneSyncChanged` follows it |
| `BeginPhoneSync`, `FinishPhoneSync`, `HoldPhoneSync`, `SetPhoneSearch`, `RequestPhoneHealth`, `AcknowledgePhoneHealth` | see the XML | | For `bolide-syncd` only |
| `GetButtons` | none | JSON string | The [buttons](#buttons) that can be assigned: `[{"code":750,"action":"today"}]`. An empty action was never chosen |
| `SetButtonAction` | `code: int, action: string` | bool | Save what a button does; an empty action forgets the choice. False, without a change, for an unknown button or an invalid action |
| `GetHeartRateStrap` | none | JSON string | The saved Bluetooth heart rate strap and its state; `{}` without the feature; see [Bluetooth heart rate strap](#bluetooth-heart-rate-strap) |
| `SetHeartRateStrap` | `address: string, name: string` | bool | Save the strap to use in workouts and check it. An empty address forgets it. An invalid address returns false and changes nothing |
| `CheckHeartRateStrap` | none | bool | Look for the saved strap for up to a minute and show its reading; false without a saved strap |
| `GetDisplayTimeoutMs` | none | int | Current persisted screen-inactivity timeout in milliseconds (default 7000, i.e. today's behaviour) |
| `SetDisplayTimeoutMs` | `ms: int` | bool | Persist a new inactivity timeout; must be one of `GetDisplayTimeoutChoicesMs()`. Read by both the inactivity timer and the lifecycle arm, so it takes effect immediately with no restart |
| `GetDisplayTimeoutChoicesMs` | none | JSON string | Allowed timeout values in ms: `[5000, 7000, 15000, 30000, 60000, 120000, 300000]` (5 s, 7 s, 15 s, 30 s, 1 min, 2 min, 5 min) |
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

`GetWorkoutSummary` is what screens use: it condenses the same samples without
returning them. A figure that is unknown is left out.

```json
{"v":1,"found":true,"session_id":"workout-...","type":"hike",
 "start_ms":1765000000000,"end_ms":1765003600000,
 "elapsed_s":3500,"moving_s":3200,"distance_m":4800,"steps":6100,
 "cadence_spm":114,"avg_hr":128,"max_hr":163,"min_hr":84,
 "hr_zone_s":[300,900,1500,700,100],"effort":{"load":105,"label":"Hard"},
 "avg_speed_mps":1.5,"max_speed_mps":2.1,"avg_pace_s_per_km":667,
 "ascent_m":120,"descent_m":115,
 "hr":[96,118,null,131],"elevation":[212.5,215.0],
 "track":[[47.6,-122.3],[47.601,-122.301]],
 "bounds":[47.6,-122.301,47.601,-122.3]}
```

- `name` and `calories` appear only when the stored workout has them;
  powerd does not estimate calories.
- `moving_s` counts time above 0.5 m/s and `max_speed_mps` is the highest
  5-value running median, from recorded speeds or else from GPS positions.
  `avg_speed_mps` and pace are over moving time, or elapsed time without it.
- `hr_zone_s` splits at 100/120/140/160 bpm; a reading stands for the time to
  the next one, at most 5 minutes.
- `effort.load` is minutes in zone times the zone number (0 to 4): below 40
  `Easy`, below 100 `Moderate`, below 200 `Hard`, else `Very hard`. It is left
  out when readings cover less than half of the workout.
- `hr` and `elevation` are at most 60 equal time slices, `null` without data.
- `track` is at most 150 `[lat, lon]` points, simplified so turns survive, and
  `bounds` is `[south, west, north, east]`.

A missing session returns
`{"v":1,"found":false,"session_id":"...","error":"not_found"}`.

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

#### On-demand audio lease

No power profile keeps audio on by default, so a user-session app that needs
sound (alarm presenter, music, a call app) leases it from powerd. While at
least one lease exists powerd adds the owner `audio-lease` with requirement
`audio` to the `SubsystemController`, which starts `bolide-subsystem@audio.service`
(ADSP, PulseAudio, ngfd). When the last lease is released, expires, or its
owner leaves the bus, the owner is cleared and audio stops, unless an active
profile or another owner still requires it. Subsystem requirements are a union,
so a lease never turns off audio that a profile wants.

- `purpose` is a short token: 1..64 characters of `A-Z a-z 0-9 . _ : -`,
  starting with a letter or digit (for example `alarm`, `music`, `call`).
- `ttlMs` is clamped to 1000..600000 (1 s..10 min); the effective value is
  returned. Renew before expiry for longer playback; a crashed client can
  never hold audio on for more than the TTL.
- At most 8 leases exist at once; further acquires fail with `too-many-leases`.
- A normal lease belongs to the D-Bus unique name that acquired it: powerd
  drops it as soon as that name leaves the bus (client crash or exit), so
  **keep the connection open for as long as you need sound**. Use
  `AcquireDetachedAudioLease` instead when the caller cannot hold a
  connection, such as a shell script running `busctl`.
- A detached lease (`AcquireDetachedAudioLease`) is not tied to any bus name
  and no name watch is created for it. It lasts until its TTL runs out (clamped
  to 1000..300000, 1 s..5 min) or someone calls `ReleaseAudioLease`.
- Renew and release work by `leaseId` from any connection, for both kinds. A
  lease id is therefore a capability: any local bus client that has it, or reads
  it from `GetAudioLeaseState`, can renew or release that lease.
- Detached and normal leases share the cap of 8.
- Nothing polls and no timer runs while there are no leases. With leases,
  one single-shot timer is armed for the earliest expiry (monotonic clock, so
  wall-clock changes cannot cut a lease short or extend it).
- While any lease exists powerd also holds the timed kernel wake lock
  `bolide_audio_lease` (`/sys/power/wake_lock`), refreshed on every acquire,
  renew and release to the latest lease expiry plus 2 s. The system suspends
  (`autosleep=mem`) whenever no wake lock is held, so without it playback with
  the screen off would stall. The lock is dropped with the last lease, and a
  holder that dies cannot keep the system awake past its lease TTL.
- Starting audio is asynchronous: the acquire reply only confirms the lease and
  reports the current audio state. Poll `GetAudioLeaseState` until `audioReady`
  is `true` before playing.
- **Idle watchdog.** A lease is a request, not proof that anything is
  playing, and a client that keeps renewing (a paused player, a leaked grant)
  would otherwise keep audio and the wake lock up forever. While leases exist
  powerd polls every 15 s with `/usr/libexec/bolide-audio-activity`, which exits
  0 when PulseAudio has a RUNNING sink or a non-monitor source, 1 when
  PulseAudio is down or everything is idle, and anything else for "unknown". It
  never starts PulseAudio. Only a full 60 s stretch of *idle* answers revokes
  the leases; active and unknown answers reset the clock, and acquiring a lease
  starts a fresh clock (renewing does not). Purposes starting with `alarm` or
  `call` are exempt. A revoke is audited as `idle-revoked` with `idle_ms`, and
  the holder's next renew returns `{"ok":false,"reason":"idle-revoked"}` (as
  opposed to `unknown-lease`). Clients must treat that as "audio went back to
  sleep", not as an error, and must not reacquire on their own: the next
  user action acquires a new lease and audio comes back on demand. Without the
  helper the watchdog is disabled. `GetCurrentState`/`GetSensorDiagnostics`
  show it under `audio_lease.idle_watchdog`.

Acquire/renew/release replies share one shape:

```json
{"ok":true,"leaseId":"3f2b8c1e-5a0d-4b6e-9c77-1d2e3f4a5b6c","ttlMs":120000,"state":"inactive","reason":"not-active"}
```

`state`/`reason` are the audio subsystem's current state. On failure `ok` is
`false` and `reason` is one of `invalid-purpose`, `too-many-leases`,
`caller-required`, `unknown-lease` (never existed, released or expired),
`idle-revoked` (the idle watchdog took it back),
`audio-requirement-rejected`, `audio-subsystem-unavailable` or
`audio-lease-unavailable`.

`GetAudioLeaseState` returns:

```json
{"active":true,"audioState":"active","audioReason":"ready","audioReady":true,
 "leases":[{"id":"3f2b8c1e-5a0d-4b6e-9c77-1d2e3f4a5b6c","caller":":1.42","purpose":"alarm","detached":false,"expiresInMs":119870}]}
```

`active` means at least one lease exists; `audioReady` means the audio
subsystem is verified active. The same data plus `lease_count`,
`detached_count`, `max_leases`, `requirement_held`, `expiry_timer_active` and a
bounded (128 entry) audit ring appears under `audio_lease` in `GetCurrentState`
and `GetSensorDiagnostics`.

From a shell script, take a detached lease, wait for audio, then release it
(the TTL is the safety net if the script dies):

```sh
busctl --system call org.bolideos.powerd /org/bolideos/powerd \
    org.bolideos.powerd.ProfileManager AcquireDetachedAudioLease si alarm 120000
busctl --system call org.bolideos.powerd /org/bolideos/powerd \
    org.bolideos.powerd.ProfileManager GetAudioLeaseState
busctl --system call org.bolideos.powerd /org/bolideos/powerd \
    org.bolideos.powerd.ProfileManager ReleaseAudioLease s \
    3f2b8c1e-5a0d-4b6e-9c77-1d2e3f4a5b6c
```

`busctl` prints the reply as a quoted, escaped JSON string; take `leaseId` from
it. A plain `AcquireAudioLease` from `busctl` is dropped again as soon as
`busctl` exits, because its connection disappears. Long-running clients should
hold one connection open and use `AcquireAudioLease`.

The system-bus policy (`data/org.bolideos.powerd.conf`) allows every user to
send to `org.bolideos.powerd`, so no per-method entry is needed for these five
methods.

#### Wake lease

`AcquireWakeLease` keeps the CPU out of suspend for a bounded time and starts
nothing else: no PulseAudio, no ADSP, no radio. It is for a user-session app
that must stay reachable with the screen off (the Songs Wi-Fi upload page).
`purpose` is a token (`[A-Za-z0-9][A-Za-z0-9._:-]*`, at most 64 characters);
`ttlMs` is clamped to 1 s..10 min and at most four leases exist. A lease
belongs to the caller's bus name and is dropped when that name leaves the bus.
`RenewWakeLease` and `ReleaseWakeLease` work by lease id from any connection.
`GetWakeLeaseState` returns `{active, leases:[{id, caller, purpose,
expiresInMs}]}`; the same data plus `lease_count`, `max_leases`,
`wake_lock_held` and `expiry_timer_active` appears under `wake_lease` in
`GetCurrentState`.

While a lease exists, a timed kernel wake lock (`bolide_wake_lease`) runs two
seconds past the latest expiry, so a holder that dies cannot keep the system
awake longer than its lease would have. The expiry timer is armed only while a
lease exists; with none, nothing is scheduled.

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
| `WorkoutStateChanged` | `stateJson: string` | Confirmed transition or five-second metric update. The five-second update has no `samples` or `recent_workouts` |
| `BatteryLevelChanged` | `level, charging` | Battery level changes |
| `BandScheduleChanged` | none | The BAND policy, or the state it publishes, changed (see below) |
| `ButtonsChanged` | none | The assignable buttons or their actions changed |
| `ButtonPressed` | `code: int, action: string, woke: bool` | A button with an action for the shell was pressed; `woke` is true when that press lit the screen |
| `HeartRateStrapChanged` | none | The saved strap, its state, its reading or the outcome of a check changed |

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
- **Beluga antenna/accuracy/contact gate**: powerd reads positions
  from the Android GNSS HAL (through the `bolide-gnss` helper) and SensorFW
  pressure, persists only validated samples, and reports explicit readback faults/verification state. The physical
  Beluga GNSS antenna/provider/fix accuracy and wearable HR contact gates still
  require on-device qualification.

## License

GPLv3. See [LICENSE](LICENSE).

## Contributing

Agents: read [AGENTS.md](AGENTS.md) first.

This is early days. Issues and PRs welcome.

If you're from the AsteroidOS project and want to bring this repo into the org, let us know. We'd be happy to transfer it.
