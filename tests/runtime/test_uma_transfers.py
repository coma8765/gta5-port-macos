"""Synthetic Metal transfers, including two publications in the last return."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import uma_transfers as uma
from test_outer_clock import sample, lines


def trace():
    previous = None
    for seq in range(1, 4):
        f, gpu, clock = sample(seq, 1, seq < 3, previous)
        previous = f
        f.update(cpu_timing='upper_only', fast_service_returns=1)
        del f['unicorn_us']
        extra = clock['publications'] * 9000
        clock['publication_ns'] += extra
        clock.update(checked=2, runtime_ns=clock['engine_ns'] + clock['dispatch_ns'] + clock['other_ns'] - extra)
        yield 'ARM_UPPER ' + ' '.join(f'{k}={clock[k]}' for k in uma.outer.UPPER_FIELDS)
        yield from lines((f, gpu))
        yield f'UMA_CAPTURE\t{seq}\tcommands\t4\t1024\t16\t64\t{int(seq > 1)}'
        yield f'UMA_PLAN\t{seq}\t' + ('0\t0\tempty', '1\t4\tnew', '1\t4\trepeat')[seq-1]
        yield f'uma_metal\t1\t{seq}\t4096\tflip\tgpu_tile\t256\t0\t256\t256\t8\t8\t32\t1'
        done = f['gpu_complete_ns']
        yield f'uma_metal_time\t1\t{seq}\t{done-60000}\t{done}\t49\t{done+10}\t{done+20}\t0'
        retired = f['retire_ns']
        stamps = [f['join_ns']] + [retired + n for n in (-6000, -5000, -2000, -500, 0, 100)]
        yield f'uma_publish\t1\t{seq}\t{min(3, seq+1)}\t256\t8\t' + '\t'.join(map(str, stamps))


def outputs(watch=True):
    for line in trace():
        if line.startswith('uma_publish'):
            seq = int(line.split('\t')[2])
            yield f'uma_output\t{seq}\t4096\t5\t3072\t256'
            if watch:
                yield f'uma_watch\t{seq}'
        yield line


def resident_trace():
    for line in outputs(False):
        if line.startswith('uma_metal\t'):
            seq = int(line.split('\t')[2])
            if seq > 1:
                yield f'uma_reuse\t{seq}\t{seq-1}\t65536\t65536'
            yield f'uma_metal\t1\t{seq}\t65536\ttarget\tresident\t65536\t0\t0\t0\t128\t128\t512\t0'
        if line.startswith('uma_publish'):
            seq = int(line.split('\t')[2])
            yield f'uma_output\t{seq}\t65536\t6\t65536\t65536'
            line = line.replace('\t256\t8\t', '\t65792\t8\t')
        yield line
        # First version is replaced in full. Second is read on the CPU
        # before the renderer consumes its already retained snapshot.
        if line.startswith('uma_publish') and seq > 1:
            yield f'uma_materialize\t{seq}\t65536\t65536\t{seq*1000}'


def input_trace():
    for line in trace():
        if line.startswith('RT_FRAME '):
            line = line.replace('{', '{"sampled_backings_us":2,', 1)
        if line.startswith('uma_metal\t'):
            seq = int(line.split('\t')[2])
            mode = 'upload' if seq == 3 else 'direct'
            yield f'UMA_LEASE\t{seq}\tsampled_linear\t4\t8192\t256\t512'
            yield f'uma_input\t{seq}\t8448\t512\t{mode}'
        yield line


class Transfers(unittest.TestCase):
    def test_wait_attribution(self):
        data = list(trace()) + ['uma_conflict\tguest_write\t1064900\t1100200',
                                'uma_conflict\teviction\t1100400\t1100600',
                                'uma_conflict\tsubmission\t1164900\t1200200',
                                'uma_conflict\tdrain\t1310100\t1310500']
        report = uma.measure(data, 1, 3)
        control = uma.measure(trace(), 1, 3)
        self.assertEqual(report['metrics'], control['metrics'])
        self.assertEqual(report['joint_10_16'], control['joint_10_16'])
        conflicts = report['conflicts']
        causes = conflicts['by_trigger']
        self.assertEqual(causes['guest_write']['wait_host_ns'], 13500)
        self.assertEqual(causes['guest_write']['gpu_excluded_ns'], 12500)
        self.assertEqual(causes['guest_write']['adjusted_conflict_ns'], 35300 - 12500)
        self.assertEqual(causes['guest_write']['before_join_ns'], 100)
        self.assertEqual(causes['guest_write']['uncredited_to_completion_ns'], 12500)
        self.assertEqual(causes['guest_write']['ready_to_resume_ns'], 10200)
        self.assertEqual(causes['eviction']['unmatched_ns'], 200)
        self.assertEqual(conflicts['after_final_return']['drain']['duration_ns'], 400)
        self.assertEqual(conflicts['publications_without_conflict'], 1)
        self.assertEqual(conflicts['unassigned_wait_host_ns'], 48000)
        self.assertNotIn('wait_host_ns', causes['submission'])
        first, final = report['timeline'][-1]['events']
        self.assertEqual(first['gpu_complete_ns'], 1190000)
        self.assertEqual(first['trigger'], 'submission')
        self.assertNotIn('trigger', final)
        self.assertEqual(set(uma.measure(data, 3, 3)['conflicts']['by_trigger']), {'submission'})

    def test_same_trigger_double_drain(self):
        data = list(trace()) + ['uma_conflict\tdrain\t1164900\t1200200',
                                'uma_conflict\tdrain\t1220900\t1300200']
        counts = uma.measure(data, 3, 3)['conflicts']['by_trigger']['drain']
        self.assertEqual(counts['matched'], 2)
        self.assertEqual(counts['gpu_excluded_ns'], 48000)
        self.assertEqual(counts['wait_host_ns'], 48000)

    def test_bad_wait_attribution(self):
        for row in ('guest_read\t1064900\t1090000', 'mapping\t1065010\t1100200',
                    'host_read\t1100300\t1100200', 'drain\t1164900\t1300200',
                    'host_write\t1310000\t-1', 'unknown\t1064900\t1100200'):
            with self.subTest(row=row), self.assertRaises(ValueError):
                uma.measure(list(trace()) + ['uma_conflict\t' + row], 1, 3)
        with self.assertRaises(ValueError):
            uma.measure(list(trace()) + ['uma_conflict\tdrain\t1064900\t1100200'] * 2, 1, 3)


    def test_leased_inputs(self):
        report = uma.measure(input_trace(), 2, 3, allocations=True)
        counts = report['input_leases']
        self.assertEqual(counts, dict(leases=2, capture_bytes_avoided=1024, direct_bindings=1,
                                      direct_bytes=512, fallback_uploads=1, host_upload_bytes=512,
                                      allocation_versions=1))
        allocation, = report['input_allocations']
        self.assertEqual(allocation['allocation_base'], 8192)
        self.assertEqual(allocation['offset'], 256)
        self.assertEqual(allocation['generation'], 4)
        self.assertEqual(allocation['host_upload_bytes'], 512)
        self.assertEqual(report['metrics']['sampled_backings']['mean_ms'], .002)
        self.assertEqual(report['tracked_host_payload_bytes'], 2 * 64 + 3 * 256 + 512)
        self.assertEqual(uma.measure(input_trace(), 3, 3)['input_leases']['direct_bytes'], 0)
        self.assertNotIn('input_leases', uma.measure(trace(), 1, 3))

    def test_lease_identity(self):
        data = list(input_trace())
        lease = 'UMA_LEASE\t3\tsampled_linear\t4\t8192\t256\t512'
        binding = 'uma_input\t3\t8448\t512\tupload'
        changed = [s.replace(lease, lease.replace('\t4\t', '\t5\t')) for s in data]
        self.assertEqual(uma.measure(changed, 1, 3)['input_leases']['allocation_versions'], 2)
        for bad in (data + [lease], data + [binding],
                    data + ['UMA_CAPTURE\t3\tsampled_linear\t7\t8192\t512\t256\t0']):
            with self.assertRaises(ValueError):
                uma.measure(bad, 1, 3)
        for old, new in [(binding, ''), (lease, ''), (binding, binding.replace('upload', 'cache')),
                         (binding, binding.replace('512', '256')), (binding, binding.replace('8448', '8192')),
                         (lease, lease.replace('8192', str(2**64 - 512))),
                         (lease, lease.replace('sampled_linear', 'commands'))]:
            with self.subTest(new=new), self.assertRaises(ValueError):
                uma.measure([s.replace(old, new) for s in data], 1, 3)
        aliases = [s.replace(lease, lease.replace('8192', '3840')).replace(
            binding, binding.replace('8448', '4096')) for s in data]
        with self.assertRaisesRegex(ValueError, 'overlapping'):
            uma.measure(aliases, 1, 3)

    def test_resident_chain(self):
        report = uma.measure(resident_trace(), 1, 3, allocations=True)
        targets = report['metal']['target/resident']
        self.assertEqual(targets['guest_bytes'], 3 * 65536)
        self.assertEqual(targets['host_publication_bytes'], 0)
        self.assertEqual(targets['host_materialization_bytes'], 2 * 65536)
        self.assertEqual(targets['gpu_blit_bytes'], 2 * 65536)
        self.assertEqual(targets['materialization_ns'], 5000)
        self.assertEqual(targets['conversions_avoided'], 1)
        self.assertEqual(targets['conversion_bytes_avoided'], 65536)
        self.assertEqual(report['tracked_host_payload_bytes'], 3 * (256 + 64) + 2 * 65536)
        self.assertEqual(report['residency']['gpu_reuse_bytes'], 2 * 65536)
        self.assertEqual(report['residency']['run_peak_pending_bytes'], 65536)
        self.assertEqual(report['residency']['materialization_stall']['mean_ms'], .0025)
        drain = uma.measure(resident_trace(), 3, 3)
        self.assertEqual(drain['metal']['target/resident']['conversions_avoided'], 0)
        self.assertEqual(drain['timeline'][0]['events'][1]['host_publication_bytes'], 256)

    def test_immediate_materialization(self):
        data = list(resident_trace())
        data[-1], data[-2] = data[-2], data[-1]
        report = uma.measure(data, 1, 3)
        self.assertEqual(report['metal']['target/resident']['materializations'], 2)

    def test_invalid_resident_chain(self):
        data = list(resident_trace())
        for bad in (data[:-1], data + [data[-1]], data + [f'uma_watch\t{i}' for i in range(1, 4)]):
            with self.assertRaises(ValueError):
                uma.measure(bad, 1, 3)
        for old, new in [('uma_reuse\t3\t2', 'uma_reuse\t3\t1'),
                         ('uma_materialize\t2', 'uma_materialize\t1'),
                         ('uma_output\t2\t65536\t6', 'uma_output\t2\t65536\t7'),
                         ('128\t128\t512', '64\t256\t256'),
                         ('resident\t65536\t0', 'resident\t65536\t1'),
                         ('uma_reuse\t2\t1\t65536\t65536', 'uma_reuse\t2\t1\t65536\t65535')]:
            with self.subTest(old=old), self.assertRaises(ValueError):
                uma.measure([s.replace(old, new) for s in data], 1, 3)

    def test_partial_replacement_requires_materialization(self):
        data = [s.replace('2\t65536\ttarget', '2\t65540\ttarget').replace(
            'uma_output\t2\t65536', 'uma_output\t2\t65540') for s in resident_trace()]
        with self.assertRaisesRegex(ValueError, 'partial replacement'):
            uma.measure(data, 1, 3)

    def test_double_drain(self):
        report = uma.measure(trace(), 3, 3)
        self.assertEqual(report['metal']['flip/gpu_tile']['guest_bytes'], 512)
        self.assertEqual(report['labels_bytes'], 16)
        self.assertEqual(report['capture']['commands']['unchanged_bytes'], 64)
        row, = report['timeline']
        self.assertEqual([e['sequence'] for e in row['events']], [2, 3])
        self.assertEqual(row['movement_ns'], 6000)
        self.assertEqual(row['unclassified_ns'], 10800)
        self.assertEqual(uma.measure(trace(), 1, 3)['plans'], dict(new=1, repeat=1, empty=1))

    def test_direct_mixed_drain(self):
        data = [s.replace('2\t4096\tflip\tgpu_tile', '2\t4096\tflip\tdirect_tile') for s in outputs()]
        data.append('uma_direct_time\t1\t2\t1800\t256')
        report = uma.measure(data, 3, 3, allocations=True)
        direct = report['metal']['flip/direct_tile']
        self.assertEqual(direct['guest_bytes'], 256)
        self.assertEqual(direct['gpu_tile_bytes'], 256)
        self.assertEqual(direct['host_publication_bytes'], 0)
        self.assertEqual(direct['host_staging_bytes'], 0)
        self.assertEqual(direct['gpu_backup_bytes'], 256)
        self.assertEqual(report['metal']['flip/gpu_tile']['host_publication_bytes'], 256)
        self.assertEqual(report['host_publication_bytes'], 256)
        self.assertEqual(report['gpu_backup_bytes'], 256)
        self.assertEqual(report['tracked_host_payload_bytes'], 64 + 256)
        row, = report['timeline']
        self.assertEqual([e['backup_ns'] for e in row['events']], [1800, 0])
        self.assertEqual(row['publication_ns'], uma.measure(trace(), 3, 3)['timeline'][0]['publication_ns'])

    def test_bad_direct_receipts(self):
        staged = list(trace())
        direct = [s.replace('2\t4096\tflip\tgpu_tile', '2\t4096\tflip\tdirect_tile') for s in staged]
        backup = 'uma_direct_time\t1\t2\t1800\t256'
        for bad in (direct, staged + [backup], direct + [backup, backup],
                    direct + [backup.replace('256', '255')], direct + [backup.replace('1800', '999999')],
                    direct + [backup.replace('1\t2', '1\t3')], direct + [backup.replace('1\t2', '2\t2')],
                    [s.replace('flip\tdirect_tile', 'target\tdirect_tile') for s in direct] + [backup]):
            with self.assertRaises(ValueError):
                uma.measure(bad, 3, 3)

    def test_no_watch_vs_zero(self):
        for data, identity, watching in [(trace(), False, False), (outputs(False), True, False),
                                          (outputs(), True, True)]:
            report = uma.measure(data, 1, 3)
            self.assertEqual(report['output_identities'], identity)
            self.assertEqual(report['guest_watch'], watching)
            counts = report['metal']['flip/gpu_tile']
            self.assertEqual(counts.get('guest_read_bytes'), 0 if watching else None)
            self.assertNotIn('output_allocations', report)

    def test_traffic_and_coverage(self):
        data = []
        for line in outputs():
            data.append(line)
            if line.startswith('uma_watch'):
                seq = line.split('\t')[1]
                for offset in (16, 0, 8, 0, 4, 248):
                    data.append(f'uma_guest_read\t{seq}\t4096\t{offset}\t8')
        report = uma.measure(data, 3, 3, allocations=True)
        counts = report['metal']['flip/gpu_tile']
        self.assertEqual(counts['guest_read_events'], 12)
        self.assertEqual(counts['guest_read_bytes'], 96)
        self.assertEqual(counts['guest_unique_read_bytes'], 64)
        output, = report['output_allocations']
        self.assertEqual(output, dict(kind='flip/gpu_tile', generation=5, allocation_base=3072,
                                      offset=1024, size=256, **counts))
        capture, = report['capture_allocations']
        self.assertEqual(capture['reads'], 1)
        self.assertEqual(capture['offset'], 16)

    def test_address_reuse_and_partial_overwrite(self):
        data = [s.replace('3\t4096\t5\t3072', '3\t4224\t6\t4096').replace(
            '3\t4096\tflip', '3\t4224\tflip') for s in outputs()]
        data.append('uma_guest_read\t2\t4096\t124\t4')
        report = uma.measure(data, 1, 3, allocations=True)
        self.assertEqual([r['guest_read_bytes'] for r in report['output_allocations']], [4, 0])
        with self.assertRaisesRegex(ValueError, 'overwritten'):
            uma.measure(data + ['uma_guest_read\t2\t4096\t124\t5'], 1, 3)

    def test_separate_classes_and_unknown_mapping(self):
        data = []
        for line in outputs():
            if line.startswith('uma_publish'):
                seq = line.split('\t')[2]
                data.append(f'uma_metal\t1\t{seq}\t8192\tfill\tfill_lease\t32\t0\t0\t0\t0\t0\t0\t-1')
                data.append(f'uma_output\t{seq}\t8192\t0\t0\t32')
                data.append(f'uma_guest_read\t{seq}\t8192\t1\t4')
                line = line.replace('\t256\t8\t', '\t288\t8\t')
            data.append(line)
        report = uma.measure(data, 1, 3)
        self.assertEqual(report['metal']['fill/fill_lease']['unknown_mapping_bytes'], 96)
        self.assertEqual(report['metal']['fill/fill_lease']['guest_unique_read_bytes'], 12)
        self.assertEqual(report['metal']['flip/gpu_tile']['guest_unique_read_bytes'], 0)

    def test_bad_observations(self):
        data = list(outputs())
        watch = 'uma_watch\t3'
        output = 'uma_output\t3\t4096\t5\t3072\t256'
        for row in (watch, output, 'uma_guest_read\t1\t4096\t0\t1',
                    'uma_guest_read\t3\t4096\t255\t2', 'uma_guest_read\t3\t4096\t0\t0',
                    'uma_guest_read\t3\t4097\t0\t1', 'uma_guest_read\t4\t4096\t0\t1'):
            with self.subTest(row=row), self.assertRaises(ValueError):
                uma.measure(data + [row], 1, 3)
        for old, new in [(watch, ''), (output, ''), (output, output.replace('256', '255')),
                         (output, output.replace('3072', '3073')), (output, output.replace('3072', '4097'))]:
            with self.subTest(new=new), self.assertRaises(ValueError):
                uma.measure([s.replace(old, new) for s in data], 1, 3)

    def test_reject_invalid(self):
        data = list(trace())
        for old, new in [('3\t256\t8', '3\t512\t8'), ('3\t256\t8', '2\t256\t8'),
                         ('1095000', '1093000'), ('1\t4\trepeat', '0\t0\trepeat'),
                         ('publications=2', 'publications=1'), ('gpu_tile\t256', 'gpu_tile\t512')]:
            changed = [s.replace(old, new) for s in data]
            self.assertNotEqual(changed, data)
            with self.subTest(old=old), self.assertRaises(ValueError):
                uma.measure(changed, 1, 3)
        for bad in (data[:-1], data + [data[-1]], data + ['UMA_CAPTURE_ERROR']):
            with self.assertRaises(ValueError):
                uma.measure(bad, 1, 3)


if __name__ == '__main__':
    unittest.main()
