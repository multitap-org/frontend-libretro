# frontend-libretro

What every multitap libretro frontend shares on top of host-libretro and
frontends-common: the core session (run a core in a window: video texture,
audio, timing, input, savestates), rewind and its DVR, core options storage
and cache, keyboard and fixed controls, the catalog of installed cores, the
signed index of downloadable cores and the core downloader. No UI of its own.

Its log lines go through hosts-common's `host_log`, never `SDL_Log`, so the
program's log level applies to all of them.

A library: it doesn't build on its own. A frontend adds it as a submodule,
after host-libretro and frontends-common.

MIT License (see LICENSE).
