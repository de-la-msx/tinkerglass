# LogControl 0.6.4 (bench-use alpha, review revision)

DJI Goggles 3, firmware 01.00.1600 only. AGPL-3.0-or-later.
The local 0.5.0 build was tested on TinkerGlass 0.4.0; this review revision is
based on upstream main and leaves its USB implementation untouched.

17 independent controls, all default OFF. ON requests that LogControl stop the
selected service or trace; OFF releases suppression. Every setting has its own
three-second stability window. Moving a toggle back before that window expires
cancels the pending change, and another setting does not reset its timer. The paired shared configuration writer
records one bounded revision per changed LogControl key in the same atomic
settings write, so even changes between loader polls are observed. This version
requires its matching TinkerGlass build, not a stand-alone older-runtime mod.
The menu updates immediately, but the device action waits. On boot we also
wait for stock startup (at least eight seconds from mod initialization).
LogControl remembers in boot-local /tmp which Android services it stopped and
only restarts those. The three kernel monitors require a power cycle to restore
DJI defaults. Android service changes are verified; trace-stop results are
checked where supported (ICC only confirms command acceptance). Failed actions
are retried at three-second intervals, at most three attempts in total. The
latest requested revision is checked before each dispatch; settings are not
locked while waiting for init. Exhausted failures appear in Logs; toggle or
reload to retry. Performance Log may re-enable kernel monitoring if left running.

The six red controls are core DJI services, not simply loggers. Stopping them
can affect video, radio, head tracking, cooling, charging or other device
functions. SDR Radio Service also has radio functionality. Bench-only/PC Display
evaluation: check actual behavior, not just service status. Do not rely on the
mod for a flight-capable configuration. No change to the stock system partition,
watchdog, TEE, mounts or USB. All controls default OFF.

## eMMC health

The read-only status card at the top of the goggles' LogControl page reports
the estimated remaining health, using the worse of the two JEDEC wear bins,
and the pre-EOL status. The display is rounded to the upper end of each
remaining-health interval: 0–10% wear = 100% health, 10–20% wear = 90% health,
and so on; exhausted lifetime = 0%. This is not a precise remaining lifetime.
If only one wear bin is supported, its estimate is shown with “Partial estimate at start”.
If neither bin is supported, the health value is unknown. An unsupported pre-EOL
value is shown separately as unknown.
The readings come from the kernel sysfs attributes once at mod start; no MMC
commands, polling thread, or additional settings. The existing TinkerGlass
status protocol writes one small run-directory snapshot per UI start. The status
value and detail are also visible on the goggles' Home page; the pre-EOL tag
is shown only on the LogControl page. No web-panel health display is added.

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
compatibility with active PC Display. Version 0.6.3 was installed and started
on one Goggles 3 with current main; the full hardware validation of 0.6.4 is pending.

## Cleanup

Off, Now, After Next Start, After Each Start. Now executes only after the
selection remains unchanged for three seconds; switching away before the
deadline cancels it. Scheduled cleanup waits at least 18 seconds on the next
boot. Saving After Next Start atomically binds its revision to the current
kernel boot ID and DJI decimal boot counter. Only a different boot ID and
exactly the next counter value authorize it; absence, reset or skipped counter
values fail closed. This assumes one increment per physical boot of the DJI
boot counter, including with Blackbox suppression; that assumption still needs
hardware verification. Old unbound one-shots are cancelled; select them again.
A durable waiting record binds the scheduled request to the authorized boot
and revision before the wait begins. A UI restart can resume that same request
after a fresh 18-second wait. A missed one-shot, even if its first config read
or waiting claim failed, is cancelled rather than run on a later boot.
A lost Now request is cancelled on UI restart or recovery from a failed
preflight, never automatically replayed. A failed initial config read may
require reselecting Now. If the first startup configuration read or clock check
fails, unclaimed After Each Start is skipped for that boot and a warning is logged.
A persisted same-boot waiting claim can still resume on UI restart. Newly
selected recurring cleanup waits until the next boot. Check Logs if configuration
is unavailable.
One-shot requests are consumed together with a durable phase record under
the shared configuration lock before execution. The same record advances from
prepared to deleting to indexes to complete (or a failed stage). On restart a
previous unfinished job is identified in Logs. A prepared interruption cannot
have removed files; a deleting or indexes interruption may have left partially
removed sessions or stale indexes. No automatic replay of consumed one-shots
and no rollback of deleted files; inspect and explicitly retry if needed. A newly selected Now is retained even if a scheduled job is
waiting. Deletion is irreversible. Only old Blackbox session directories and
their stale index entries are eligible; current session, shared system/camera
logs, upgrade partition, firmware, calibration, counters and cache are retained.
The shared trees were excluded because a snapshot of open files cannot guarantee
exclusivity. Blackbox is restored and running state verified if LogControl
temporarily stops it without suppression requested. The final restoration checks the
current config under its shared lock, even if a stop could not be verified. Pending
control changes use the regular debounce worker. An outstanding
restoration marker survives a UI restart. Cleanup restoration failure also
queues a bounded retry for an owned Blackbox service when suppression is OFF.
Temporary configuration-read errors retain a recovery obligation, with up to
three read attempts spaced three seconds apart. A pending owned Blackbox
restoration continues read-only retry bursts: after three unsuccessful reads,
wait one minute before another burst of three reads spaced three seconds apart,
until a fresh configuration verifies the desired state. No service is started
using unreadable or stale settings. Other control read failures remain bounded.
Directory deletion is descriptor-relative and refuses symbolic links. An interrupted cleanup can leave
stale index entries. This proposal explicitly requires maintainer review of
the stock-data modification exception to the existing safety invariant.

## USB

No USB switch in this revision. No changes to the runtime's USB implementation
or its preferences. The earlier prototype switched back to DJI USB only to
allow inspection in DJI Assistant 2 under Windows. TinkerGlass now owns USB
management exclusively; its current hardware compatibility remains to be tested.

## Validation

Native Linux tests exercise independent stops/restores and exact ICC command,
configuration locks, failed-operation retries and their limit, changes hidden
between loader polls, per-key revision isolation in the real settings writer,
independent stability windows, cancellation, durable interrupted cleanup
phases, same-boot schedule recovery, missed-boot cancellation before and after
a waiting claim, lost Now cancellation, configuration-read recovery and slow
cleanup restoration retry, symbolic links and busy files inside obsolete session trees
and old-session index filtering. The open-file snapshot is best-effort, not a
lock on third-party writers. The cleanup exception still requires approval. The patched native/web UI and
the current upstream Android build still require build and hardware validation.
