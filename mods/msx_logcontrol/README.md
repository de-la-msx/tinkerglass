# LogControl 0.4.1 (prototype for review)

This is the tested local source snapshot, based on TinkerGlass v0.4.0
(`b461e9a6ed587f899e88f810715de9ff340b8ae5`), not a merge-ready port to current
upstream main. DJI Goggles 3 (`zv902`), firmware 01.00.1600 only.
License: AGPL-3.0-or-later.

## Motivation and observations

The goggles continuously generate substantial logs even during idle bench use,
without an aircraft connected. During the initial inspection, the dedicated
3.8 GiB blackbox filesystem was 95% full (3.6 GiB used). DJI Assistant 2 showed
individual export entries approaching 3 GB.

Repeated unnecessary flash writes contribute to eMMC wear over time and may
shorten storage life. The goal is to reduce these writes and give the owner
control. We have not demonstrated actual storage failure, measured remaining
eMMC lifetime, or established the logging contribution to device temperature.

After stopping selected services/traces and cleaning old logs in an earlier
bench session, blackbox usage fell to 15 MiB (1% displayed). A one-minute
post-control measurement showed about 0.605 MiB of block writes to the
blackbox partition and 3.543 MiB to userdata. These are sample measurements,
not an exhaustive before/after benchmark or NAND endurance measurement.
Background DJI components and the initial boot still generate some logs and
writes; logging is reduced, not eliminated. The ongoing session is retained.

## Controls

### Logging

The main switch is off by default. When explicitly enabled it stops the
selected logging/radio-related services on mod startup. This is not a permanent
change to Android init service definitions. Autostart depends on TinkerGlass
loading on each normal power-on. KTOP and DDR Trace are independently selectable.

**Ground-test alpha only. Do not use in flight.** Stopping the SDR radio service
may affect the video/radio link and stopping diagnostic services limits
troubleshooting. Turn the mod/its master switch off and power-cycle back to
stock services before normal flight use; verify the stock functions. Flight
safety, all radio functions, and other firmware/platforms are unvalidated.

### Clean All Logs

| Choice | Behavior |
| --- | --- |
| Off (default) | Disables automatic cleanup |
| Now | Requests immediate cleanup |
| After Next Start | One request on the next boot |
| After Each Start | One request per boot while enabled |

Cleanup targets prior sessions and closed system/camera logs. It checks active
session and open-file references, rejects unexpected index layouts, and
reconciles stale boot/log index entries. It does not wipe the active session,
cache, firmware, calibration, upgrade partition or boot counters. Export list
generation is left to DJI's exporter. Deletion is irreversible without a
separate backup. A failed operation may leave stale index entries; there is no
shutdown hook and no on-device backup guarantee.

### USB Mode

On Windows, TinkerGlass USB exposes its own control/video interfaces. In the
owner's setup, DJI Assistant 2 (Consumer Drones Series) did not recognize the
goggles normally with TinkerGlass USB active. The mode switch makes it possible
to return to DJI USB/OTG and inspect DJI Assistant 2's Log Export list, compare
session sizes and verify LogControl's effect without a full reboot or
uninstalling the mods. Switching back restores the TinkerGlass USB mode.
This changes USB gadget mode on the goggles, not Windows driver installations.

| Selection | Immediately | Next normal boot with mods |
| --- | --- | --- |
| live DJI USB / OTG | DJI | TinkerGlass |
| live TinkerGlass USB | TinkerGlass | TinkerGlass |
| always DJI USB / OTG | DJI | DJI |
| always TinkerGlass USB | TinkerGlass | TinkerGlass |

Either live choice resets the persistent preference to TinkerGlass USB.
The cleanup and USB controls are independent of the logging master switch.
Only switch when idle and not streaming or using USB storage. Allow time for
USB re-enumeration. DJI Assistant 2's log export also requires its appropriate
logging/export service to be active; USB switching alone does not restart a
disabled service.

## Integration and tests

The runtime addition is in `device/runtime/tgd/usb.c` and uses the existing
init-owned USB switch service. The source is not a standalone mod on unmodified
TinkerGlass. Upstream's newer USB layout differs from the v0.4.0 layout used here.
Do not merge the old runtime file into main as-is.

The prototype intentionally retains the locally tested implementation, including
device-specific paths and modifications to log data/indexes. The latter is
outside the stock-file preservation invariant in `docs/safety.md`.
A maintainer review, separation of the generic USB change from the mod,
migration of constants to the contract, and an adaptation to the current
runtime/SDK are needed before a production release.

Local unit: DJI Goggles 3, 01.00.1600; owner reported 0.4.1 working and earlier
bench checks confirmed the service/trace stop statuses and smaller logs.
No independent or exhaustive hardware recovery validation has been performed.

Run the included host mocks from the snapshot checkout:

```sh
bash mods/msx_logcontrol/test/run.sh
```

These cover the service controls, cleanup scheduling and conservative file/index
selection, and mocked USB switching/rollback. The fixture is synthetic;
no firmware dumps, device identifiers or original device logs are included.
All three mock test executables passed locally with strict compiler warnings.
The full upstream CI suite and current main compatibility have not been tested.

This snapshot is provided for review, not as a signed marketplace release.
