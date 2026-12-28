"""Reconcile PS5_UMA_TRACE transfers with a drained ARM_UPPER Metal run."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import arm_outer_clock as outer
from arm_host_time import require, stats


def unsigned(*values):
    require(all(v.isascii() and v.isdecimal() for v in values), 'invalid transfer counter')
    return tuple(map(int, values))


def measure(lines, first=1822, last=1940):
    require(1 <= first <= last, 'invalid window')
    capture, metal = defaultdict(Counter), defaultdict(Counter)
    commands, frames, plans, times, pubs = set(), [], {}, {}, {}
    resources = defaultdict(dict)
    queues = set()

    def observe():
        for line in lines:
            if line.startswith('RT_FRAME '):
                frames.append(json.loads(line.partition(' ')[2]))
            if not line.startswith(('UMA_', 'uma_')):
                yield line
                continue
            tag, *fields = line.rstrip('\n').split('\t')
            if tag == 'UMA_CAPTURE':
                seq, kind, gen, base, offset, size, same = fields
                seq, gen, base, offset, size, same = unsigned(seq, gen, base, offset, size, same)
                require(1 <= seq <= last and size and same <= 1 and (gen or not same), 'bad capture')
                if kind == 'commands':
                    require(seq not in commands, 'duplicate capture')
                    commands.add(seq)
                if seq >= first:
                    capture[kind].update(reads=1, host_bytes=size, unchanged_bytes=same * size,
                                         unknown_mapping_bytes=0 if gen else size)
            elif tag == 'UMA_PLAN':
                seq, count, size, state = fields
                seq, count, size = unsigned(seq, count, size)
                require(1 <= seq <= last and seq not in plans and state in ('empty', 'repeat', 'new')
                        and (state == 'empty') == (count == 0) == (size == 0), 'bad plan')
                plans[seq] = state
            else:
                queue, seq, *row = fields
                queue, seq = unsigned(queue, seq)
                queues.add(queue)
                require(1 <= seq <= last and len(queues) == 1, 'unexpected queue or sequence')
                if tag == 'uma_metal':
                    address, kind, path, extent, host, blit, tile, w, h, stride, fmt = row
                    address, extent, host, blit, tile, w, h, stride = unsigned(
                        address, extent, host, blit, tile, w, h, stride)
                    if kind == 'fill':
                        require(path in ('fill_copy', 'fill_lease') and fmt == '-1' and not (w or h or stride)
                                and host == (extent if path == 'fill_copy' else 0), 'bad fill')
                    else:
                        require(kind in ('flip', 'target') and fmt in ('0', '1', '2') and w and h and
                                stride == w * (8 if fmt == '2' else 4) and
                                (path == 'cpu_tile' or (kind == 'flip' and path == 'gpu_tile')), 'bad draw')
                        full = (w // 128) * (h // (64 if fmt == '2' else 128)) * 65536
                        require(host == (blit + extent - full if path == 'cpu_tile' else 0), 'bad tile copy')
                    require(address not in resources[seq] and extent and blit == h * stride and
                            tile == (extent if path == 'gpu_tile' else 0), 'bad Metal transfer')
                    resources[seq][address] = (kind + '/' + path, extent, host, blit, tile)
                elif tag == 'uma_metal_time':
                    require(seq not in times, 'duplicate Metal clock')
                    times[seq] = unsigned(*row)
                elif tag == 'uma_publish':
                    require(seq == len(pubs) + 1, 'out of order publication')
                    pubs[seq] = unsigned(*row)
                else:
                    raise ValueError('invalid transfer marker: ' + tag)

    # Reuse the calibrated GPU exclusion and checked return boundary validation.
    clock = outer.measure(observe(), 1, last, rows=True, upper_only=True)
    require(len(commands) == len(times) == len(pubs) == last, 'incomplete transfer log')
    due = defaultdict(list)
    previous = 0
    for seq, f in enumerate(frames, 1):
        ret, size, labels, join, start, checked, copied, released, retired, observed = pubs[seq]
        commit, done, busy, begin, end, fill = times[seq]
        require(ret == seq + int(f['cross_frame']) <= last, 'wrong publishing return')
        require((join, retired, commit, done, busy) == tuple(f[k] for k in
                ('join_ns', 'retire_ns', 'gpu_commit_ns', 'gpu_complete_ns', 'gpu_us')), 'stale timing')
        require(previous <= join <= start <= checked <= copied <= released <= retired <= observed
                <= frames[ret-1]['guest_ret_ns'] and done + fill <= begin <= end <= start,
                'nonmonotonic transfer')
        previous = observed
        require(resources[seq] and sum(r[1] for r in resources[seq].values()) == size,
                'publication bytes disagree')
        due[ret].append(dict(sequence=seq, resource_bytes=size, label_bytes=labels,
                             checks_ns=checked-start, movement_ns=copied-checked, labels_ns=released-copied,
                             observe_ns=observed-retired, join_ns=join, observed_ns=observed,
                             worker_tile_ns=end-begin, worker_fill_ns=fill))
        if ret >= first:
            for kind, extent, host, blit, tile in resources[seq].values():
                metal[kind].update(outputs=1, guest_bytes=extent, host_staging_bytes=host,
                                   gpu_blit_bytes=blit, gpu_tile_bytes=tile)

    rows = []
    for c in clock['rows']:
        seq = c['frame']
        events = due[seq]
        require(len(events) == c['publications'], 'wrong publication count')
        split = {k: sum(e[k] for e in events) for k in
                 ('checks_ns', 'movement_ns', 'labels_ns', 'observe_ns')}
        split['unclassified_ns'] = c['publication_ns'] - sum(split.values())
        elapsed = sum(e['observed_ns'] - e['join_ns'] for e in events)
        require(split['unclassified_ns'] >= 0 and
                elapsed <= c['publication_ns'] + c['wait_ns'],
                'publication exceeds outer clock')
        if seq >= first:
            rows.append(dict(frame=seq, events=events, **split, publication_ns=c['publication_ns'],
                             capture_ns=c['capture_ns'], wait_host_ns=c['wait_host_ns'],
                             cpu_upper_ns=c['cpu_upper_ns'], host_ns=c['host_ns'],
                             return_wall_ns=c['return_wall_ns']))

    payload = sum(v['host_bytes'] for v in capture.values()) + sum(
        v['guest_bytes'] + v['host_staging_bytes'] for v in metal.values())
    return dict(first=first, last=last, diagnostic_only=True, capture=capture, metal=metal,
                tracked_host_payload_bytes=payload,
                plans=Counter(plans.get(r['frame'], 'missing') for r in rows),
                labels_bytes=sum(e['label_bytes'] for r in rows for e in r['events']),
                metrics={k[:-3]: stats(r[k] for r in rows) for k in rows[0] if k.endswith('_ns')},
                joint_10_16=sum(r['cpu_upper_ns'] <= 10000000 and r['host_ns'] <= 16000000 for r in rows),
                timeline=[rows[i] for i in sorted({0, len(rows)-1})])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--first', type=int, default=1822)
    parser.add_argument('--last', type=int, default=1940)
    args = parser.parse_args()
    try:
        with args.log.open() as stream:
            print(json.dumps(measure(stream, args.first, args.last), indent=2))
    except (ValueError, OSError) as error:
        parser.error(str(error))
