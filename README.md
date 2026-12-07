# ctr-devkit

Developer tools for any libctru homebrew on the Nintendo 3DS. MIT licence (see `LICENSE`). The modules depend on libctru only. Each works alone, and they connect through one hook.

| Module | What it does |
|---|---|
| `crash` | Crash and hang handler: one versioned report for CPU exceptions, fatals, `svcBreak` and a hang watchdog. It writes to your log and a report file, shows a crash screen on both displays, dumps every thread's registers on a hang, and ends the process cleanly |
| `devupdate` | **Development only.** Installs a CIA over the network while the title runs, relaunches it with test switches, and keeps a crashed process reachable (recovery mode) |
| `devupdate/devupdate.py` | The PC side (Python 3, standard library only): `push`, `ping`, `restart`, `report`, `launch`, `bootstrap`, `files`, `queue`, `azahar-session` |
| `supervisor` | **Development only, optional.** A system module that stays reachable on TCP 5051 while the app is hung, crashed, ended or not running: it ends, installs, GPU-resets and launches the app, serves its logs, watches its heartbeat and reboots as a last resort. The in-app client installs, starts and removes it and sends the heartbeat (`include/ctrdk/supervisor.h`) |
| `perf` | ARM11 performance counters (CCNT, two events per core, SCU counters) through `svcControlPerformanceCounter` or Luma's `svcBackdoor`, for per-frame logging (`include/ctrdk/perf.h`) |
| `qtmbench` | New 3DS memory benchmark CIA (QTM vs FCRAM vs VRAM, CPU and GPU, coherency, contention) |
| `examples/crash`, `examples/devupdate` | Standalone example apps (3dsx and CIA). The devupdate example built as a 3dsx is the generic bootstrap `devupdate-boot.3dsx` |

## Building

You need only devkitPro (devkitARM, libctru, 3ds-tools). For CIAs you also need makerom and bannertool on `PATH`; without them you get the 3dsx only.

```sh
cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/3DS.cmake
cmake --build build
```

The outputs are in `build/examples/*/`. Without a local devkitPro, run the same commands in the `devkitpro/devkitarm` Docker image with the repository mounted. Each example also builds on its own (`cmake -S examples/crash ...`). Modules that build their own CIA (`supervisor`, `qtmbench`, `core3test`) are separate CMake projects: `cmake -S supervisor -B build/supervisor -G Ninja -DCMAKE_TOOLCHAIN_FILE=...`.

In your own CMake project:

```cmake
add_subdirectory(path/to/ctr-devkit ctr-devkit)
target_link_libraries(app PRIVATE ctrdk_devupdate ctrdk_crash ctru m)
ctrdk_wrap_svcbreak(app)            # -Wl,--wrap=svcBreak: libctru and citro3d panics become crash reports
include(path/to/ctr-devkit/cmake/CtrDevkitApp.cmake)
ctrdk_add_app(app TITLE "My App" UNIQUE_ID 0xFD8xx PRODUCT_CODE CTR-N-XXXX)   # app.3dsx + app.cia
```

Pick a homebrew-range unique ID (`0xF8000`-`0xFFFFF`) that no other title on the console uses. The examples use `0xFD888` (crash) and `0xFD889` (devupdate), qtmbench `0xFD88C`. Your own app must not reuse these.

## crash

```c
#include "ctrdk/crash.h"
extern u32 __stacksize__;                 /* libctru's main thread stack */

CrashConfig cfg = {0};
cfg.app_name = "My App";
cfg.report_path = "sdmc:/3ds/myapp/crash.txt";
cfg.line_sink = my_log_line;              /* every report line, for your own log */
cfg.app_info = my_app_info;               /* build string, scene, phase, extra lines */
cfg.watchdog_seconds = 10;
cfg.wrap_svcbreak = true;
crash_init(&cfg);
crash_thread_register("main", __stacksize__);
/* other threads: crash_thread_register("audio", stack_bytes) at their entry */
for (;;) { crash_wd_progress(); /* one frame */ }
```

- **Report format v1.** A report is a run of `[CRASH]` lines. The first one carries the version (`[CRASH] v1 data abort thread=main pc=... lr=... sp=... far=... fsr=... cpsr=...`, or `[CRASH] v1 fatal: <message> (thread=... pc=...)`). The next lines carry the registers, the phase, scene, frames, uptime and build, and the memory. Then comes the stack scan: `[CRASH] stack <words>`, the candidate return addresses. A hang adds a dump of every registered thread (SVC `0x3B`). The build string in the report selects the ELF; a PC tool can resolve the addresses with addr2line.
- **Outputs.** Each line goes to `svcOutputDebugString`, to your `line_sink` and to `report_path`. The report file is appended with `open`/`write`, so no heap is used.
- **Shutdown hooks.** `crash_add_shutdown_hook(stage, fn, user, order)`:
  - `CRASH_STAGE_SCREEN` runs before the crash screen: stop the app's own drawing (it must not wait for other threads or the GPU; do not call `C3D_Fini` or `gfxExit`, they wait for the GX queue);
  - `CRASH_STAGE_REPORT_END` runs at the end of a complete report: release audio;
  - `CRASH_STAGE_EXIT` runs on every exit the library makes: restore system settings and close files.
- **Crash screen.** Drawn by the CPU into the libctru frame buffers (`consoleInit` on both screens, `gfxFlushBuffers`, `gfxSwapBuffers`), never through citro3d or the GX queue, so a hung GPU cannot stop it. The library calls `gfxInitDefault` (a no-op while the app's gfx is up) and leaves the app's GPU stack as it is. The wait loop sleeps 16 ms per round and polls the keys; it uses `aptMainLoop` except after a watchdog report (citro3d's suspend hook would wait for the GX queue). `[CRASH] crash screen drawn` is logged only after the draw and the swap returned. `cfg.screen_dump` (test aid) writes both frame buffers as `<prefix>_top.ppm` and `<prefix>_bottom.ppm`.
- **Deadlines.** The watchdog thread ends the process if a report takes over 5 s before the screen is up, or if the exit takes over 4.5 s. A second fault inside the report ends the process at once. A fault on another thread while a report runs parks that thread.
- **Self tests.** `crash_test("segv" | "null" | "undef" | "fatal" | "break" | "hang" | "self")`. Set `cfg.test` and `cfg.test_frame` to run one at boot or at a frame. `self` calls the handler with made-up registers, because emulators such as Azahar never raise the guest's handler on a real fault.
- **Recovery.** `cfg.on_recovery` runs first in a report, before any card write, the thread dump, the hooks or the screen (it gets the report buffer, which keeps filling). If it returns true, no crash path ends the process by itself any more: a missed report deadline leaves the crashed thread where it is and the watchdog thread polls START instead; the guard is disarmed; a second fault only parks its thread, except on a thread marked with `crash_thread_essential()` (the recovery thread: a fault there ends the process, since nobody would serve the PC). The screen says "recovery: the updater waits for the PC" and the crashed thread waits for START or for `crash_recovery_exit()`; if it never got to that wait, `crash_recovery_exit()` ends the process itself.
- **Screens.** Both are written by the CPU with `ctrdk/fbtext.h` (8x8 libctru font straight into the RGB565 frame buffer, a kernel cache flush): no stdio (a crashed thread can hold the stdout lock), no GSP request (a hung GPU can stall GSP). The bottom needs to be RGB565 already (a libctru console leaves it so); the top is switched by `consoleInit` in a thread bounded to 2.5 s.
- **Watchdog and sleep.** A closed lid (APT sleep) is not counted as a hang. `svcGetThreadContext` is refused on a retail kernel (f8c007f4): the hang report's thread dump stops at the first refusal and after 2 s. The server keeps listening until a restart, push or launch arrives: `report` does not end it. `crash_recovery_exit()` called with no crash in progress (the updater's relaunch deadline, when the app's own exit path is stuck behind a hung GPU) ends the process itself: the EXIT hooks, then `aptExit` (the chainload) with a 4.5 s limit, then `svcExitProcess`.

## devupdate

> **Development builds only.** Anyone on the same network can install a title on the console while devupdate runs. Start it only in dev builds or behind a switch. Set a `token` if the network is shared. It exposes CIA install, relaunch and the report, and nothing else.

```c
#include "ctrdk/devupdate.h"

const char* sw = devupdate_launch_args();  /* switches this launch received ("" from the HOME Menu) */
DevUpdateConfig dc = {0};
dc.version = "1.2 #345";
dc.on_begin = pause_app;                   /* push/restart starts: pause at a safe point, mute audio */
dc.on_ready = finish_saves;                /* installed: let saves finish; true = relaunch now */
dc.on_resume = resume_app;                 /* no relaunch after all (an error, or --no-relaunch) */
dc.on_relaunch = leave_main_loop;          /* or NULL and poll devupdate_relaunch_requested() */
devupdate_start(&dc);
```

- **Protocol.** TCP port 5050. The PC sends a 64-byte header: magic `CDU1`, version, command, flags, payload size, CRC32, argument length, title ID and a 32-byte token. Then come the arguments and the payload. The console answers with text lines and ends each request with `done` or `error <code> <text>`. The full layout is at the top of `devupdate/devupdate.c`.
- **Install.** `AM_StartCiaInstall` on the SD card, then one `FSFILE_Write` per chunk as it arrives, so nothing is kept in RAM. The CRC is checked before `AM_FinishCiaInstall`, and any error calls `AM_CancelCIAInstall`, so a bad push leaves the old install working. This needs `am:net` (the example RSF has it). A 3dsx refuses installs unless `allow_3dsx_install` is set, as the bootstrap does.
- **Writes to AM** are always whole 64 KiB chunks (the last one short), whatever the network's segments. A failed push replies `error <code> <what>: stage=<stage> at=<offset> rc=<AM result> (install cancelled, old install kept)`. `push --stage` writes the CIA to `<files_dir>/stage.cia` through the app's store first, checks its CRC from the file, then installs from there; `push` retries that way by itself after a failed direct install (`--no-stage-fallback` stops it). `devupdate.py selftest` checks the request framing against a host build of the device's decoder (`proto.c`). Details: `docs/CTR_DEVKIT_PLAN.md`, "protocol, `--stage` and failure handling".
- **Relaunch and switches.** `restart <switches>` and a push with relaunch store the switches as APT deliver arguments (`aptSetChainloaderArgs`, prefixed `ctrdk:`) and chainload the title itself. At boot, `devupdate_launch_args()` reads them with `APT_ReceiveDeliverArg`. They belong to that one launch only. `devupdate_launched()` tells whether a devupdate relaunch started this process.
- **HOME and sleep.** An `aptHook` stops taking requests while the HOME Menu is open or the console sleeps. Sleep during a transfer cancels the install (`error 16 sleep`).
- **Recovery mode.** `devupdate_start` prepares a dormant thread, a socket buffer, the AM session and the title ID while the app is still healthy. After a crash, `devupdate_enter_recovery(report)`, called from the crash module's `on_recovery`, wakes that thread. The thread serves `ping`, `report` (the crash report, or the tail of `report_path` when there is no in-memory report, and the tail of `log_path`), `push` and `restart`. If the network is not up within `recovery_net_seconds` (negative: no limit), it ends the process. A request that was running when the crash came finishes on the server thread; its relaunch then goes through recovery's exit.
- **Progress model.** Every request records the steps it really goes through (connection, the app's own steps through `devupdate_step_begin/end`, receiving, CRC, staging on the SD card, AM start/write/finish+commit, files and queue commands, recovery entry, the relaunch) with their times, and its main stages ("Receive CIA", "Install CIA", "Restart game"). `devupdate_progress()` returns it; `devupdate_format()` turns it into a 40x30 screen (with a colour kind per row), `devupdate_fmt_bytes`, `devupdate_fmt_bar` and `devupdate_spinner` are the pieces. `on_status` is called on every change (bytes at most ~8 times a second), in recovery mode too (draw with the CPU only then). `on_recovery_exit` ends the process through the app; with the crash module, that is `crash_recovery_exit(relaunch)`.

### PC tool

```sh
export N3DS_IP=192.168.1.50                     # or --ip; Azahar: --ip 127.0.0.1
devupdate.py ping
devupdate.py push build/app.cia --switches "level=3 wdog=5" --wait 60
devupdate.py push build/app.cia --no-relaunch   # install only
devupdate.py restart level=3 wdog=5
devupdate.py report --out report.txt            # after a crash: the report and the log tail
devupdate.py launch 000400000FD88600 --switches "..."
devupdate.py bootstrap --cia build/app.cia --switches "..."   # first install, no FBI needed
```

`bootstrap` sends `devupdate-boot.3dsx` to the Homebrew Launcher with 3dslink (press Y there first). It waits for the bootstrap to answer, pushes the CIA, and the bootstrap installs it and jumps into it with the switches as deliver arguments. From then on, the installed title's own devupdate takes over.

### Live changes (`set`)

`devupdate.py set key=value [key=value ...]` sends each pair to the app's `DevUpdateConfig.on_set` callback while the title runs (no relaunch). The callback runs on the server thread: it checks the key against the app's own allow-list and queues the change, and the app applies it at a frame boundary. The device answers `ok <text>` and `done`, or `error 30 <reason>` (exit status 1). Without `on_set`, every set is refused. The library keeps no list of keys: which switches may change live is the app's decision.

### Files and the test-run queue

Wire format of `files get`: the argument is `get PATH [OFFSET [LENGTH]]`. Without OFFSET the reply is `file SIZE CRC`, the bytes, `done` (as before). With OFFSET it is `file N CRC TOTAL`: N bytes from OFFSET (at most LENGTH; none at or past the end), the CRC of those N bytes and TOTAL, the file size now. The PC continues at OFFSET+N. If TOTAL is smaller than its offset, the file was recreated and the PC starts again at 0. On the read-only root (`@/`) the console does one seek and one read of the range; in the app's own folder it reads the whole file through the store and cuts the range (the store has no range read). A console without range support answers `error 20 bad path`, and `devupdate.py` then falls back to a whole get.

Virtual files: an app may serve a path of the read-only root from memory (`DevUpdateConfig.virtual_read`; for example an app's RAM log as `@/latest.log` while the log is not written to the card). The callback gets the path relative to `files_ro_dir`, the offset, a buffer and its size, and returns the byte count and sets `*total` (the stream's size now); `(size_t)-1` means "not served now, read the real file". It runs on the server thread and must not block. The reply format is the same as for a real file (`file N CRC TOTAL` for a range), so the PC side needs nothing new; bytes the app no longer holds are the app's to fill (an app can answer them as one note line of the same length, `[log: N bytes lost]`, so the offsets the PC keeps stay valid). `report` sends its log tail through the same callback. On the PC, `LogFeed` (devupdate.py) follows a log from the app's live log socket when `--live-port` is given: the first line the app sends is `@@ livelog offset N` (the offset of the replay that follows), the stream is joined to the bytes already read, and range reads fill any hole; a failed socket falls back to range reads.

Two more commands, for running a series of tests on the console with nobody there (no live scripting; everything is sent first). Both work in one folder the app chooses with `files_dir` (a path relative to its working directory, e.g. `queue` for `sdmc:/3ds/<app>/queue/`); the PC cannot reach anything outside it.

```sh
devupdate.py files put walk.tpad other.bin [--dest sub]   # upload, CRC32 checked; stored as <files_dir>/[sub/]name
devupdate.py files ls [dir] | get remote [-o local] | rm path...
devupdate.py files get remote -o local --append           # a growing file (a log): only the bytes after the end of local
devupdate.py files get remote -o part --offset N [--length M]   # the bytes from N (at most M); prints the file size too
devupdate.py queue add manifest.json [more files...]      # uploads the padfiles it names, then adds the entries
devupdate.py queue list | clear | start | status
devupdate.py queue pull build/walk                        # results.txt and everything the entries collected
```

- **Store.** The files and the queue are written through `DevUpdateConfig.store`: callbacks for write, append, rename, remove, mkdir, flush and read. An app that keeps SD access on one core passes callbacks that queue the work there (TTYD does, onto its SD service); with `NULL` the library uses stdio. Recovery mode always uses stdio, because the app's SD layer may be what crashed. Listing and sizes use stdio on the server thread.
- **Manifest** (JSON, a list or `{"defaults": {...}, "entries": [...]}`). An entry:

  | Field | Meaning |
  |---|---|
  | `name` | letters, digits, `. _ -`, up to 40; used in file names |
  | `switches` | the app's switches for this run (up to about 600 bytes) |
  | `padfile` | optional: a local file, uploaded; the run gets `<queue_padfile_key>=<files_dir>/<name>` (key default `padfile`) |
  | `until` | optional: a pattern matched against each of the app's log lines; a match ends the entry (result `pass`) |
  | `frames` | optional: ends the entry (result `frames`) after that many app frames |
  | `timeout_s` | seconds from process start; the entry ends with result `timeout` (default 300) |
  | `collect` | app paths (e.g. `shots`) moved to `out/<run>_<N>_<name>/` when the entry ends |
  | `shots` | optional shorthand for a screenshot setting; needs `--shots-switches "shots={n}"` (the app's own switch text) and collects `shots` |

  The `until` pattern is matched by a small built-in matcher (newlib for the 3DS has no `regcomp`): literals, `.`, `[set]`, `[^set]`, ranges, `\d \w \s`, `* + ?` on one of those, `^`, `$` and `|` between alternatives. Groups and counts are refused when queued.
- **Running it.** `queue start` relaunches the title (the restart path: APT deliver arguments) for entry 1 with its switches plus `padfile=...` and `ctrdkq=1`. The launch that finds `ctrdkq=N` runs entry N. The app feeds the library two things: `devupdate_queue_log_line(line)` for each log line and `devupdate_queue_frame()` once per frame. The server thread ends the entry when one of them, the timeout, or `devupdate_queue_finish(result)` says so: it records a line in `results.txt` (`N, name, result, frames, ms, outdir, detail`, tab-separated), moves the `collect` paths, logs `[QUEUE] entry N <name> done result <result> ...` and relaunches for entry N+1. After the last entry it logs `[QUEUE] done` and relaunches with no switches. State lives in the launch arguments, so a cold start from the HOME Menu never continues a queue; `state.txt` only serves `queue status`.
- **A crash** in an entry goes to recovery mode as always; instead of waiting for the PC, the recovery thread records the entry as `crash` (the report goes to `out/.../crash.txt`) and relaunches for the next entry. A hung relaunch (the app's exit path does not end the process within 8 s) is ended by the server thread.
- **Files in `files_dir`:** `queue.txt` (entries, tab-separated), `state.txt`, `results.txt`, `out/`, and the uploaded files.
- **Walks are for milestones.** A queue ties the console up for as long as its entries take; keep routine checks in an emulator.

### The same commands on Azahar

The tool and any harness built on it target hardware or Azahar alike; only `--ip` changes. Azahar's sockets are the host's, so the guest's port 5050 is `127.0.0.1:5050`. One long-lived headless instance serves many commands:

```sh
devupdate.py azahar-session start --profile ~/azahar-dev --boot build/app.cia   # Xvfb, waits for ping
devupdate.py --ip 127.0.0.1 push build/app.cia --no-relaunch
devupdate.py azahar-session stop --profile ~/azahar-dev                          # only this instance
```

Azahar cannot do the APT relaunch. `azahar-session start --supervise` emulates it for a test: it creates `sdmc:/3ds/ctrdk-emulate-relaunch`, and the library, which relaunches by writing the next launch's arguments to `sdmc:/3ds/ctrdk-launch-args.txt` when that marker exists (never on a console), leaves them there as it ends the process. A supervisor process sees the file, ends the instance if it is still around and starts Azahar on the same title again; the new process reads and deletes the file where `devupdate_launch_args()` would have had APT's deliver arguments. A restart, a push with relaunch and a queue's next entry then work in Azahar. What it cannot show is whether APT really keeps the arguments (hardware only).

`azahar-session` takes one of the machine's Azahar slots (flock'd slot files, `AZAHAR_MAX`, default 3; a project can hand the slots to its own `run_azahar.py` with `slot_hook_dir`, see "Project defaults"), and the Azahar process holds the slot for as long as it runs. `stop` ends only the processes of that session.

What Azahar can and cannot show, as checked with this kit:
- **Works in Azahar:**
  - the sockets and the protocol;
  - the CRC refusal (the install is cancelled);
  - the AM streaming install, also over the running title (3 pushes in a row to one instance);
  - recovery mode: ping, report, a refused and a good push after a crash.
- **Does not work in Azahar:**
  - Any APT application jump (relaunch, `restart`, the bootstrap's jump). The Flatpak Azahar's Qt frontend aborts (`std::out_of_range`) or never starts the new title. So the deliver arguments of a relaunch can only be checked on hardware.
  - Keeping the old install after a cancelled push. Azahar's AM writes the CIA straight into the installed title's content folder and deletes it on cancel, so a refused push over an installed title removes that install there. The console's AM imports to a temporary area, but this has to be checked on hardware.

## arm9link

> **Development builds only, and optional.** The ARM11 client of the shared-memory channel to ARM9 modules loaded by a
> chainloaded FIRM (docs/ARM9_COPROCESSOR_DESIGN.md). The protocol: `include/ctrdk/arm9link_proto.h`. With no ARM9 module
> the client still runs and costs a few microseconds per frame; nothing breaks.

Link `ctrdk_arm9link`, include `ctrdk/arm9link.h`. `a9l_init` allocates one 4 KB aligned block in linear memory (control
block, in-ring, out-ring, heap guard table, crash area) and publishes its magic last. Then:

- `a9l_heartbeat(role, stage)` plain stores from any thread; `a9l_frame_end(frame, ticks, n)` once per frame on one thread
  (frame record, ring publish, two cache cleans); `a9l_log` / `a9l_vlog` binary log records (format string address plus up to
  six 32-bit arguments, no `%s`, no 64-bit or float; returns -1 for such a format so the caller formats text); `a9l_event`;
  `a9l_request` and `a9l_poll_out` for the ARM9 answers; `a9l_present` (an ARM9 module is alive, checked once a second);
  `a9l_pause` (HOME, sleep); `a9l_guard_add/remove`; `a9l_exit` first thing of the exit path (zeroes the magic).
- Nothing blocks. A full ring or a busy lock drops the record and counts it (`a9l_stats`).
- Cache rule: the client uses `svcStoreProcessDataCache` (clean only) to publish, so the ExHeader must allow SVC 0x52, 0x53
  and 0x54. A cache line that both sides write (the two ring headers, request/ack) is cleaned whole: the ARM9 must keep its
  own private copy of the index it owns and treat the block copy as write-only.

Host side: `arm9link/a9l_decode.py` decodes record streams and the hang dump (an `A9lDumpHdr` inside the additional-data
section of a Luma ARM9 dump) with the game ELF for the format strings; `devupdate.py luma-dumps --parse FILE --elf E`
prints it. Tests: `python3 -I arm9link/test_a9l_decode.py`.

## supervisor

> **Development builds only, and optional.** Do not ship it, and do not call the client in a release. It needs Luma3DS: Luma's sm does not check service access, and its kernel extension gives the process list and title IDs. The design, the facts behind it (verified or not) and the test plan: `docs/CTR_DEVKIT_PLAN.md`, "Supervisor".

```sh
cmake -S supervisor -B build/supervisor -G Ninja -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/3DS.cmake && cmake --build build/supervisor   # ctrdk-supervisor.cia, .cxi, ctrdk-supervisor-app.3dsx
devupdate.py --ip $N3DS_IP supervisor ping          # pong supervisor version=... kind=sysmodule uptime=... game=<tid> state=running ...
devupdate.py --ip $N3DS_IP supervisor status        # status key=value lines (heartbeat, watch, last action)
devupdate.py --ip $N3DS_IP supervisor push build/app.cia --switches "map=x"   # terminate, install, GPU reset, launch
devupdate.py --ip $N3DS_IP supervisor terminate | launch "map=x" | watch 60 | reboot [--hard|--dry] | exit
devupdate.py --ip $N3DS_IP supervisor log [--prev|--crash|--sv]   # the app's logs, also when the app is gone
devupdate.py --ip $N3DS_IP supervisor files get @/crash.txt | ls @/gpuhang     # read-only
devupdate.py --ip $N3DS_IP supervisor self-update build/3ds/supervisor/ctrdk-supervisor.cia
devupdate.py --ip $N3DS_IP loop manifest.json      # the unattended runner; results in build/loop/<run>/
devupdate.py supervisor check build/3ds/supervisor/ctrdk-supervisor.cia   # loader's checks on the PC (svcheck.py)
devupdate.py --ip $N3DS_IP supervisor title 000400000F800100 | launch     # another title (ftpd), then back
devupdate.py --ip $N3DS_IP supervisor autostart status|on|off            # power-on start (default off)
devupdate.py --ip $N3DS_IP luma-dumps [--sv] [--elf E --process NAME]    # sdmc:/luma/dumps, parsed
devupdate.py --ip $N3DS_IP debug snap --build 747     # every thread's registers and stack, symbolized
devupdate.py --ip $N3DS_IP debug gdb --hang --build 747                  # batch gdb: all backtraces, detach
devupdate.py --ip $N3DS_IP debug gdb --launch --crash --switches "map=x"  # boot crash: run to the fault
devupdate.py --ip $N3DS_IP debug gdb --break 'func if x > 3' --hits 5 --read sym:8
devupdate.py --ip $N3DS_IP debug gdb --interactive    # or: arm-none-eabi-gdb -ex 'target remote | devupdate.py ... debug pipe'
python3 devupdate/test_ctrdk_dbg.py   # host tests (stub, gdb, svcheck, dumps)
```

- **What it is.** The title is `0004013000FD8A02`. PM starts it on demand, and then it runs outside the app until the console reboots. Nothing starts it at boot unless the owner turns on autostart (below).
- **Where it loads from (boot safety, 2026-11-30).** Default: the SD file `sdmc:/luma/sysmodules/0004013000FD8A02.cxi`, which Luma3DS's loader uses when its option "Enable loading external FIRMs and modules" is on. The NAND title (AM install) is used only when `sdmc:/3ds/ctrdk/sv_nand` exists: on the owner's New 3DS loader failed to read its code from NAND and the whole console stopped. Any loader failure stops the console, so the client never starts the module blind: a kill switch file (`sdmc:/3ds/ctrdk/nosupervisor`; an app can add its own), a marker for a start that never returned (`sv_launch.pending`: the next starts are blocked), and a preflight that checks the file the way loader will (`sv_launch.failed` says why). `svcheck.py` runs the same checks on the PC, and `supervisor push`/`self-update` of the module refuse a file that fails them. Each fault in it ends it quietly (an exception handler on each thread, `svcBreak` wrapped), never with an exception screen. It uses no APT session and no HID; GSP only for the GPU-reset attempt between ending and launching the app. It is a Base-region module like Luma3DS's own sysmodules, with a fixed 0x31000-byte heap; its soc:U context (0x60000) is allocated from the SYSTEM region as Rosalina does. Each start-up step is written (flushed) to `sdmc:/3ds/ctrdk/sv_stage.txt` and answered by `ctrdk:sv` command 3 / `ctrdk_supervisor_stage()`, so a silent stop is readable.
- **Protocol.** It uses devupdate's `CDU1` header and reply lines on port 5051. `ping` (1), `push` (2) and `files` (6, read-only) have devupdate's numbers and wire format; the supervisor's own commands are `0x100` and up (status, terminate, launch, watch, reboot, exit). Configuration is in `sdmc:/3ds/ctrdk/supervisor.cfg`; every key (watchdog, GPU reset level, NS or PM launch, NDM hold, log) is listed in `include/ctrdk/supervisor.h`. Its log is `sdmc:/3ds/ctrdk/supervisor.log`. The watchdog runs on its own thread (`wd.c`, core 3 when the kernel allows), needs no network, never ends a game that still runs, and reboots through a ladder with a persistent limit instead of giving up; breadcrumbs in `sv_state.txt` and `sv_crumbs.log` (`docs/SUPERVISOR_PM_PANIC.md` section 6).
- **Launch arguments.** A module cannot give APT deliver arguments, so a launch writes `ctrdk:<switches> ctrdk_from=supervisor` to `sdmc:/3ds/ctrdk-launch-args.txt`; `devupdate_launch_args()` reads (and deletes) it when APT gave none.
- **Watchdog.** Off until `watch N` (or `watch=N` in the config). No change of the heartbeat's frame value for N s (4 N while `loading`; never while `paused` or `recovery`) -> terminate, GPU reset, relaunch with the last switches; at most 2 per push, then it disarms itself.
- **Client** (link `ctrdk_supervisor_client`):
  - `ctrdk_supervisor_install(cia_path, game_tid, port, &res)` writes the CIA's NCCH to the SD file (or, with `sv_nand`, installs the CIA to NAND through AM), clears the block files and makes one guarded start. It refuses any other title ID, and the SD route without Luma's external-modules option. It ends an older running copy first, so it is also the update, and then starts the new one: no reboot.
  - `ctrdk_supervisor_uninstall(&res)` ends it and deletes the SD file and the NAND title.
  - `ctrdk_supervisor_clear_block()`, `ctrdk_supervisor_autostart(on, why, n)`, `ctrdk_supervisor_snapshot(out, max, &index)`.
  - `ctrdk_supervisor_status(&st)` tells whether it is installed and whether it runs.
  - `ctrdk_supervisor_ensure()` starts it if it is installed and not running, and records the app's title ID and working directory (`game=`, `dir=`) in the config. Call it first thing in `main()`, so every launch after a reboot brings it back.
  - `ctrdk_supervisor_heartbeat(frame, flags)` from the frame loop: it only stores two words; a low-priority client thread sends them to the service `ctrdk:sv` once per second, and starts the supervisor again (`ensure()`) when the service is gone (after its self-update).
- **Debugger** (`supervisor/dbg.c`, `gdbstub.c`; PC: `devupdate/ctrdk_dbg.py`). The module debugs the game itself with the kernel's debug SVCs; Rosalina's debugger and its menu are not needed. `snap` (0x108) attaches, writes every thread's registers and stack top (also to `sdmc:/3ds/ctrdk/snap/`), and detaches; the watchdog takes one before a relaunch of a process that still runs, and the app's hang report asks for one (`ctrdk_supervisor_snapshot`, `CrashConfig.remote_threads`), because `svcGetThreadContext` is a stub in the kernel. `gdb` (0x109) turns the socket into the GDB remote protocol, attached to the running game or to the game launched stopped at its entry. Off with `debug=0` in the config. Design and facts: `docs/CTR_DEVKIT_PLAN.md`, "Debugger".
- **Azahar** cannot start a custom system module. `ctrdk-supervisor-app.3dsx` runs the same server as an ordinary app, for protocol tests: `devupdate.py azahar-session start --boot .../ctrdk-supervisor-app.3dsx --wait 0`, with `port=` in the profile's `sdmc/3ds/ctrdk/supervisor.cfg`. It sends itself heartbeats through the real client (`app_hb_stop=N` freezes them after N s, for the watchdog) and defaults to `gpureset=0` (Azahar has no `ResetGpuCore`, and its `AcquireRight` from the holder ends the emulator). This is not the same as `azahar-session --supervise`, which is the PC-side relaunch stand-in for Azahar.

## Project defaults (`ctrdk-devupdate.json`)

`devupdate.py` has no app-specific defaults. An app keeps its own folder names in a JSON file `ctrdk-devupdate.json` in the directory above the kit (the superproject root when the kit is a git submodule at `libs/ctr-devkit`), or names a file with `$CTRDK_CONFIG`. Every key is optional; a command-line flag beats the environment, the environment beats the file, the file beats the built-in default.

| Key | Env | Default | Meaning |
|---|---|---|---|
| `ftp_game_dir` | `CTRDK_FTP_GAME_DIR` | `/3ds/devupdate` | the app's folder on the card (`@/` over FTP; `--ftp-game-dir`) |
| `ftp_dir` | `CTRDK_FTP_DIR` | `<ftp_game_dir>/queue` | the queue folder (`--ftp-dir`) |
| `switch_file` | `CTRDK_SWITCH_FILE` | `3ds/devupdate/switches.txt` | the app's switch file on the SD card (azahar-session writes `devupdateport=` into it) |
| `slot_name` | `CTRDK_SLOT_NAME` | `ctrdk-azahar` | name of the folder of the Azahar slot lock files |
| `slot_hook_dir` | `CTRDK_SLOT_HOOK_DIR` | none | a directory (relative to the file) with a `run_azahar.py` that has `acquire_slot(kind=, wait_s=)`, `_slot_index`, `_slot_fd`; it then owns the slots |

## Design notes

Comments in the source refer to design documents (`docs/CTR_DEVKIT_PLAN.md`, `docs/ARM9_COPROCESSOR_DESIGN.md`, `docs/CORE3_TESTS.md`, `docs/PORT_3DS_EXIT_ROOTCAUSE.md`) that are not part of this repository yet.
