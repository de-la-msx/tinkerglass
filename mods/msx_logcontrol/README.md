# LogControl 0.5.1 (bench-use alpha, review revision)

DJI Goggles 3, firmware 01.00.1600 only. AGPL-3.0-or-later.
The local 0.5.0 build was tested on TinkerGlass 0.4.0; this review revision is
based on upstream main and leaves its USB implementation untouched.

17 independent controls, all default OFF. ON requests that LogControl stop the
selected service or trace; OFF releases suppression. Every setting has its own
three-second stability window. Moving a toggle back before that window expires
cancels the pending change, and another setting does not reset its timer.
The menu updates immediately, but the device action waits. On boot we also
wait for stock startup (at least eight seconds from mod initialization).
LogControl remembers in boot-local /tmp which Android services it stopped and
only restarts those. The three kernel monitors require a power cycle to restore
DJI defaults. Performance Log may re-enable kernel monitoring if left running.

The six red controls are core DJI services, not simply loggers. Stopping them
can affect video, radio, head tracking, cooling, charging or other device
functions. SDR Radio Service also has radio functionality. Bench-only/PC Display
evaluation: check actual behavior, not just service status. Do not rely on the
mod for a flight-capable configuration. No change to the stock system partition,
watchdog, TEE, mounts or USB. All controls default OFF.

## Idle hardware measurements (local 0.5.0)

Two short bench samples on firmware 01.00.1600. TinkerGlass remained installed
and the 14 Android services, KTOP, DDR Trace and ICC Monitor were verified
active for the stock-state sample. The optimized sample suppressed all 17.

| Measurement | DJI services active | All 17 suppressed |
| --- | ---: | ---: |
| RAM used | 361.8 MiB | 265.0 MiB |
| CPU (10 s average) | 17.73% | 7.61% |
| eMMC (120 s, MiB/min) | 41.377 | 0.000 |
| Blackbox (MiB/min) | 37.613 | 0.000 |
| Userdata (MiB/min) | 3.654 | 0.000 |

The initial Blackbox filesystem was 95% full. Reducing redundant writes may
reduce storage wear, but these samples do not demonstrate eMMC lifetime,
temperature improvement, zero writes in other conditions, or functional
compatibility with active PC Display. The new USB-free 0.5.1 revision has not
yet been tested on hardware.

## Cleanup

Off, Now, After Next Start, After Each Start. Now executes only after the
selection remains unchanged for three seconds; switching away before the
deadline cancels it. Scheduled cleanup waits at least 18 seconds on the next
boot. One-shot requests are consumed under the shared configuration lock
before execution. A newly selected Now is retained even if a scheduled job is
waiting. Deletion is irreversible. Only old Blackbox session directories and
their stale index entries are eligible; current session, shared system/camera
logs, upgrade partition, firmware, calibration, counters and cache are retained.
The shared trees were excluded because a snapshot of open files cannot guarantee
exclusivity. Blackbox is restored and running state verified if LogControl
temporarily stops it without settled suppression requested. An outstanding
restoration marker survives a UI restart. An interrupted cleanup can leave
stale index entries. This proposal explicitly requires maintainer review of
the stock-data modification exception to the existing safety invariant.

## USB

No USB switch in this revision. No changes to the runtime's USB implementation
or its preferences. The earlier prototype switched back to DJI USB only to
allow inspection in DJI Assistant 2 under Windows. TinkerGlass now owns USB
management exclusively; its current hardware compatibility remains to be tested.

## Validation

Native Linux mock tests exercise independent stops/restores and exact ICC command,
configuration locks and one-shot replacement, independent stability windows,
cancellation, and old-session index filtering. The patched native/web UI and
the current upstream Android build still require build and hardware validation.
