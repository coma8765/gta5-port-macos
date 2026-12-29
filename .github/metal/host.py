"""Trusted macOS worker. No shell, network listener, mounts or caller-supplied paths."""
import json
import os
from pathlib import Path
import re
import signal
import subprocess as sp
import tempfile
import time

root = Path.home() / 'ps5-metal-ci'
launch = root / 'launch'
game = Path.home() / 'awbench'
os.umask(0o077)
os.environ['PATH'] = str(root/'native/bin') + ':/usr/bin:/bin:/usr/sbin:/sbin'


def run(args, cwd, deadline, output=sp.DEVNULL):
    with sp.Popen(args, cwd=cwd, stdin=sp.DEVNULL, stdout=output,
                  stderr=sp.DEVNULL, start_new_session=True) as proc:
        try:
            status = proc.wait(timeout=max(0, deadline - time.monotonic()))
        except sp.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            raise
        if status:
            if output != sp.DEVNULL:
                try:
                    output.flush()
                    report = json.loads(Path(output.name).read_text())
                    print('Launch stopped', report.get('reason'), report.get('submissions_returned'), flush=True)
                except (OSError, ValueError):
                    pass
            raise RuntimeError('exit ' + str(status))


def capture(key, mode, deadline):
    video = mode == 'video'
    out = root / 'captures' / key
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        work = Path(tmp)
        count = 1010 if video else 963
        with (work/'result.json').open('wb') as output:
            run([root/'native/ps5_live', game/'input.ffpfsc', '--execute-launch', '--native-arm64',
                 '--shader-library', game/'cpu-game-library-599def1', '--headless-audio', '--realtime-frames',
                 str(count), '--realtime-samples', 'frames',
                 '--realtime-gameplay', 'obs'], work, deadline, output)
        report = json.loads((work/'result.json').read_text())
        if (report['reason'] != 'live_frame_limit' or report['submissions_returned'] != count
                or not report['source_unchanged']):
            raise RuntimeError('launch incomplete')
        frame = work/'frames/963.rgba'
        if frame.stat().st_size != 3840*2160*4 or not any(frame.read_bytes()[::4]):
            raise RuntimeError('empty frame')
        args = ['/opt/homebrew/bin/ffmpeg', '-nostdin', '-loglevel', 'error']
        if video:
            name = 'launch.mp4'
            args += ['-f', 'image2', '-vcodec', 'rawvideo', '-pixel_format', 'rgba',
                     '-video_size', '3840x2160', '-framerate', '24', '-start_number', '963',
                     '-i', 'frames/%d.rgba', '-vf', 'scale=1280:720', '-frames:v', '48',
                     '-c:v', 'libx264', '-preset', 'veryfast', '-pix_fmt', 'yuv420p',
                     '-movflags', '+faststart']
            for n in range(963, 1011):
                if (work/f'frames/{n}.rgba').stat().st_size != frame.stat().st_size:
                    raise RuntimeError('incomplete clip')
        else:
            name = 'launch.png'
            args += ['-f', 'rawvideo', '-pix_fmt', 'rgba', '-s', '3840x2160',
                     '-i', frame, '-frames:v', '1', '-vf', 'scale=1920:1080']
        run(args + [work/name], work, deadline)
        (work/name).replace(out/name)
        return name


def serve(key, mode):
    start = time.monotonic()
    reply = dict(start=time.time(), ok=False)
    stage = 'texture copy'
    try:
        run([launch/'texture_copy_test'], launch, start+6)
        middle = time.monotonic()
        stage = 'Metal scene'
        run([launch/'ui_scene_test', '--metal'], launch, start+12)
        reply['message'] = (f'Texture copy {(middle-start)*1000:.1f} ms · '
                            f'Metal scene {(time.monotonic()-middle)*1000:.1f} ms.')
        if mode != 'check':
            stage = 'Animal Well launch or capture'
            reply['file'] = capture(key, mode, start+265)
            frames = 'frames 963–1010 at 24 fps' if mode == 'video' else 'frame 963'
            reply['message'] += ' Animal Well · native ARM64 reference e5475d8d · ' + frames + '.'
        reply['ok'] = True
    except Exception as exc:
        reply['message'] = stage + ' failed (' + type(exc).__name__ + ').'
        print(time.ctime(), stage, exc, flush=True)
    reply['seconds'] = time.monotonic()-start
    return reply


if __name__ == '__main__':
    podman = '/opt/homebrew/bin/podman'
    sp.run([podman, 'start', 'ps5-metal'], check=True)
    # A disconnected podman exec can leave its child polling the same slot.
    stale = sp.run([podman, 'exec', 'ps5-metal', 'pkill', '-f',
                    r'^/usr/bin/python3 -I -u /opt/metal/wire\.py$'])
    if stale.returncode not in (0, 1):
        raise SystemExit(stale.returncode)
    with sp.Popen([podman, 'exec', '-i', 'ps5-metal', '/usr/bin/python3', '-I', '-u',
                   '/opt/metal/wire.py'], stdin=sp.PIPE, stdout=sp.PIPE) as bridge:
        while True:
            request = bridge.stdout.readline(80)
            if not re.fullmatch(rb'[a-f0-9]{32} (check|photo|video)\n', request):
                bridge.terminate()
                break
            response = serve(*request.decode().split())
            bridge.stdin.write(json.dumps(response).encode() + b'\n')
            bridge.stdin.flush()
