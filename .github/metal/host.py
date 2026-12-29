"""Trusted macOS worker. No shell, network listener, mounts or caller-supplied paths."""
import json
import os
from pathlib import Path
import re
import signal
import subprocess as sp
import sys
import tempfile
import time

scripts = Path(__file__).resolve().parent
sys.path.insert(0, str(scripts))
from artifact import REQUEST
from receive import prepare, unpack
from frames import measure
from builder import build

root = Path.home() / 'ps5-metal-ci'
game = Path.home() / 'awbench'
os.umask(0o077)

def sandbox(work, program, preview):
    def config(key):
        return Path(sp.check_output(['/usr/bin/getconf', key], text=True).strip()).resolve()

    profile = (scripts/'gpu.sb').read_text()
    params = dict(PROGRAM=program, WORK=work, CACHE=config('DARWIN_USER_CACHE_DIR')/'com.apple.metalfe')
    env = dict(PATH='/usr/bin:/bin:/usr/sbin:/sbin', HOME=str(work), TMPDIR=str(work))
    if preview:
        profile += (scripts/'preview.sb').read_text()
        dev = Path(sp.check_output(['/usr/bin/xcode-select', '-p'], text=True).strip())
        params.update(DEVELOPER=dev.parent, XCRUN=config('DARWIN_USER_TEMP_DIR')/'xcrun_db',
                      GAME=game/'input.ffpfsc', SHADERS=game/'shaders')
        env.update(DEVELOPER_DIR=str(dev), PATH=str(work/'ps5-cli/bin') + ':' + env['PATH'])
    args = ['/usr/bin/sandbox-exec']
    for k, v in params.items():
        args.extend(['-D', f'{k}={v}'])
    return args + ['-p', profile], env


def run(args, cwd, deadline, output=sp.DEVNULL, errors=sp.DEVNULL):
    prefix, env = [], None
    if args[0] != '/opt/homebrew/bin/ffmpeg':
        prefix, env = sandbox(cwd, args[0], output != sp.DEVNULL)
    with sp.Popen(prefix + args, cwd=cwd, env=env, stdin=sp.DEVNULL, stdout=output,
                  stderr=errors, start_new_session=True) as proc:
        try:
            status = proc.wait(timeout=max(0, deadline - time.monotonic()))
        except sp.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            raise
        if status:
            if output != sp.DEVNULL:
                try:
                    output.seek(0)
                    report = json.loads(output.read(1024*1024))
                    print('Launch stopped', report.get('reason'), report.get('submissions_returned'), flush=True)
                except (OSError, ValueError):
                    pass
            raise RuntimeError('exit ' + str(status))


def capture(key, mode, deadline, work):
    video = mode == 'video'
    out = root / 'captures' / key
    out.mkdir(parents=True)
    sampling = work/'ps5-cli/fixtures/sampling.profile'
    lines = [line for line in sampling.read_text().splitlines() if not line.startswith('sample ')]
    lines.insert(2, 'sample 963 980')
    sampling.write_text('\n'.join(lines) + '\n')
    count = 980 if video else 963
    with tempfile.TemporaryFile(mode='w+b') as output:
        run([work/'ps5-cli/ps5_live', game/'input.ffpfsc', '--execute-launch', '--experimental-native-blocks',
             '--shader-library', game/'shaders', '--headless-audio', '--realtime-frames',
             str(count), '--realtime-samples', 'frames'], work, deadline, output)
        output.seek(0)
        report = json.loads(output.read(1024*1024))
    if (report['reason'] != 'live_frame_limit' or report['submissions_returned'] != count
            or not report['source_unchanged']):
        raise RuntimeError('launch incomplete')
    frame = work/'frames/963.rgba'
    if (work/'frames').is_symlink() or frame.is_symlink() or not frame.is_file():
        raise RuntimeError('invalid frame path')
    if frame.stat().st_size != 3840*2160*4 or not any(frame.read_bytes()[::4]):
        raise RuntimeError('empty frame')
    args = ['/opt/homebrew/bin/ffmpeg', '-nostdin', '-loglevel', 'error']
    if video:
        name = 'launch.mp4'
        args += ['-f', 'image2', '-vcodec', 'rawvideo', '-pixel_format', 'rgba',
                 '-video_size', '3840x2160', '-framerate', '12', '-start_number', '963',
                 '-i', 'frames/%d.rgba', '-vf', 'scale=1280:720', '-frames:v', '18',
                 '-c:v', 'libx264', '-preset', 'veryfast', '-pix_fmt', 'yuv420p',
                 '-movflags', '+faststart']
        for n in range(963, 981):
            sample = work/f'frames/{n}.rgba'
            if sample.is_symlink() or not sample.is_file() or sample.stat().st_size != frame.stat().st_size:
                raise RuntimeError('incomplete clip')
    else:
        name = 'launch.png'
        args += ['-f', 'rawvideo', '-pix_fmt', 'rgba', '-s', '3840x2160',
                 '-i', frame, '-frames:v', '1', '-vf', 'scale=1920:1080']
    run(args + [out/name], work, deadline)
    return name


def serve(key, mode, run_id, number, sha, expires):
    start = time.monotonic()
    reply = dict(start=time.time(), ok=False)
    stage = 'CI artifact verification'
    try:
        deadline = start + min(265, int(expires) - time.time())
        if deadline <= start:
            raise TimeoutError('expired CI request')
        if mode == 'build':
            stage = 'M1 Release build'
            message = build(key, run_id, number, sha, deadline)
            return dict(reply, message=message, ok=True, seconds=time.monotonic()-start)
        with tempfile.TemporaryDirectory(dir=root) as tmp:
            work = Path(tmp)/'checks'
            work.mkdir()
            if mode == 'baseline':
                stage = 'Compile master CLI'
                package = Path(tmp)/'baseline.zip'
                sha = build(key, run_id, number, sha, deadline, baseline=package)
                unpack(package, work.parent/'preview', cli=True)
                sp.run(['/usr/bin/codesign', '--verify', '--strict', work.parent/'preview/ps5-cli/ps5_live'],
                       check=True, timeout=5)
            else:
                digest = prepare(key, mode, run_id, number, sha, work, min(deadline, start+45))
            if mode in ('frames', 'baseline'):
                stage = 'Animal Well offscreen frames 963–980'
                rows = measure(work.parent/'preview', game, run, deadline)
                return dict(reply, ok=True, message=stage, revision=sha, frames=rows,
                            seconds=time.monotonic()-start)
            ready = time.monotonic()
            stage = 'texture copy'
            run([work/'texture_copy_test'], work, min(deadline, ready+6))
            middle = time.monotonic()
            stage = 'Metal scene'
            run([work/'ui_scene_test', '--metal'], work, min(deadline, ready+12))
            reply['message'] = (f'Texture copy {(middle-ready)*1000:.1f} ms · '
                                f'Metal scene {(time.monotonic()-middle)*1000:.1f} ms.')
            if mode != 'check':
                stage = 'Animal Well launch or capture'
                reply['file'] = capture(key, mode, deadline, work.parent/'preview')
                frames = 'frames 963–980 at 12 fps' if mode == 'video' else 'frame 963'
                reply['message'] += ' Animal Well · CI CLI · Unicorn with native ARM64 blocks · ' + frames + '.'
            reply['ok'] = True
            reply['message'] += f' Verified Metal artifact `{digest}`.'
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
            request = bridge.stdout.readline(160)
            if not re.fullmatch(REQUEST + rb'\n', request):
                bridge.terminate()
                break
            response = serve(*request.decode().split())
            bridge.stdin.write(json.dumps(response).encode() + b'\n')
            bridge.stdin.flush()
