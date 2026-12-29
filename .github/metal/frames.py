"""Export only numeric telemetry from the private, offscreen Metal session."""
import json
import tempfile

FIRST, LAST = 963, 980


def samples(lines):
    rows = []
    for line in lines:
        if not line.startswith(b'RT_FRAME '):
            continue
        data = json.loads(line[9:])
        if data['sequence'] < FIRST:
            continue
        if (data['sequence'] != FIRST + len(rows) or data['backend'] != 'metal'
                or data['status'] != 'gpu_completed' or data['output_reused'] is not False):
            raise ValueError('Unexpected frame sequence')
        row = [data[key] for key in ('sequence', 'unicorn_us', 'guest_and_services_us', 'gpu_us')]
        if any(type(n) is not int or not 0 < n < 60_000_000 for n in row):
            raise ValueError('Missing or invalid frame timing')
        rows.append(row)
    if len(rows) != LAST - FIRST + 1:
        raise ValueError('Incomplete Metal telemetry')
    return rows


def measure(work, game, run, deadline):
    # Use the same correctness-only qualification as the preview. No sampled
    # readbacks in the timed window. Never copy the private log to the runner.
    profile = work/'ps5-cli/fixtures/sampling.profile'
    lines = [line for line in profile.read_text().splitlines() if not line.startswith('sample ')]
    lines.insert(2, 'sample 1 1')
    profile.write_text('\n'.join(lines) + '\n')
    with tempfile.TemporaryFile() as output, tempfile.TemporaryFile() as log:
        run([work/'ps5-cli/ps5_live', game/'input.ffpfsc', '--execute-launch',
             '--experimental-native-blocks', '--shader-library', game/'shaders',
             '--headless-audio', '--realtime-frames', str(LAST), '--realtime-samples', 'frames'],
            work, deadline, output, log)
        output.seek(0)
        report = json.loads(output.read(1024*1024))
        if (report['reason'] != 'live_frame_limit' or report['submissions_returned'] != LAST
                or not report['source_unchanged']):
            raise RuntimeError('Incomplete frame benchmark')
        log.seek(0)
        return samples(log)
