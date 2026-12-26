#!/usr/bin/env python3
"""Manage local FFmpeg inputs for one emulator instance."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import signal
import struct
import subprocess
import tempfile
import time


PORTS = ('HDMI1', 'HDMI2', 'HDMI3', 'AV')


def capture_devices():
    """Filter metadata and output nodes without starting a capture."""
    for node in sorted(Path('/dev').glob('video[0-9]*')):
        try:
            with node.open('rb', buffering=0) as device:
                caps = bytearray(104)
                fcntl.ioctl(device, 0x80685600, caps)  # VIDIOC_QUERYCAP
            flags, local = struct.unpack_from('=II', caps, 84)
            if (local if flags & 0x80000000 else flags) & 1:
                yield str(node), caps[16:48].split(b'\0')[0].decode(errors='replace')
        except OSError:
            continue


def publish(path, value):
    with tempfile.NamedTemporaryFile('w', dir=path.parent, delete=False) as tmp:
        json.dump(value, tmp)
    os.replace(tmp.name, path)


def start(source, frame, log):
    cmd = ['ffmpeg', '-nostdin', '-hide_banner', '-loglevel', 'error', '-y',
           '-threads', '2']
    audio = False
    if source == 'test':
        cmd += ['-re', '-f', 'lavfi', '-i', 'testsrc2=size=1920x1080:rate=25']
    elif source.startswith('/dev/video'):
        if source not in dict(capture_devices()):
            raise ValueError('Capture device unavailable')
        cmd += ['-f', 'v4l2', '-i', source]
    elif Path(source).is_file():
        cmd += ['-re', '-stream_loop', '-1', '-i', source]
        if Path(str(frame) + '.pcm').is_fifo():
            probe = subprocess.run(
                ['ffprobe', '-v', 'error', '-select_streams', 'a:0',
                 '-show_entries', 'stream=codec_type', '-of', 'csv=p=0',
                 '-i', source], capture_output=True, timeout=5)
            audio = b'audio' in probe.stdout
    else:
        raise ValueError('Video file not found')
    cmd += ['-map', '0:v:0', '-an', '-filter_threads', '2', '-vf',
            'fps=25,scale=1920:1080:force_original_aspect_ratio=decrease,'
            'pad=1920:1080:(ow-iw)/2:(oh-ih)/2', '-pix_fmt', 'bgra',
            '-threads', '2', '-c:v', 'rawvideo', '-f', 'image2',
            '-update', '1', '-atomic_writing', '1', str(frame)]
    if audio:
        cmd += ['-map', '0:a:0', '-ac', '2', '-ar', '48000', '-f', 's16le',
                str(frame) + '.pcm']
    with log.open('wb') as errors:
        return subprocess.Popen(cmd, stderr=errors)


def stop(proc):
    if proc and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=1)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def manage(root, initial):
    running = True
    jobs = {}
    pending = {}

    def shutdown(*_):
        nonlocal running
        running = False

    signal.signal(signal.SIGTERM, shutdown)
    signal.signal(signal.SIGINT, shutdown)
    try:
        while running:
            for port in PORTS:
                frame = root / (port + '.bgra')
                request = root / (port + '.request')
                status = root / (port + '.status')
                log = root / (port + '.log')
                if request.exists():
                    claimed = request.with_suffix('.reading')
                    request.replace(claimed)
                    source = json.loads(claimed.read_text())
                    claimed.unlink()
                    initial.pop(port, None)
                else:
                    source = initial.pop(port, None)
                if source is not None:
                    stop(jobs.pop(port, None))
                    pending.pop(port, None)
                    frame.unlink(missing_ok=True)
                    if not source:
                        publish(status, ['', ''])
                        continue
                    publish(status, [source, 'Starting...'])
                    try:
                        jobs[port] = start(source, frame, log)
                    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
                        publish(status, ['', str(exc)])
                        continue
                    pending[port] = (source, time.monotonic())
                if port not in jobs:
                    continue
                if jobs[port].poll() is not None:
                    jobs.pop(port)
                    pending.pop(port, None)
                    frame.unlink(missing_ok=True)
                    publish(status, ['', log.read_text(errors='replace')[-400:]
                                     or 'Video source stopped'])
                elif port in pending:
                    source, started = pending[port]
                    if frame.exists():
                        pending.pop(port)
                        publish(status, [source, ''])
                    elif time.monotonic() - started > 20:
                        stop(jobs.pop(port))
                        pending.pop(port)
                        publish(status, ['', 'No video frames after 20 seconds'])
            time.sleep(0.1)
    finally:
        for proc in jobs.values():
            stop(proc)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('sources', nargs=4)
    args = parser.parse_args()
    manage(args.directory, dict(zip(PORTS, args.sources)))
