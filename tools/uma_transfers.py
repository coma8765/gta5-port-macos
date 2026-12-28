"""Reconcile PS5_UMA_TRACE transfers with a drained ARM_UPPER Metal run."""
import argparse
from bisect import bisect_left
from collections import Counter, defaultdict
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import arm_outer_clock as outer
from arm_host_time import numbers, require, stats


def unsigned(*values):
    require(all(v.isascii() and v.isdecimal() for v in values), 'invalid transfer counter')
    return tuple(map(int, values))


def cover(spans, lo, hi):
    # Merge adjacent loads online so sequential reads of a large target
    # need just one interval regardless of instruction width.
    left = bisect_left(spans, (lo,))
    if left and spans[left - 1][1] >= lo:
        left -= 1
    right = left
    while right < len(spans) and spans[right][0] <= hi:
        lo = min(lo, spans[right][0])
        hi = max(hi, spans[right][1])
        right += 1
    spans[left:right] = [(lo, hi)]


def allocation_rows(groups):
    return [dict(kind=kind, generation=gen, allocation_base=base, offset=offset, size=size, **counts)
            for (kind, gen, base, offset, size), counts in sorted(groups.items())]


def conflict_report(intervals, frames, credits, due, rows):
    # A join includes publication and worker handoff. Its duration is a view
    # of the return clock, never an extra charge against that clock.
    returns = [f['guest_ret_ns'] for f in frames]
    events = [event for ret in range(1, len(frames) + 1) for event in due[ret]]
    joins = [event['join_ns'] for event in events]
    causes = defaultdict(Counter)
    samples = defaultdict(list)
    tail = defaultdict(Counter)
    for trigger, start, resume in intervals:
        i = bisect_left(joins, start)
        require(not i or events[i-1]['observed_ns'] <= start, 'conflict splits publication')
        if i < len(joins) and joins[i] < resume:
            f = frames[i]
            seq = i + 1
            ret = seq + int(f['cross_frame'])
            event = events[i]
            require(frames[ret-1]['resume_ns'] <= start and event['observed_ns'] <= resume <= returns[ret-1]
                    and (seq == len(joins) or resume <= joins[seq]), 'invalid conflict publication')
            credit = credits[i]
            event.update(trigger=trigger, conflict_start_ns=start, conflict_resume_ns=resume,
                         gpu_complete_ns=f['gpu_complete_ns'], gpu_excluded_ns=credit)
        else:
            # A materialization, eviction or explicit drain may not publish
            # a frame. In particular a terminal flush may follow the last RET.
            ret = bisect_left(returns, resume) + 1
            if ret > len(returns):
                require(start >= returns[-1], 'conflict crosses final return')
                tail[trigger].update(count=1, duration_ns=resume-start)
                continue
            require(start >= frames[ret-1]['resume_ns'], 'conflict crosses return')
            credit = None
        if ret < rows[0]['frame']:
            continue
        elapsed = resume - start
        counts = causes[trigger]
        counts.update(count=1, duration_ns=elapsed)
        samples[trigger].append(elapsed)
        if credit is None:
            counts.update(unmatched=1, unmatched_ns=elapsed)
        else:
            # The worker may already have completed by the time the owner
            # joins. Count only the uncredited portion after the join.
            joined = event['join_ns']
            ready = max(joined, event['gpu_complete_ns'])
            counts.update(matched=1, gpu_excluded_ns=credit, adjusted_conflict_ns=elapsed-credit,
                          before_join_ns=joined-start, uncredited_to_completion_ns=ready-joined-credit,
                          ready_to_resume_ns=resume-ready)

    # ARM_UPPER provides one renderer-wait total per return. Never divide
    # a mixed double drain heuristically or charge it to both submissions.
    unassigned = unmatched = 0
    for row in rows:
        triggers = {e.get('trigger') for e in row['events']}
        unmatched += sum('trigger' not in e for e in row['events'])
        if len(triggers) == 1 and None not in triggers:
            causes[triggers.pop()]['wait_host_ns'] += row['wait_host_ns']
        else:
            unassigned += row['wait_host_ns']
    return dict(by_trigger={key: dict(counts, duration=stats(samples[key])) for key, counts in causes.items()},
                unassigned_wait_host_ns=unassigned, publications_without_conflict=unmatched,
                after_final_return=tail)


def measure(lines, first=1822, last=1940, *, allocations=False):
    require(1 <= first <= last, 'invalid window')
    capture, metal = defaultdict(Counter), defaultdict(Counter)
    commands, frames, plans, times, pubs = set(), [], {}, {}, {}
    resources = defaultdict(dict)
    backups = {}
    intervals, credits = [], []
    leases, bindings, sampled = {}, {}, defaultdict(list)
    # The renderer can still consume a retained snapshot after CPU materialization.
    # Only a subsequent overlapping publication supersedes that version.
    resident, materialized, reuse = {}, {}, defaultdict(dict)
    peak_resident = 0
    queues = set()
    outputs, mappings = {}, {}
    watched = set()
    traffic, coverage = defaultdict(Counter), defaultdict(list)
    live = []
    capture_groups, output_groups = defaultdict(Counter), defaultdict(Counter)

    def mapping(gen, base, offset, size):
        require(0 < size and base + offset + size <= 1 << 64 and gen < 1 << 64 and
                (bool(gen) == bool(base)) and mappings.setdefault(gen, base) == base,
                'invalid mapping identity')

    def publish_versions(seq):
        nonlocal peak_resident
        for address, (kind, size, *_) in resources[seq].items():
            for base, (producer, length) in list(resident.items()):
                if base + length <= address or address + size <= base:
                    continue
                require(producer < seq, 'overlapping resident outputs')
                if (producer, base) not in materialized:
                    require(address == base and size == length,
                            'partial replacement before materialization')
                    if outputs:
                        require(outputs.get((producer, base), ())[:2] == outputs.get((seq, address), ())[:2],
                                'resident replacement changed allocation')
                del resident[base]
            if kind == 'target/resident':
                resident[address] = seq, size
        peak_resident = max(peak_resident, sum(n for a, (p, n) in resident.items()
                                               if (p, a) not in materialized))

    def observe():
        for line in lines:
            if line.startswith('RT_FRAME '):
                frames.append(json.loads(line.partition(' ')[2]))
            elif line.startswith('ARM_GPU_SPANS '):
                # outer.measure validates this credit against the calibrated
                # GPU intervals and rejects stale or duplicate records.
                span = json.loads(line.partition(' ')[2])
                require(isinstance(span, dict), 'invalid GPU spans')
                credits.append(span.get('excluded_ns'))
            if not line.startswith(('UMA_', 'uma_')):
                yield line
                continue
            tag, *fields = line.rstrip('\n').split('\t')
            if tag == 'UMA_CAPTURE':
                seq, kind, gen, base, offset, size, same = fields
                seq, gen, base, offset, size, same = unsigned(seq, gen, base, offset, size, same)
                require(1 <= seq <= last and size and same <= 1 and (gen or not same), 'bad capture')
                mapping(gen, base, offset, size)
                if kind == 'sampled_linear':
                    sampled[seq].append((base + offset, size))
                if kind == 'commands':
                    require(seq not in commands, 'duplicate capture')
                    commands.add(seq)
                if seq >= first:
                    counts = dict(reads=1, host_bytes=size, unchanged_bytes=same * size,
                                  unknown_mapping_bytes=0 if gen else size)
                    capture[kind].update(counts)
                    if allocations:
                        capture_groups[kind, gen, base, offset, size].update(counts)
            elif tag == 'UMA_LEASE':
                seq, kind, gen, base, offset, size = fields
                seq, gen, base, offset, size = unsigned(seq, gen, base, offset, size)
                # FEX epochs can cover many allocations. They are independent
                # of DirectMemory generations used by UMA_CAPTURE.
                address = base + offset
                require(1 <= seq <= last and kind == 'sampled_linear' and 0 < gen < 1 << 64
                        and base and address + size <= 1 << 64 and 0 < size <= 32 << 20
                        and (seq, address) not in leases, 'invalid or duplicate input lease')
                leases[seq, address] = kind, gen, base, offset, size
                sampled[seq].append((address, size))
            elif tag == 'uma_input':
                seq, address, size, mode = fields
                seq, address, size = unsigned(seq, address, size)
                key = seq, address
                require(key in leases and key not in bindings and leases[key][-1] == size
                        and mode in ('direct', 'upload'), 'invalid input binding')
                bindings[key] = mode
            elif tag == 'uma_conflict':
                trigger, raw_start, raw_resume = fields
                start, resume = unsigned(raw_start, raw_resume)
                require(trigger in ('guest_read', 'guest_write', 'host_read', 'host_write',
                                    'mapping', 'eviction', 'drain', 'submission') and
                        0 < start <= resume < 1 << 62 and (not intervals or intervals[-1][2] <= start),
                        'invalid conflict interval')
                intervals.append((trigger, start, resume))
            elif tag == 'uma_output':
                seq, address, gen, base, size = unsigned(*fields)
                require(1 <= seq <= last and (seq, address) not in outputs and address >= base,
                        'duplicate or invalid output')
                mapping(gen, base, address - base, size)
                # Verify claimed producers against subsequent GPU overwrites.
                # CPU overwrites are handled by the watch at instruction time.
                end = address + size
                remaining = []
                for lo, hi, producer in live:
                    if lo >= end or hi <= address:
                        remaining.append((lo, hi, producer))
                        continue
                    require(producer[0] < seq, 'overlapping or stale output')
                    if lo < address:
                        remaining.append((lo, address, producer))
                    if hi > end:
                        remaining.append((end, hi, producer))
                live[:] = remaining
                live.append((address, end, (seq, address)))
                outputs[seq, address] = gen, base, size
            elif tag == 'uma_materialize':
                seq, address, size, ns = unsigned(*fields)
                key = seq, address
                # If a fence cannot be installed the owner immediately
                # materializes the new version inside publication.
                immediate = (seq == len(pubs) + 1 and
                             resources.get(seq, {}).get(address, ())[:2] == ('target/resident', size))
                require(key not in materialized and (immediate or resident.get(address) == (seq, size)),
                        'invalid resident materialization')
                materialized[key] = ns
            elif tag == 'uma_reuse':
                seq, producer, address, size = unsigned(*fields)
                require(seq == len(pubs) + 1 <= last and producer < seq and address not in reuse[seq]
                        and resident.get(address) == (producer, size), 'invalid resident reuse')
                reuse[seq][address] = size
            elif tag == 'uma_watch':
                seq, = unsigned(*fields)
                require(1 <= seq <= last and seq not in watched, 'duplicate or invalid watch')
                watched.add(seq)
            elif tag == 'uma_guest_read':
                seq, address, offset, size = unsigned(*fields)
                key = seq, address
                require(seq in watched and key in outputs and 0 < size and
                        offset + size <= outputs[key][2], 'unwatched or out-of-range guest read')
                require(any(producer == key and lo <= address + offset and address + offset + size <= hi
                            for lo, hi, producer in live), 'overwritten guest read')
                # Repeated loads count towards traffic. Only count a byte once
                # per producer for coverage, including partial overlaps.
                traffic[key].update(guest_read_events=1, guest_read_bytes=size)
                cover(coverage[key], offset, offset + size)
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
                    gpu_tile = path in ('gpu_tile', 'direct_tile')
                    if kind == 'fill':
                        require(path in ('fill_copy', 'fill_lease') and fmt == '-1' and not (w or h or stride)
                                and host == (extent if path == 'fill_copy' else 0), 'bad fill')
                    elif path == 'resident':
                        require(kind == 'target' and seq == len(pubs) + 1 and
                                fmt in ('0', '1', '2') and 0 < address <= (1 << 64) - extent and
                                w % 128 == h % (64 if fmt == '2' else 128) == 0 and
                                stride == w * (8 if fmt == '2' else 4) and extent == h * stride
                                and not (blit or host), 'invalid resident layout')
                    else:
                        require(kind in ('flip', 'target') and fmt in ('0', '1', '2') and w and h and
                                stride == w * (8 if fmt == '2' else 4) and
                                (path == 'cpu_tile' or (kind == 'flip' and gpu_tile)), 'bad draw')
                        full = (w // 128) * (h // (64 if fmt == '2' else 128)) * 65536
                        require(host == (blit + extent - full if path == 'cpu_tile' else 0), 'bad tile copy')
                    require(address not in resources[seq] and extent and (path == 'resident' or blit == h * stride) and
                            tile == (extent if gpu_tile else 0), 'bad Metal transfer')
                    resources[seq][address] = (kind + '/' + path, extent, host, blit, tile)
                elif tag == 'uma_direct_time':
                    require(seq not in backups, 'duplicate direct backup')
                    backups[seq] = unsigned(*row)
                elif tag == 'uma_metal_time':
                    require(seq not in times, 'duplicate Metal clock')
                    times[seq] = unsigned(*row)
                elif tag == 'uma_publish':
                    require(seq == len(pubs) + 1, 'out of order publication')
                    pubs[seq] = unsigned(*row)
                    publish_versions(seq)
                else:
                    raise ValueError('invalid transfer marker: ' + tag)

    # Reuse the calibrated GPU exclusion and checked return boundary validation.
    clock = outer.measure(observe(), 1, last, rows=True, upper_only=True)
    require(len(commands) == len(times) == len(pubs) == last, 'incomplete transfer log')
    require(not watched or len(watched) == last, 'incomplete watch')
    require(not (watched and (peak_resident or materialized)), 'resident and guest watch are incompatible')
    require(all((p, a) in materialized for a, (p, _) in resident.items()), 'missing final materialization')
    if outputs or watched:
        require(len(outputs) == sum(map(len, resources.values())) and all(
            address in resources[seq] and resources[seq][address][1] == size
            for (seq, address), (_, _, size) in outputs.items()), 'output identity mismatch')
    require(len(leases) == len(bindings), 'missing input binding')
    input_counts, input_groups = Counter(), defaultdict(Counter)
    input_versions = set()
    for (seq, address), allocation in leases.items():
        _, gen, base, _, size = allocation
        spans = sampled[seq]
        require(len(spans) <= 8 and sum(n for _, n in spans) <= 32 << 20 and
                sum(a < address + size and address < a + n for a, n in spans) == 1 and
                all(a >= address + size or address >= a + r[1] for a, r in resources[seq].items()),
                'invalid or overlapping sampled inputs')
        if seq >= first:
            # Count both stages by the input submission. A direct binding
            # alone does not prove the control would miss its texture cache.
            direct = bindings[seq, address] == 'direct'
            counts = dict(leases=1, capture_bytes_avoided=size, direct_bindings=int(direct),
                          direct_bytes=size if direct else 0, fallback_uploads=int(not direct),
                          host_upload_bytes=0 if direct else size)
            input_counts.update(counts)
            input_versions.add((gen, base))
            if allocations:
                input_groups[allocation].update(counts)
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
        direct = [r[1] for r in resources[seq].values() if r[0] == 'flip/direct_tile']
        backup_ns, backup_bytes = backups.get(seq, (0, 0))
        require(direct == ([backup_bytes] if seq in backups else []) and
                backup_ns <= start - f['submit_ns'], 'inconsistent direct backup')
        held = sum(r[1] for r in resources[seq].values() if r[0] == 'target/resident')
        due[ret].append(dict(sequence=seq, resource_bytes=size, label_bytes=labels,
                             host_publication_bytes=size-backup_bytes-held, gpu_backup_bytes=backup_bytes,
                             backup_ns=backup_ns,
                             checks_ns=checked-start, movement_ns=copied-checked, labels_ns=released-copied,
                             observe_ns=observed-retired, join_ns=join, observed_ns=observed,
                             worker_tile_ns=end-begin, worker_fill_ns=fill))
        if seq in reuse:
            due[ret][-1].update(gpu_reuses=len(reuse[seq]), gpu_reuse_bytes=sum(reuse[seq].values()))
        if ret >= first:
            for address, (kind, extent, host, blit, tile) in resources[seq].items():
                shared = kind == 'flip/direct_tile'
                counts = dict(outputs=1, guest_bytes=extent, host_staging_bytes=host,
                              host_publication_bytes=0 if shared or kind == 'target/resident' else extent,
                              gpu_backup_bytes=backup_bytes if shared else 0,
                              backup_ns=backup_ns if shared else 0,
                              gpu_blit_bytes=blit, gpu_tile_bytes=tile)
                key = seq, address
                if kind == 'target/resident':
                    # Charge the later conversion to its producer. Its stall may
                    # already be inside an owner interval, so never add to wall.
                    moved = extent if key in materialized else 0
                    counts.update(materializations=int(key in materialized),
                                  conversions_avoided=int(key not in materialized),
                                  conversion_bytes_avoided=extent-moved,
                                  host_materialization_bytes=moved, gpu_blit_bytes=moved,
                                  materialization_ns=materialized.get(key, 0))
                if watched:
                    counts.update(guest_read_events=traffic[key]['guest_read_events'],
                                  guest_read_bytes=traffic[key]['guest_read_bytes'],
                                  guest_unique_read_bytes=sum(hi - lo for lo, hi in coverage[key]))
                if outputs:
                    gen, base, _ = outputs[key]
                    counts['unknown_mapping_bytes'] = 0 if gen else extent
                    if allocations:
                        output_groups[kind, gen, base, address - base, extent].update(counts)
                metal[kind].update(counts)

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
            # The worker backup can overlap owner work. Report it separately.
            rows.append(dict(frame=seq, events=events, **split, publication_ns=c['publication_ns'],
                             backup_ns=sum(e['backup_ns'] for e in events),
                             capture_ns=c['capture_ns'], wait_host_ns=c['wait_host_ns'],
                             cpu_upper_ns=c['cpu_upper_ns'], host_ns=c['host_ns'],
                             return_wall_ns=c['return_wall_ns']))

    if any('sampled_backings_us' in f for f in frames):
        for r in rows:
            us, = numbers(frames[r['frame'] - 1], 'sampled_backings_us')
            r['sampled_backings_ns'] = us * 1000

    held_counts = metal.get('target/resident', Counter())
    if held_counts or any(pubs[s][0] >= first for s in reuse):
        stalls = [ns for (seq, _), ns in materialized.items() if pubs[seq][0] >= first]
        detail = dict(residency=dict(
            run_peak_pending_bytes=peak_resident, materialization_stall=stats(stalls) if stalls else None,
            gpu_reuses=sum(e.get('gpu_reuses', 0) for r in rows for e in r['events']),
            gpu_reuse_bytes=sum(e.get('gpu_reuse_bytes', 0) for r in rows for e in r['events'])))
    else:
        detail = {}
    if intervals:
        detail['conflicts'] = conflict_report(intervals, frames, credits, due, rows)
    if input_counts:
        detail['input_leases'] = dict(input_counts, allocation_versions=len(input_versions))
        if allocations:
            detail['input_allocations'] = allocation_rows(input_groups)
    payload = input_counts['host_upload_bytes'] + held_counts['host_materialization_bytes']
    payload += sum(v['host_bytes'] for v in capture.values()) + sum(
        v['host_publication_bytes'] + v['host_staging_bytes'] for v in metal.values())
    if allocations:
        detail.update(capture_allocations=allocation_rows(capture_groups),
                      output_allocations=allocation_rows(output_groups))
    return dict(first=first, last=last, diagnostic_only=True, capture=capture, metal=metal,
                guest_watch=bool(watched), output_identities=bool(outputs), **detail,
                tracked_host_payload_bytes=payload,
                host_publication_bytes=sum(v['host_publication_bytes'] for v in metal.values()),
                gpu_backup_bytes=sum(v['gpu_backup_bytes'] for v in metal.values()),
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
    parser.add_argument('--allocations', action='store_true',
                        help='group traffic by allocation generation, resource offset and size')
    args = parser.parse_args()
    try:
        with args.log.open() as stream:
            print(json.dumps(measure(stream, args.first, args.last, allocations=args.allocations), indent=2))
    except (ValueError, OSError) as error:
        parser.error(str(error))
