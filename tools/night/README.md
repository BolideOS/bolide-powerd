# Local overnight SensorFW logger

Standalone, no daemon install or firmware changes. Build on the PC from
`bolide-powerd` with `cmake -S tools/night -B /tmp/opencode/night-host -G Ninja`,
then build that directory and run CTest there. The synthetic test does not
contact SensorFW. For a configured Beluga Yocto workdir:

```sh
N=$(realpath oe-workdir/recipe-sysroot-native/usr/bin)
export PATH="$N/arm-oe-linux-gnueabi:$N:$PATH"
cmake -S tools/night -B /tmp/opencode/night-arm -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/oe-workdir/toolchain.cmake" \
  -DCMAKE_CXX_COMPILER="$N/arm-oe-linux-gnueabi/arm-oe-linux-gnueabi-g++" \
  -DOE_QMAKE_PATH_EXTERNAL_HOST_BINS="$N"
cmake --build /tmp/opencode/night-arm -j2
```

On the watch, after approval, as root:
`night-logger MINUTES NEW_FILE.csv [MOTION_MS [awake [nohr]]]` (1–720 minutes,
10–1000 ms motion interval, default 200). `nohr` records motion only; use it
when continuous HR would drain the battery before morning (a worn awake run
with 50 Hz motion and HR drew about 63 mA, 20%/h).
Use a private persistent directory outside cloud sync. Run independently of
the USB session. First do a five-minute worn test with screen off and charger
disconnected. Check actual rates, gaps, battery and valid HR rows. Pause
automatic BAND transitions for the recording and restore the schedule after.
Use an independent alarm. The program does not change alarms or power settings.

Requests XYZ and 1 Hz HR with display standby override. SensorFW may not honour
the requested interval, so measure the delivered rate. On Beluga the hybris
accelerometer offers only 10 and 20 ms: requests of 20–200 ms delivered about
49 Hz (about 205 KB/min) and 10 ms about 96 Hz (about 405 KB/min). Without `awake` no CPU
wake lock is taken and suspend can cause gaps and delay timers until resume;
`awake` holds one that expires a minute after the run, and costs extra battery.
SensorFW may report HR only on changes. `utc_ms` is receipt time; `sensor_us`
is the device timestamp for motion only. Use HR rows with `valid=1`; quality 0
is best. BPM is not beat-to-beat data. Compare with existing MCU sleep history
separately. `battery` rows carry the gauge percentage and `charge_counter` µAh
(-1 if unreadable).

SIGINT/TERM requests stop. Checks battery and flushes roughly every 30 s while
awake. Stops at 20% battery, unreadable gauge, <16 MiB free, 384 MiB file size
or write failure. Exit 2: startup; 3: sensor setup; 4: recording limit/error;
5: no motion or no accepted HR. Successful exit does not prove full coverage.
