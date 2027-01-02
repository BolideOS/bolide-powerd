# Notes for agents working on bolide-powerd

Battery life comes first on this watch. Read this before changing anything that
can keep it awake, and `README.md` for the details.

## powerd owns power policy

- Radios, wake locks, suspend, schedules, airplane mode and profiles are decided
  here and nowhere else. Do not add a second daemon, timer or systemd unit that
  turns a radio on or keeps the watch awake.
- Prefer extending powerd. A separate process is only for work that runs for a
  short time, is started and stopped by powerd, and has no schedule of its own.
- Add no polling and no periodic wakeups. Use events, or an existing timer.
- Measure before you claim that a change saves or costs battery.

## Phone sync already exists

Do not write another sync service. See "Phone sync" in `README.md` for the
protocol, the limits and the results.

| Part | Does |
|---|---|
| `RadioSyncScheduler` | wakes the watch at the times the user chose |
| `PhoneSync` | turns Bluetooth on, starts and stops `bolide-syncd`, turns Bluetooth off |
| `PairingWindow` | lets new phones pair, and closes that again |
| `PhoneSearch` | sets how often the watch advertises |
| `PhoneHealth`, `HealthStore` | own the health data and what the phone still lacks |
| `src/syncd/` (`bolide-syncd`) | carries the messages; runs only during a sync or while Instant is on, as the user, not as root |

- `bolide-syncd` is separate so that a fault in code that reads data from the
  phone cannot stop power control or health tracking, and so that this code does
  not run as root. It also keeps its libraries out of memory between syncs.
  It makes no power decisions, and must not start to.
- The sync protocol came from the former `MicrocoreSync` class in powerd.
- `asteroid-btsyncd` is installed but masked on purpose. Do not enable it: it is
  a second, always running sync service.
- There are two independent phone apps, each with a GATT service of its own:
  SilentPulse (`b001`: notifications, calendar, contacts) and Microcore (`a001`:
  health data, workouts, goals). Either may be missing. Change a message only so
  that older apps keep working.
- How often to sync is the user's setting. The default is off; never pick an
  interval for the user.
- Instant (`interval_minutes` -1) keeps Bluetooth and `bolide-syncd` on, but not
  the watch awake: no wake lock, no session, no periodic timer and no work
  without traffic. Losing the phone costs one alarm, 2 minutes later. It yields to BAND, a low battery, airplane mode and the off
  schedule, and gives up after 3 failures until the watch is used.
  Keep the list of wakeups under "Instant" in `README.md` true.
- Never log message text, names, numbers or keys.

## Pairing

1. On the watch: Settings > Connections > Phone sync > Pair a phone
   (`PairPhone`). A new phone can pair only now, for 5 minutes at most. That ends
   early once an app has synced for the first time or the page is left. powerd
   owns this limit; never extend it. Only phones that paired here are served.
2. In one phone app, choose the watch and confirm the code on both devices.
3. In the other app, choose the watch too. It is paired already, so the app takes
   it from Android's own list: no scan and no code. A scan would not find it, as
   the watch does not advertise while it is connected. Do not disconnect the phone
   for that.

The Bluetooth address is fixed in `/persist/bdaddr.txt` by `bolide-bt-address`
(in meta-bolide), so pairing survives a restart. A reflash needs pairing again.

## Repositories

`meta-bolide` builds the newest `main` of this repository (`AUTOREV`). Push
changes that need each other together: `bolide-powerd`, `bolide-shell` (settings
pages) and `meta-bolide` (packages and units).
