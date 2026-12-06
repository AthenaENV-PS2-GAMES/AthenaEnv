#!/usr/bin/env python3
"""Run the installed PCSX2 Flatpak with isolated data and stop after an artifact/marker.

The data path must contain PCSX2/inis/PCSX2.ini (PCSX2 appends that subdir).
Only the process group created by this invocation is stopped. No settings,
BIOS or memory cards in the operator's default profile are modified.
"""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--share-root', type=Path, required=True)
    parser.add_argument('--data-path', type=Path, required=True)
    parser.add_argument('--elf', type=Path)
    parser.add_argument('--iso', type=Path, help='disc image to mount or boot')
    parser.add_argument('--log', type=Path, required=True)
    parser.add_argument('--artifact', type=Path, help='Bench report, complete with frames')
    parser.add_argument('--marker', help='success marker in the emulation log')
    parser.add_argument('--failure-marker', help='stop on an explicit failure marker')
    parser.add_argument('--timeout', type=float, default=120)
    parser.add_argument('--snapshot-marker', help='capture render window after this log marker')
    parser.add_argument('--snapshot', type=Path)
    parser.add_argument('--snapshot-point', nargs=2, action='append', default=[],
                        metavar=('MARKER', 'PNG'), help='repeat for additional visual checkpoints')
    parser.add_argument('--x11', action='store_true', help='use Qt X11 for window-scoped captures')
    args = parser.parse_args()
    if not args.artifact and not args.marker:
        parser.error('--artifact or --marker is required')
    if not args.elf and not args.iso:
        parser.error('--elf or --iso is required')
    if bool(args.snapshot_marker) != bool(args.snapshot):
        parser.error('--snapshot-marker and --snapshot must be used together')
    snapshots = [(marker, Path(path)) for marker, path in args.snapshot_point]
    if args.snapshot:
        snapshots.append((args.snapshot_marker, args.snapshot))
    if snapshots and not args.x11:
        parser.error('window snapshots require --x11')
    shared = args.share_root.resolve()
    for path in (args.data_path, args.elf, args.iso, args.log, args.artifact, *(p for _, p in snapshots)):
        if path and not path.resolve().is_relative_to(shared):
            parser.error('all paths must be inside --share-root')
    if not (args.data_path/'PCSX2/inis/PCSX2.ini').is_file():
        parser.error('isolated PCSX2/inis/PCSX2.ini is missing')
    if (args.log.exists() or (args.artifact and args.artifact.exists()) or
            any(path.exists() for _, path in snapshots)):
        parser.error('refusing to reuse existing evidence')
    command = ['flatpak', 'run', '--filesystem='+str(shared)]
    if args.x11:
        command += ['--nosocket=wayland', '--socket=x11', '--env=QT_QPA_PLATFORM=xcb',
                    '--env=DISPLAY='+os.environ.get('DISPLAY', ':0')]
    command += ['net.pcsx2.PCSX2', '-batch', '-nogui', '-datapath', str(args.data_path.resolve()),
                '-logfile', str(args.log.resolve())]
    if args.elf:
        command += ['-elf', str(args.elf.resolve())]
    if args.iso:
        command += [str(args.iso.resolve())]
    deadline = time.monotonic() + args.timeout
    snapshot_at = {}
    saved = {}
    snapshot_errors = {}
    outcome = 'timeout'
    with args.log.with_suffix('.console.log').open('x') as console:
        process = subprocess.Popen(command, stdout=console, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            while time.monotonic() < deadline:
                log = args.log.read_text(errors='replace') if args.log.exists() else ''
                for marker, path in snapshots:
                    if path in saved or path in snapshot_errors or marker not in log:
                        continue
                    now = time.monotonic()
                    due = snapshot_at.setdefault(path, now + .5)
                    if now < due:
                        continue
                    try:
                        from PIL import ImageGrab
                        windows = subprocess.check_output(
                            ['xdotool', 'search', '--onlyvisible', '--class', '(pcsx2|PCSX2)'],
                            text=True).split()
                        geometry = subprocess.check_output(
                            ['xdotool', 'getwindowgeometry', '--shell', windows[-1]], text=True)
                        pos = dict(line.split('=', 1) for line in geometry.splitlines() if '=' in line)
                        x, y, w, h = (int(pos[k]) for k in ('X', 'Y', 'WIDTH', 'HEIGHT'))
                        ImageGrab.grab(bbox=(x, y, x+w, y+h)).save(path)
                        saved[path] = str(path)
                    except (OSError, ImportError, IndexError, subprocess.CalledProcessError) as error:
                        snapshot_errors[path] = str(error)
                if args.artifact and args.artifact.exists():
                    try:
                        report = json.loads(args.artifact.read_text())
                    except (OSError, ValueError):
                        report = {}
                    if report.get('frames') and report.get('status') != 'running':
                        outcome = 'passed' if report.get('status') == 'completed' else 'report-error'
                        break
                if args.marker and args.marker in log:
                    if len(snapshot_at) == len(saved) + len(snapshot_errors):
                        outcome = 'passed'
                        break
                if args.failure_marker and args.failure_marker in log:
                    outcome = 'guest-failed'
                    break
                if 'Uncaught ' in log:
                    outcome = 'uncaught-error'
                    break
                if process.poll() is not None:
                    outcome = 'exited-without-evidence'
                    break
                time.sleep(.25)
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
    if outcome == 'passed' and len(saved) != len(snapshots):
        outcome = 'missing-snapshot'
    manifest = {'command': command, 'outcome': outcome, 'exit_code': process.returncode,
                'termination': 'own process group stopped after evidence or timeout; guest Loop.stop does not exit PCSX2',
                 'snapshot': saved.get(args.snapshot),
                'snapshot_error': snapshot_errors.get(args.snapshot),
                'snapshots': list(saved.values()),
                'snapshot_errors': {str(path): message for path, message in snapshot_errors.items()}}
    args.log.with_suffix('.launch.json').write_text(json.dumps(manifest, indent=2)+'\n')
    print(outcome + ': ' + str(args.log), flush=True)
    return 0 if outcome == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
