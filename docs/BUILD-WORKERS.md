# Build workers

How many compile jobs a build runs at once, and what the build tools read to decide it.

| Read | From | Meaning |
| --- | --- | --- |
| `--jobs N` | the tool's command line (`{jobs}` in a `setup.json` step) | Exactly N jobs. |
| `PORT_JOBS` | environment, set by the launcher's setup for every build step | The default of `--jobs` when the option is not given. |
| `PORT_WORKERS_AUTO=1` with a jobserver in `MAKEFLAGS` | environment, set by the launcher's worker monitor | The build is started without a jobs option: Ninja takes its jobs from the jobserver, and the monitor adds or removes jobs while the build runs, following the free RAM and the CPU. |

The monitor and the launcher's setting (Settings > Recompilation workers: automatic, recompiler default, or a fixed
number) live in port-installer (`tools/port-installer/setup/port_workers.py`, described in its
`docs/DEVELOPING.md`). Without the launcher nothing changes: the tools use `--jobs` or their own default.

Change here when a build command is added: the helpers are `parallel_args()` and `env_jobs()` in `tools/ps2port/ps2port.py` (step `compile`) and in the profiles' `scripts/build_native.py` and `scripts/build_loop.py`; a profile that builds from a `.cmd` does the same in a few lines of its own. Every `cmake --build` takes its jobs option from `parallel_args()`,
and `--jobs` defaults to `env_jobs()`; a new build command must do the same, or the monitor cannot move its jobs.
