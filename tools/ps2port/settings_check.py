#!/usr/bin/env python3
"""settings_check: checks that the PC settings the launcher writes reach a running PS2 port.

usage: python tools/ps2port/settings_check.py --port DIR [--seconds N] [--only NAME ...]

The runtime reads pc-settings.ini in the port folder (ps2xRuntime/src/lib/host_pc_menu.h, load()) and logs once
what is in force ("[pc-menu] settings: ..."); it reports the frame rate every 5 s ("[perf] game_fps=...") and the
Vulkan output says how it started ("[port_gfx] Vulkan on <card> (WxH, vsync, scaler)"). For each case this writes
the keys, runs the built game as `ps2port.py play` does for a few seconds, stops it and checks that output.
pc-settings.ini is restored afterwards (removed again when there was none).
"""
import argparse
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ps2port  # noqa: E402

# name: ({pc-settings.ini key: value}, {field of the "[pc-menu] settings" line: value}, extra checks)
# extra: a regex that must appear, or ('fps', lo, hi) on the highest game_fps report.
CASES = {
    'fps-60': ({'fps_limit': 60}, {'fps_limit': '60'}, [('fps', 55, 62)]),
    'fps-30': ({'fps_limit': 30}, {'fps_limit': '30'}, [('fps', 27, 32)]),
    'vsync-on': ({'vsync': 1}, {'vsync': '1'}, []),
    'aspect': ({'aspect': 1}, {'aspect': '1'}, []),
    'res-720p': ({'res_w': 1280, 'res_h': 720}, {'res': '1280x720', 'scale': '2'}, []),
    'fxaa': ({'fxaa': 1}, {'fxaa': '1'}, []),
    'filter-nearest': ({'filter': 0}, {'filter': '0'}, []),
    'filter-fsr': ({'filter': 2}, {'filter': '2'}, []),
    'vulkan-fsr': ({'api': 1, 'filter': 2}, {'api': '1'}, [r'\[port_gfx\] Vulkan on .*FSR']),
    'vulkan-dlss': ({'api': 1, 'filter': 3}, {'api': '1', 'filter': '3'}, [r'\[port_gfx\] Vulkan on .*DLSS']),
    # DLSS 5 needs nvngx_dlssnr.dll next to the game (the player's own file; not staged here)
    'vulkan-dlss5': ({'api': 1, 'filter': 3, 'dlss5': 1}, {'api': '1'}, [r'\[port_gfx\] DLSS 5 ready']),
}
SETTINGS = re.compile(r'\[pc-menu\] settings: (.*)')


def write_ini(path, base, writes):
    lines = [l for l in (base or '').splitlines() if l.split('=', 1)[0] not in writes]
    lines += [f'{k}={v}' for k, v in writes.items()]
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--port', required=True)
    ap.add_argument('--work')
    ap.add_argument('--seconds', type=float, default=40)
    ap.add_argument('--only', nargs='*')
    args = ap.parse_args()
    port = ps2port.Port(args.port, args.work)
    exe = ps2port.game_exe(port)
    env_args = argparse.Namespace(installer=None, no_hot=True)
    base_env = ps2port.game_env(port, env_args)
    ini = port.observed.parent / 'pc-settings.ini'
    original = ini.read_bytes() if ini.is_file() else None
    failed = 0
    try:
        for name, (writes, expect, extra) in CASES.items():
            if args.only and name not in args.only:
                continue
            write_ini(ini, original.decode('utf-8', errors='replace') if original else '', writes)
            ps2port.stage_video(port, exe)   # nvngx_dlss.dll staged or removed from the ini, as play does
            env = dict(base_env)
            env.pop('PS2X_FPS_LIMIT', None)   # the ini decides here
            log = port.observed.parent / 'settings_check.log'
            with log.open('wb') as out:
                p = subprocess.Popen([str(exe), str(port.elf_path)], cwd=port.observed.parent, env=env, stdout=out,
                                     stderr=subprocess.STDOUT)
                try:
                    p.wait(args.seconds)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
            text = log.read_text(encoding='utf-8', errors='replace')
            log.unlink()
            lines = SETTINGS.findall(text)
            got = dict(re.findall(r'(\w+) (\S+?)(?:,|$)', lines[0])) if lines else {}
            fps = [float(v) for v in re.findall(r'game_fps=([\d.]+)', text)]
            missing = [] if lines else ['no "[pc-menu] settings" line']
            missing += [f'{k}={got.get(k)} (want {v})' for k, v in expect.items() if lines and got.get(k) != v]
            for e in extra:
                if isinstance(e, tuple):
                    if not fps or not (e[1] <= max(fps) <= e[2]):
                        missing.append(f'fps {fps[-6:]} (want {e[1]}-{e[2]})')
                elif not re.search(e, text):
                    missing.append(e)
            print(f'{"ok  " if not missing else "FAIL"} {name}' + (f'  {missing}' if missing else ''))
            if lines:
                print('       ' + lines[0][:220])
            for l in re.findall(r'\[port_gfx\][^\n]*', text)[:1]:
                print('       ' + l[:160])
            if fps:
                print('       fps: ' + ' '.join(f'{v:.0f}' for v in fps[-10:]))
            failed += bool(missing)
            time.sleep(2)
    finally:
        if original is None:
            ini.unlink(missing_ok=True)
        else:
            ini.write_bytes(original)
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
