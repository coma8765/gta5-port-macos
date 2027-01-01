import importlib.util
import json
from collections import defaultdict
from datetime import datetime, timezone
from pathlib import Path
import tempfile
import unittest

import pr_report as report
from metal.frames import samples


def load(filename):
    spec = importlib.util.spec_from_file_location('helper', Path(__file__).with_name(filename))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ReportTest(unittest.TestCase):
    def test_queue(self):
        now = datetime(2026, 1, 1, 0, 2, tzinfo=timezone.utc)
        job = dict(created_at='2026-01-01T00:00:00Z', started_at='2026-01-01T00:01:00Z')
        self.assertEqual(report.timing(job, now), (120, None))
        self.assertEqual(report.timing(dict(job, runner_name='mac'), now), (60, 60))
        self.assertEqual(report.timing(dict(job, conclusion='skipped'), now), (None, None))
        self.assertEqual(report.timing(dict(job, runner_name='mac', created_at='2026-01-01T01:00:00Z'), now), (None, None))

    def test_failure(self):
        test = dict(name='Test', html_url='https://example.com/job', conclusion='failure',
                    steps=[dict(conclusion='failure', number=4, name='Run CTest')])
        _, failures = report.jobs_table([test], [], datetime.now(timezone.utc))
        self.assertIn('Run CTest](https://example.com/job#step:4:1)', failures[0])

    def test_hosted_report_without_physical_results(self):
        env = dict(GITHUB_RUN_ID='123', RUN_URL='https://example.com/run',
                   HEAD_SHA='a'*40, BASE_SHA='b'*40,
                   TESTS=json.dumps(dict(total=3, failed=0, skipped=0, jit=False, names=[])),
                   COVERAGE=json.dumps(dict(total=10, covered=5, changed=0,
                                            tested=0, native_excluded=2, ctest=0)))
        body = report.render([], [], env, datetime.now(timezone.utc))
        self.assertIn('Hosted CTest** · 3 passed', body)
        self.assertIn('2 native-only tests unavailable', body)
        self.assertNotIn('M1', body)
        self.assertNotIn('No validated frame sample', body)

    def test_frame_window(self):
        rows = [b'RT_FRAME ' + json.dumps(dict(sequence=n, backend='metal', status='gpu_completed',
                output_reused=False, unicorn_us=1000, guest_and_services_us=2000, gpu_us=3000)).encode()
                for n in range(963,981)]
        a = samples(rows)
        with self.assertRaises(ValueError):
            samples(rows[:-1])
        with self.assertRaises(ValueError):
            samples(rows[::-1])
        table = '\n'.join(report.frames_table(a, [[n, 2000, 3000, 1500] for n in range(963,981)]))
        self.assertIn('| 963 | 1.000 | -1.00 | 2.000 | -1.00 | 3.000 | +1.50 |', table)

    def test_coverage(self):
        cov = load('measure-lines.py')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            old, new = root/'old', root/'new'
            for path, text in [(old,'a\nb\n'), (new,'a\nc\nd\n')]:
                (path/'src').mkdir(parents=True)
                (path/'src/x.cpp').write_text(text)
            hits = defaultdict(lambda: defaultdict(bool))
            cov.collect([f'SF:{new}/src/x.cpp','DA:1,1','DA:2,0','DA:2,1','DA:3,0',
                         f'SF:{new}/tests/test.cpp','DA:2,1'], new.resolve(), hits)
            data = cov.totals(hits, old, new)
            self.assertEqual([data[k] for k in ('total','covered','changed','tested')], [3,2,2,1])
            self.assertEqual(data['files']['src/x.cpp']['missed'], [3])
            self.assertIn('1/2 (50.00%)', '\n'.join(report.coverage_table(dict(data, ctest=0), None)))

    def test_physical_partition(self):
        verify = load('verify-physical.py').verify
        with tempfile.TemporaryDirectory() as tmp:
            manifest = Path(tmp)/'required'
            manifest.write_text('cpu.cold_backend\n')
            xml = Path(tmp)/'physical.xml'
            probe = ('<testcase name="cpu.cold_capability" status="run"><system-out>'
                     'simulated=0 supported=1 native=executed\n'
                     'simulated=1 supported=1 native=unavailable</system-out></testcase>')
            case = '<testcase name="cpu.cold_backend" status="run"/>'
            xml.write_text('<testsuite>'+probe+case+'</testsuite>')
            verify(manifest, xml)
            for cases in [probe, case, probe+case+case, probe+case.replace('/>', '><skipped/></testcase>'),
                          probe+case.replace('/>', '><failure/></testcase>'), probe.replace('executed','none')+case]:
                xml.write_text('<testsuite>'+cases+'</testsuite>')
                with self.assertRaises(ValueError):
                    verify(manifest, xml)

    def test_junit(self):
        with tempfile.TemporaryDirectory() as tmp:
            xml = Path(tmp)/'log.xml'
            xml.write_text('<testsuite><testcase name="a"/><testcase name="b"><failure/></testcase>'
                           '<testcase name="c"><skipped/></testcase></testsuite>')
            self.assertEqual(load('ci-results.py').summary(xml), dict(total=3, failed=1, skipped=1, names=['b']))


if __name__ == '__main__':
    unittest.main()
