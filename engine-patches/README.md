# Minion Rush rebuild: changes waiting to go in

Copy these over the files in `D:\Minion Game`, then run `port\build.cmd` and `work\make_site.py`:

| File here | Goes to | What it does |
|---|---|---|
| shim_posix.c | arc\runtime\src\ | Crash fix: frees the memory the engine borrows for level files (was leaking until "out of WebAssembly address space") |
| shim_jni.c | arc\runtime\src\ | Tilt: notes when the engine calls GameSensorMgr.EnableMotion(true/false) |
| game_hooks.c | arc\runtime\src\ | Tilt: `arecomp_set_tilt(x, y, z)` (set by the page) and `arecomp_tilt_frame`, which calls the engine's `GameSensorMgr.nativeAccelerator(x, y, z)` every frame with raw m/s^2 device-axis values, as Gameloft's Java does |
| main_web.c | arc\runtime\src\ | Tilt: the frame loop calls `arecomp_tilt_frame` |
| shell.html | arc\runtime\web\ | ZZ intro, auto restart on out-of-memory, A/D tilt keys, 429 retries (already live on GitHub) |
| assets.js | arc\runtime\web\ | Loader: retries busy-host (429) requests, and a failed file-list download is retried later instead of remembered |
| build.cmd | port\ | -O3 instead of -O2; exports `_arecomp_set_tilt` |

Still to do after this build (needs a run with logs first):
- Too many threads: the game runs ~49 threads by its first run; each beyond the pool of 8 is a new browser worker
  started mid-game (heavy on iPad memory; the "worker sent an error" / "thread::detach failed" crashes). Most are
  online-service threads that only sit waiting in this offline port: find them (shim_threads.c logs every
  "guest thread N started (entry 0x...)") and don't start the ones that only serve the network.
  Census from a first session (boot -> tutorial skip -> menu -> first run, 2026-12-11): 32 guest threads, 28 of
  them parked in cond_wait for good; 42 thread workers had to be started mid-game on top of the pool of 8.

  | entry (libDespicableMe.so) | threads | parked for good | stack |
  |---|---|---|---|
  | 0xe77a9c | 11 | 11 | 1024 KB |
  | 0x107bfac | 10 | 7 | 1024 KB |
  | 0x1188830 | 2 | 0 | 1024 KB |
  | 0xf7fc98 | 2 | 2 | 1024 KB |
  | 0x50109c, 0x954f7c, 0xf3b200, 0x1028ce8, 0x11051c4, 0xf7ce60, 0xf62428 | 1 each | 0 | 1024 KB |

  Next: identify 0xe77a9c and 0x107bfac in the APK (symbol, strings they touch, who calls pthread_create with
  them). If they are network/online worker pools, start them parked-on-demand or not at all.
- GL on the render thread (OffscreenCanvas): check which thread calls eglMakeCurrent, then transfer the canvas to it
- Why the game's own splash (sprite_splash_logo_1/2, sprite_universal_studios) draws black
- Logging off by default (?log=1 to turn it on)

Test after building: play a long session and watch "address space used by maps" stay flat. On the tilt part the log
shows `[sensor] EnableMotion(true)`; hold A/D. If steering is backwards, open the game with `?tiltflip=1` (and fix the
default). Tilt is fed on X, raw (right edge down = negative x); the engine scales by 0.1 and mirrors x itself.
