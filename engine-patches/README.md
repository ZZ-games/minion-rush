# Minion Rush rebuild: changes waiting to go in

Copy these over the files in `D:\Minion Game`, then run `port\build.cmd` and `work\make_site.py`:

| File here | Goes to | What it does |
|---|---|---|
| shim_posix.c | arc\runtime\src\ | Crash fix: frees the memory the engine borrows for level files (was leaking until "out of WebAssembly address space") |
| shim_jni.c | arc\runtime\src\ | Tilt: notes when the engine calls GameSensorMgr.EnableMotion(true/false) |
| game_hooks.c | arc\runtime\src\ | Tilt: `arecomp_set_tilt(x, y, z)` (set by the page) and `arecomp_tilt_frame`, which calls the engine's `GameSensorMgr.nativeAccelerator(x, y, z)` every frame with raw m/s^2 device-axis values, as Gameloft's Java does |
| main_web.c | arc\runtime\src\ | Tilt: the frame loop calls `arecomp_tilt_frame` |
| shell.html | arc\runtime\web\ | ZZ intro, auto restart on out-of-memory, A/D tilt keys, 429 retries (already live on GitHub) |
| build.cmd | port\ | -O3 instead of -O2; exports `_arecomp_set_tilt` |

Still to do after this build (needs a run with logs first):
- GL on the render thread (OffscreenCanvas): check which thread calls eglMakeCurrent, then transfer the canvas to it
- Why the game's own splash (sprite_splash_logo_1/2, sprite_universal_studios) draws black
- Logging off by default (?log=1 to turn it on)

Test after building: play a long session and watch "address space used by maps" stay flat. On the tilt part the log
shows `[sensor] EnableMotion(true)`; hold A/D. If steering is backwards, open the game with `?tiltflip=1` (and fix the
default). Tilt is fed on X, raw (right edge down = negative x); the engine scales by 0.1 and mirrors x itself.
